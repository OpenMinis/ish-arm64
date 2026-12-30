// What is left of the C library: the system's facts, random numbers, strings.
#include "platform/nt/nt.h"
#include <bcrypt.h>
#include <psapi.h>
#include <stdio.h>

NTSYSAPI NTSTATUS NTAPI RtlGetVersion(OSVERSIONINFOW *);

int px_getrandom(void *buf, size_t size) {
    nt_touch(buf, size, true);
    return BCryptGenRandom(NULL, buf, (ULONG) size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? (int) size : fail(EIO);
}

int px_uname(struct px_utsname *name) {
    OSVERSIONINFOW version = {.dwOSVersionInfoSize = sizeof(version)};
    RtlGetVersion(&version);
    *name = (struct px_utsname) {.sysname = "Windows", .version = "ish"};
    snprintf(name->release, sizeof(name->release), "%lu.%lu.%lu", version.dwMajorVersion, version.dwMinorVersion, version.dwBuildNumber);
    WCHAR wide[64];
    DWORD size = 64;
    if (!GetComputerNameExW(ComputerNameDnsHostname, wide, &size) || nt_utf8(wide, (int) size, name->nodename, sizeof(name->nodename)) < 0)
        strcpy(name->nodename, "localhost");
#if defined(__aarch64__)
    strcpy(name->machine, "aarch64");
#else
    strcpy(name->machine, "x86_64");
#endif
    return 0;
}

int px_sysinfo(struct px_sysinfo *info) {
    MEMORYSTATUSEX memory = {.dwLength = sizeof(memory)};
    GlobalMemoryStatusEx(&memory);
    *info = (struct px_sysinfo) {.uptime = (int64_t) (GetTickCount64() / 1000), .totalram = memory.ullTotalPhys, .freeram = memory.ullAvailPhys, .procs = 1, .mem_unit = 1};
    return 0;
}

#ifndef PF_ARM_SHA512_INSTRUCTIONS_AVAILABLE
#define PF_ARM_SHA512_INSTRUCTIONS_AVAILABLE 65
#endif
bool px_has_sha512(void) {
    // A Windows that does not know the question says no.
    return IsProcessorFeaturePresent(PF_ARM_SHA512_INSTRUCTIONS_AVAILABLE);
}
bool px_has_crypto(void) { return IsProcessorFeaturePresent(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE); }

int64_t px_sysconf(int name) {
    MEMORYSTATUSEX memory = {.dwLength = sizeof(memory)};
    switch (name) {
    case PX_SC_PAGESIZE: return 4096;
    case PX_SC_NPROCESSORS_CONF:
    case PX_SC_NPROCESSORS_ONLN: return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    case PX_SC_PHYS_PAGES: GlobalMemoryStatusEx(&memory); return (int64_t) (memory.ullTotalPhys / 4096);
    case PX_SC_AVPHYS_PAGES: GlobalMemoryStatusEx(&memory); return (int64_t) (memory.ullAvailPhys / 4096);
    case PX_SC_CLK_TCK: return 100;
    default: return fail(EINVAL);
    }
}

static struct px_timeval from_ticks(FILETIME t) {
    uint64_t us = ((uint64_t) t.dwHighDateTime << 32 | t.dwLowDateTime) / 10;
    return (struct px_timeval) {(int64_t) (us / 1000000), (int64_t) (us % 1000000)};
}
int px_getrusage(int who, struct px_rusage *usage) {
    FILETIME a, b, kernel, user;
    *usage = (struct px_rusage) {0};
    if (who == 1)
        GetThreadTimes(GetCurrentThread(), &a, &b, &kernel, &user);
    else if (who == 0)
        GetProcessTimes(GetCurrentProcess(), &a, &b, &kernel, &user);
    else
        return 0;
    usage->ru_utime = from_ticks(user);
    usage->ru_stime = from_ticks(kernel);
    PROCESS_MEMORY_COUNTERS memory = {.cb = sizeof(memory)};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)))
        usage->ru_maxrss = (int64_t) (memory.PeakWorkingSetSize / 1024);
    return 0;
}

void *px_memmem(const void *hay, size_t hay_size, const void *needle, size_t needle_size) {
    const char *h = hay;
    if (needle_size == 0)
        return (void *) h;
    for (; hay_size >= needle_size; h++, hay_size--) {
        const char *at = memchr(h, *(const char *) needle, hay_size - needle_size + 1);
        if (at == NULL)
            return NULL;
        hay_size -= (size_t) (at - h);
        h = at;
        if (memcmp(h, needle, needle_size) == 0)
            return (void *) h;
    }
    return NULL;
}
size_t px_strlcpy(char *to, const char *from, size_t size) {
    size_t len = strlen(from);
    if (size > 0) {
        size_t n = len < size - 1 ? len : size - 1;
        memcpy(to, from, n);
        to[n] = '\0';
    }
    return len;
}
size_t px_strlcat(char *to, const char *from, size_t size) {
    size_t used = strnlen(to, size);
    return used == size ? size + strlen(from) : used + px_strlcpy(to + used, from, size - used);
}
char *px_strsep(char **rest, const char *between) {
    char *part = *rest;
    if (part == NULL)
        return NULL;
    char *end = part + strcspn(part, between);
    *rest = *end != '\0' ? end + 1 : NULL;
    *end = '\0';
    return part;
}

char *px_strndup(const char *s, size_t size) {
    size_t n = strnlen(s, size);
    char *copy = malloc(n + 1);
    if (copy != NULL) {
        memcpy(copy, s, n);
        copy[n] = '\0';
    }
    return copy;
}

// For platform/windows.c

static uint64_t ticks(FILETIME t) { return ((uint64_t) t.dwHighDateTime << 32 | t.dwLowDateTime) / 100000; }   // 10 ms
void px_cpu_ticks(uint64_t *user, uint64_t *system, uint64_t *idle) {
    FILETIME i, k, u;
    GetSystemTimes(&i, &k, &u);
    *user = ticks(u);
    *system = ticks(k) - ticks(i);      // it counts the idle time too
    *idle = ticks(i);
}

// What counts against the system's limit: pages of our own, whether in memory or not.
uint64_t px_footprint(void) {
    PROCESS_MEMORY_COUNTERS_EX memory = {.cb = sizeof(memory)};
    return GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *) &memory, sizeof(memory)) ? memory.PrivateUsage : 0;
}

int px_jit_alloc(size_t len, void **rw, void **rx) {
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, (DWORD) ((uint64_t) len >> 32), (DWORD) len, NULL);
    if (section == NULL)
        return fail(ENOMEM);
    *rw = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, len);
    *rx = MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, len);
    CloseHandle(section);
    if (*rw != NULL && *rx != NULL)
        return 0;
    if (*rw != NULL)
        UnmapViewOfFile(*rw);
    if (*rx != NULL)
        UnmapViewOfFile(*rx);
    return fail(ENOMEM);
}
void px_jit_flush(void *rx, size_t len) { FlushInstructionCache(GetCurrentProcess(), rx, len); }

int px_kill(int pid, int sig) {
    (void) pid, (void) sig;
    errno = ENOSYS;
    return -1;
}

unsigned long px_hwcap(void) {
    unsigned long cap = 0x7;    // FP ASIMD EVTSTRM
#if defined(__aarch64__)
    if (IsProcessorFeaturePresent(30))  // PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE
        cap |= 1 << 3 | 1 << 4 | 1 << 5 | 1 << 6;
    if (IsProcessorFeaturePresent(31))  // PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE
        cap |= 1 << 7;
    if (IsProcessorFeaturePresent(34))  // PF_ARM_V81_ATOMIC_INSTRUCTIONS_AVAILABLE
        cap |= 1 << 8;
    if (IsProcessorFeaturePresent(43))  // PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE
        cap |= 1 << 20;
    if (px_has_sha512())
        cap |= 1 << 21;
#endif
    return cap;
}

int px_fnmatch(const char *pattern, const char *name, int flags) {
    for (; *pattern != '\0'; pattern++, name++) {
        if (*pattern == '*') {
            for (;; name++) {
                if (px_fnmatch(pattern + 1, name, flags) == 0)
                    return 0;
                if (*name == '\0')
                    return 1;
            }
        }
        if (*name == '\0' || (*pattern != '?' && *pattern != *name))
            return 1;
    }
    return *name != '\0';
}
