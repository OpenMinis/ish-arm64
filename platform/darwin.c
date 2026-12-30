#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include "platform/platform.h"
#include "debug.h"

// mach_host_self() adds a uref to the host port name on every call; calling it
// per-read leaks refs and can saturate the name's uref count under guests that
// poll /proc/meminfo or /proc/stat at high frequency (e.g. node/V8), after
// which host_info()/host_statistics64() start failing. Resolve it once.
static host_t cached_host_self(void) {
    static host_t host = HOST_NULL;
    if (host == HOST_NULL)
        host = mach_host_self();
    return host;
}

struct cpu_usage get_cpu_usage() {
    host_cpu_load_info_data_t load;
    mach_msg_type_number_t fuck = HOST_CPU_LOAD_INFO_COUNT;
    struct cpu_usage usage = {};
    if (host_statistics(cached_host_self(), HOST_CPU_LOAD_INFO, (host_info_t) &load, &fuck) != KERN_SUCCESS)
        return usage;
    usage.user_ticks = load.cpu_ticks[CPU_STATE_USER];
    usage.system_ticks = load.cpu_ticks[CPU_STATE_SYSTEM];
    usage.idle_ticks = load.cpu_ticks[CPU_STATE_IDLE];
    usage.nice_ticks = load.cpu_ticks[CPU_STATE_NICE];
    return usage;
}

struct mem_usage get_mem_usage() {
    // Last successful reading; served as a fallback so a transient (or
    // OS-beta-induced) host_info failure degrades /proc/meminfo instead of
    // aborting the whole app. Benign data race: stale/torn stats are fine here.
    static struct mem_usage last_good;
    static bool have_last_good = false;

    host_basic_info_data_t basic = {};
    mach_msg_type_number_t fuck = HOST_BASIC_INFO_COUNT;
    kern_return_t status = host_info(cached_host_self(), HOST_BASIC_INFO, (host_info_t) &basic, &fuck);
    vm_statistics64_data_t vm = {};
    if (status == KERN_SUCCESS) {
        fuck = HOST_VM_INFO64_COUNT;
        status = host_statistics64(cached_host_self(), HOST_VM_INFO64, (host_info_t) &vm, &fuck);
    }
    if (status != KERN_SUCCESS) {
        printk("WARNING: get_mem_usage: host_info/host_statistics64 failed (kr=%d), using fallback\n", status);
        if (have_last_good)
            return last_good;
        struct mem_usage fallback = {};
        uint64_t memsize = 0;
        size_t size = sizeof(memsize);
        if (sysctlbyname("hw.memsize", &memsize, &size, NULL, 0) != 0 || memsize == 0)
            memsize = 4ULL * 1024 * 1024 * 1024;
        fallback.total = memsize;
        fallback.free = memsize / 4;
        fallback.active = memsize / 4;
        fallback.inactive = memsize / 4;
        return fallback;
    }

    struct mem_usage usage;
    usage.total = basic.max_mem;
    usage.free = vm.free_count * vm_page_size;
    usage.active = vm.active_count * vm_page_size;
    usage.inactive = vm.inactive_count * vm_page_size;
    last_good = usage;
    have_last_good = true;
    return usage;
}

struct uptime_info get_uptime() {
    uint64_t kern_boottime[2];
    size_t size = sizeof(kern_boottime);
    sysctlbyname("kern.boottime", &kern_boottime, &size, NULL, 0);
    struct timeval now;
    gettimeofday(&now, NULL);

    struct {
        uint32_t ldavg[3];
        long scale;
    } vm_loadavg;
    size = sizeof(vm_loadavg);
    sysctlbyname("vm.loadavg", &vm_loadavg, &size, NULL, 0);

    // linux wants the scale to be 16 bits
    for (int i = 0; i < 3; i++) {
        if (FSHIFT < 16)
            vm_loadavg.ldavg[i] <<= 16 - FSHIFT;
        else
            vm_loadavg.ldavg[i] >>= FSHIFT - 16;
    }

    struct uptime_info uptime = {
        .uptime_ticks = now.tv_sec - kern_boottime[0],
        .load_1m = vm_loadavg.ldavg[0],
        .load_5m = vm_loadavg.ldavg[1],
        .load_15m = vm_loadavg.ldavg[2],
#if ISH_MAC_OPT
        // kern.boottime is a struct timeval: tv_usec in the low half of [1]
        .uptime_centis = (uint64_t) (((int64_t) now.tv_sec - (int64_t) kern_boottime[0]) * 100 +
                                     ((int64_t) now.tv_usec - (int64_t) (uint32_t) kern_boottime[1]) / 10000),
#endif
    };
    return uptime;
}

uint64_t platform_phys_footprint(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS)
        return 0;
    return (uint64_t) info.phys_footprint;
}

uint64_t platform_host_ram(void) {
    uint64_t bytes = 0;
    size_t len = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &len, NULL, 0) != 0)
        return 0;
    return bytes;
}

int platform_fd_get_path(int fd, char *buf, size_t size) {
    (void) size;   // F_GETPATH writes at most MAXPATHLEN bytes
    return fcntl(fd, F_GETPATH, buf);
}

// The dual mapping asbestos/guest-arm64/jit.c uses on iOS: vm_remap gives a
// second view of the writable pages, which is then made executable.
int platform_jit_alloc(size_t len, void **rw, void **rx) {
    size_t page = platform_page_size();
    len = (len + page - 1) & ~(page - 1);
    void *w = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (w == MAP_FAILED)
        return -1;
    vm_address_t x = 0;
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &x, len, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                (vm_address_t) w, false, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        munmap(w, len);
        errno = ENOMEM;
        return -1;
    }
    if (mprotect((void *) x, len, PROT_READ | PROT_EXEC) != 0) {
        int saved_errno = errno;
        munmap((void *) x, len);
        munmap(w, len);
        errno = saved_errno;
        return -1;
    }
    *rw = w;
    *rx = (void *) x;
    return 0;
}

void platform_jit_flush(void *rx, size_t len) {
    sys_icache_invalidate(rx, len);
}

void platform_name_servers(char *buf, size_t size) {
    if (size > 0)
        buf[0] = '\0';
}

bool platform_punch_hole(int fd, off_t at, off_t size) {
    struct fpunchhole hole = {.fp_offset = at, .fp_length = size};
    return fcntl(fd, F_PUNCHHOLE, &hole) == 0;
}
