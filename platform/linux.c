#define _GNU_SOURCE
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "platform/platform.h"
#include "debug.h"

// False when the file cannot be read: an Android app may not open /proc/stat.
static bool read_proc_line(const char *file, const char *name, char *buf) {
    FILE *f = fopen(file, "r");
    if (f == NULL) {
#if defined(__ANDROID__)
        return false;
#endif
        ERRNO_DIE(file);
    }
    do {
        fgets(buf, 1234, f);
        if (feof(f))
            die("could not find proc line %s", name);
    } while (!(strncmp(name, buf, strlen(name)) == 0 && buf[strlen(name)] == ' '));
    fclose(f);
    return true;
}

struct cpu_usage get_cpu_usage() {
    struct cpu_usage usage = {};
    char buf[1234];
    if (read_proc_line("/proc/stat", "cpu", buf))
        sscanf(buf, "cpu %"SCNu64" %"SCNu64" %"SCNu64" %"SCNu64"\n", &usage.user_ticks, &usage.system_ticks, &usage.idle_ticks, &usage.nice_ticks);
    return usage;
}

struct mem_usage get_mem_usage() {
    struct mem_usage usage;
    char buf[1234];

    read_proc_line("/proc/meminfo", "MemTotal:", buf);
    sscanf(buf, "MemTotal: %"PRIu64" kB\n", &usage.total);
    read_proc_line("/proc/meminfo", "MemFree:", buf);
    sscanf(buf, "MemFree: %"PRIu64" kB\n", &usage.free);
    read_proc_line("/proc/meminfo", "Active:", buf);
    sscanf(buf, "Active: %"PRIu64" kB\n", &usage.active);
    read_proc_line("/proc/meminfo", "Inactive:", buf);
    sscanf(buf, "Inactive: %"PRIu64" kB\n", &usage.inactive);

    // in bytes, as platform/darwin.c gives them
    usage.total *= 1024;
    usage.free *= 1024;
    usage.active *= 1024;
    usage.inactive *= 1024;
    return usage;
}

struct uptime_info get_uptime() {
    struct sysinfo info;
    sysinfo(&info);
    struct uptime_info uptime = {
        .uptime_ticks = info.uptime,
        .load_1m = info.loads[0],
        .load_5m = info.loads[1],
        .load_15m = info.loads[2],
    };
    return uptime;
}

uint64_t platform_phys_footprint(void) {
    // Resident pages, the second field of /proc/self/statm.
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL)
        return 0;
    uint64_t size_pages = 0, resident_pages = 0;
    int n = fscanf(f, "%"SCNu64" %"SCNu64, &size_pages, &resident_pages);
    fclose(f);
    return n == 2 ? resident_pages * platform_page_size() : 0;
}

uint64_t platform_host_ram(void) {
    long pages = sysconf(_SC_PHYS_PAGES);
    return pages > 0 ? (uint64_t) pages * platform_page_size() : 0;
}

int platform_fd_get_path(int fd, char *buf, size_t size) {
    char proc_fd[32];
    snprintf(proc_fd, sizeof(proc_fd), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(proc_fd, buf, size - 1);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return 0;
}

// Two shared mappings of one anonymous memory file: one writable, one
// executable.
int platform_jit_alloc(size_t len, void **rw, void **rx) {
    size_t page = platform_page_size();
    len = (len + page - 1) & ~(page - 1);
    // Android has the function from API 30 only, the system call before that.
    int fd = syscall(SYS_memfd_create, "ish-jit", MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    void *w = MAP_FAILED, *x = MAP_FAILED;
    if (ftruncate(fd, len) == 0)
        w = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (w != MAP_FAILED)
        x = mmap(NULL, len, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    int saved_errno = errno;
    close(fd);
    if (x == MAP_FAILED) {
        if (w != MAP_FAILED)
            munmap(w, len);
        errno = saved_errno;
        return -1;
    }
    *rw = w;
    *rx = x;
    return 0;
}

void platform_jit_flush(void *rx, size_t len) {
    __builtin___clear_cache((char *) rx, (char *) rx + len);
}

void platform_name_servers(char *buf, size_t size) {
    size_t used = 0;
    buf[0] = '\0';
#if !defined(__ANDROID__)
    // systemd-resolved's own address is on the host's loopback, which is not
    // the guest's; the servers it asks are in the other file.
    static const char *const files[] = {"/run/systemd/resolve/resolv.conf", "/etc/resolv.conf"};
    for (int i = 0; i < 2 && used == 0; i++) {
        FILE *f = fopen(files[i], "re");
        char line[256], address[64];
        while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
            if (sscanf(line, "nameserver %63s", address) == 1 && strchr(address, '%') == NULL && used + strlen(address) + 13 < size)
                used += snprintf(buf + used, size - used, "nameserver %s\n", address);
        }
        if (f != NULL)
            fclose(f);
    }
#endif
}

bool platform_punch_hole(int fd, off_t at, off_t size) {
    return fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, at, size) == 0;
}
