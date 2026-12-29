// The host layer on Windows. What ish needs of a POSIX system is in platform/nt.
#include <sys/sysinfo.h>
#include "platform/platform.h"

struct cpu_usage get_cpu_usage(void) {
    struct cpu_usage usage = {};
    px_cpu_ticks(&usage.user_ticks, &usage.system_ticks, &usage.idle_ticks);
    return usage;
}

struct mem_usage get_mem_usage(void) {
    struct sysinfo info;
    sysinfo(&info);
    return (struct mem_usage) {.total = info.totalram, .free = info.freeram, .active = info.totalram - info.freeram};
}

struct uptime_info get_uptime(void) {
    struct sysinfo info;
    sysinfo(&info);
    return (struct uptime_info) {.uptime_ticks = info.uptime};     // seconds, as platform/linux.c gives
}

uint64_t platform_phys_footprint(void) {
    return px_footprint();
}

uint64_t platform_host_ram(void) {
    return get_mem_usage().total;
}

int platform_fd_get_path(int fd, char *buf, size_t size) {
    return px_fd_path(fd, buf, size);
}

int platform_jit_alloc(size_t len, void **rw, void **rx) {
    return px_jit_alloc(len, rw, rx);
}

void platform_jit_flush(void *rx, size_t len) {
    px_jit_flush(rx, len);
}

bool platform_punch_hole(int fd, off_t at, off_t size) {
    return px_punch_hole(fd, at, size);
}

void platform_name_servers(char *buf, size_t size) {
    px_name_servers(buf, size);
}
