#ifndef PLATFORM_H
#define PLATFORM_H
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <unistd.h>
#include "misc.h"
#include "util/macopt.h"

// for some reason a tick is always 10ms
struct cpu_usage {
    uint64_t user_ticks;
    uint64_t system_ticks;
    uint64_t idle_ticks;
    uint64_t nice_ticks;
};
struct cpu_usage get_cpu_usage(void);

struct mem_usage {
    uint64_t total;
    uint64_t free;
    uint64_t active;
    uint64_t inactive;
};
struct mem_usage get_mem_usage(void);

struct uptime_info {
    uint64_t uptime_ticks;   // whole seconds since the host booted
    uint64_t load_1m, load_5m, load_15m;
#if ISH_MAC_OPT
    uint64_t uptime_centis;  // the same in hundredths of a second
#endif
};
struct uptime_info get_uptime(void);

// Host differences go through these. The ARM64 guest runs on aarch64 XNU
// (iOS, macOS) and aarch64 Linux hosts; both are POSIX.

// The host signal sent to a thread to interrupt its blocking host call: guest
// signal delivery, timers, sockrestart and the exit safety valve. SIGUSR1 on
// XNU and Linux (glibc). Android's runtime uses SIGUSR1 itself and blocks it
// in its threads, so there it is a real-time signal: bionic's SIGRTMIN is the
// first one it does not use.
static inline int platform_interrupt_signal(void) {
#if defined(__ANDROID__)
    return SIGRTMIN + 3;
#else
    return SIGUSR1;
#endif
}

// The host's page size: 16 KB on Apple arm64, 4 KB on most Linux hosts.
static inline size_t platform_page_size(void) {
    return (size_t) sysconf(_SC_PAGESIZE);
}

// Whether the host directory dirfd can hold hard links. Tries it once: makes a
// file in the directory, links it to a second name, removes both. False with
// errno set when the directory refuses the link, or the probe file cannot be
// made at all.
bool platform_dir_supports_hardlinks(int dirfd);

// This process's physical memory footprint and the host's physical RAM, in
// bytes; 0 when the host cannot tell.
uint64_t platform_phys_footprint(void);
uint64_t platform_host_ram(void);

// The path of the host file or directory open as fd: F_GETPATH on XNU,
// /proc/self/fd on Linux. size is at least PATH_MAX. Returns 0, or -1.
int platform_fd_get_path(int fd, char *buf, size_t size);

// Takes a part out of the middle of a file, which then reads as zeros, also where it is mapped. at and size are multiples of
// 64 KB. False where the host or the file system cannot: write zeros.
bool platform_punch_hole(int fd, off_t at, off_t size);

// Whether a file can be cut while it is mapped: the pages behind its end are gone then,
// which is SIGBUS for the program that touches them. Windows refuses.
#if defined(_WIN32) || defined(PLATFORM_NT)
#define PLATFORM_CUTS_MAPPED 0
#else
#define PLATFORM_CUTS_MAPPED 1
#endif

// The struct timespec fields of a struct stat: st_atim etc. on Linux, named
// st_atimespec etc. on XNU.
#if defined(__APPLE__)
#define PLATFORM_ST_ATIM st_atimespec
#define PLATFORM_ST_MTIM st_mtimespec
#define PLATFORM_ST_CTIM st_ctimespec
#else
#define PLATFORM_ST_ATIM st_atim
#define PLATFORM_ST_MTIM st_mtim
#define PLATFORM_ST_CTIM st_ctim
#endif

// A copy of a descriptor of the embedding app's, for ish's own use. On Windows
// the app's are the C runtime's, and ish's are platform/nt's.
#if defined(PLATFORM_NT)
#define platform_dup_host_fd px_from_crt
#else
#define platform_dup_host_fd dup
#endif

// The name servers the host uses, as lines of resolv.conf. Nothing where only
// the app can find out: Android, and Apple's systems (the app's bridge asks).
void platform_name_servers(char *buf, size_t size);

// Whether mmap() of a file may ask for more than the file has and gets zeros
// there, private mappings included.
#if defined(PLATFORM_NT)
#define PLATFORM_MMAP_PAST_EOF 1
#else
#define PLATFORM_MMAP_PAST_EOF 0
#endif

// Optional, for a native JIT. Maps len bytes (rounded up to the page size)
// twice: *rw writable, *rx executable, two views of the same memory. Returns 0,
// or -1 with errno set.
int platform_jit_alloc(size_t len, void **rw, void **rx);
// Makes instructions written through the rw view visible to execution at rx.
void platform_jit_flush(void *rx, size_t len);

#endif
