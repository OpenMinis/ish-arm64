#include <sys/utsname.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/clone.h"
#include "platform/platform.h"
#include "kernel/mm.h"
#include "kernel/ns.h"
#include "kernel/task.h"

#if __APPLE__
#include <sys/sysctl.h>
#elif __linux__
#include <sys/sysinfo.h>
#endif

#define SYSINFO_DEBUG 0

const char *uname_version = "SUPER AWESOME";
const char *uname_hostname_override = NULL;

static struct uts_ns first_uts = {
    .ns = {.refcount = 1, .number = 4026531838u, .type = &uts_ns_type},
    .lock = LOCK_INITIALIZER,
    .domainname = "(none)",
};
static struct ns *uts_ns_copy(struct ns *old_ns) {
    struct uts_ns *old = (struct uts_ns *) old_ns, *new = calloc(1, sizeof(*new));
    if (new == NULL)
        return NULL;
    ns_init(&new->ns, &uts_ns_type);
    lock_init(&new->lock);
    lock(&old->lock);
    memcpy(new->hostname, old->hostname, sizeof(new->hostname));
    memcpy(new->domainname, old->domainname, sizeof(new->domainname));
    unlock(&old->lock);
    return &new->ns;
}
static void uts_ns_free(struct ns *ns) {
    free(ns);
}
const struct ns_type uts_ns_type = {"uts", CLONE_NEWUTS_, &first_uts.ns, uts_ns_copy, uts_ns_free};

void do_uname(struct uname *uts) {
    struct utsname real_uname;
    uname(&real_uname);
    const char *hostname = real_uname.nodename;
    if (uname_hostname_override)
        hostname = uname_hostname_override;

    memset(uts, 0, sizeof(struct uname));
    strcpy(uts->system, "Linux");
    snprintf(uts->hostname, sizeof(uts->hostname), "%s", hostname);
    struct uts_ns *ns = (struct uts_ns *) ns_current(NS_UTS);
    lock(&ns->lock);
    if (ns->hostname[0] != '\0')
        strcpy(uts->hostname, ns->hostname);
    strcpy(uts->domain, ns->domainname);
    unlock(&ns->lock);
    strcpy(uts->release, "4.20.69-ish");
    snprintf(uts->version, sizeof(uts->version), "%s %s %s", uname_version, __DATE__, __TIME__);
#if defined(GUEST_ARM64)
    strcpy(uts->arch, "aarch64");
#elif defined(GUEST_X86_64)
    strcpy(uts->arch, "x86_64");
#else
    strcpy(uts->arch, "i686");
#endif
}

dword_t sys_uname(addr_t uts_addr) {
    struct uname uts;
    do_uname(&uts);
    if (user_put(uts_addr, uts))
        return _EFAULT;
    return 0;
}

static dword_t set_name(addr_t addr, dword_t len, bool domain) {
    if (!root_in(ns_current(NS_UTS)->user))
        return _EPERM;
    char name[65] = "";
    if (len >= sizeof(name))
        return _EINVAL;
    if (user_read(addr, name, len))
        return _EFAULT;
    struct uts_ns *ns = (struct uts_ns *) ns_current(NS_UTS);
    lock(&ns->lock);
    memcpy(domain ? ns->domainname : ns->hostname, name, sizeof(name));
    unlock(&ns->lock);
    return 0;
}
dword_t sys_sethostname(addr_t addr, dword_t len) {
    STRACE("sethostname(%#x, %d)", addr, len);
    return set_name(addr, len, false);
}
dword_t sys_setdomainname(addr_t addr, dword_t len) {
    STRACE("setdomainname(%#x, %d)", addr, len);
    return set_name(addr, len, true);
}

#if __APPLE__ || defined(_WIN32)
static uint64_t get_total_ram() {
#if __APPLE__
    uint64_t total_ram = 0;
    size_t len = sizeof(total_ram);
    sysctlbyname("hw.memsize", &total_ram, &len, NULL, 0);
    return total_ram;
#else
    uint64_t total_ram, avail;
    px_mem_info(&total_ram, &avail);
    return total_ram;
#endif
}
// The memory view (kernel/mm.h): the host's allowance for this process when
// a feed is installed, host RAM capped at 4GB otherwise.
uint64_t ish_guest_ram_bytes(void) {
    uint64_t total = get_total_ram();
    uint64_t limit = ish_mem_limit_bytes();
    uint64_t cap = limit != 0 ? 16ULL << 30 : 4ULL << 30;
    if (limit != 0 && limit < total)
        total = limit;
    return total > cap ? cap : total;
}
// The live headroom when a feed is installed; the caller's legacy figure
// otherwise. Never more than the total.
uint64_t ish_guest_free_bytes(uint64_t legacy_free) {
    uint64_t total = ish_guest_ram_bytes();
    uint64_t free = ish_mem_limit_bytes() != 0 ? ish_mem_avail_bytes() : legacy_free;
    return free > total ? total : free;
}

static void sysinfo_specific(struct sys_info *info) {
    uint64_t total_ram = get_total_ram();
#if defined(GUEST_64BIT)
    total_ram = ish_guest_ram_bytes();
    info->totalram = total_ram;
    info->mem_unit = 1;

    // Legacy figure: what the ledger has not charged yet. Without a feed,
    // freeram=0 made runtimes think memory was exhausted.
    uint64_t legacy_free;
#if ANON_MMAP_LIMIT_PAGES > 0
    extern _Atomic long anon_page_count;
    long used_pages = atomic_load(&anon_page_count);
    uint64_t used_bytes = (uint64_t)(used_pages > 0 ? used_pages : 0) * 4096;
    legacy_free = used_bytes < total_ram ? total_ram - used_bytes : 0;
#else
    legacy_free = total_ram / 2;  // fallback: report 50% free
#endif
    info->freeram = ish_guest_free_bytes(legacy_free);
#else
    // For x86, scale down to 32-bit with mem_unit
    if (total_ram > UINT32_MAX) {
        info->mem_unit = (uint32_t)(total_ram / UINT32_MAX) + 1;
        info->totalram = (uint32_t)(total_ram / info->mem_unit);
    } else {
        info->mem_unit = 1;
        info->totalram = (uint32_t)total_ram;
    }
#endif
}
#elif __linux__
// The memory view (kernel/mm.h), Linux host: see the Apple/Windows twin above.
uint64_t ish_guest_ram_bytes(void) {
    struct sysinfo si;
    uint64_t total = sysinfo(&si) == 0 ? (uint64_t) si.totalram * si.mem_unit : 0;
    uint64_t limit = ish_mem_limit_bytes();
    uint64_t cap = limit != 0 ? 16ULL << 30 : 4ULL << 30;
    if (limit != 0 && limit < total)
        total = limit;
    return total > cap ? cap : total;
}
uint64_t ish_guest_free_bytes(uint64_t legacy_free) {
    uint64_t total = ish_guest_ram_bytes();
    uint64_t free = ish_mem_limit_bytes() != 0 ? ish_mem_avail_bytes() : legacy_free;
    return free > total ? total : free;
}
static void sysinfo_specific(struct sys_info *info) {
    struct sysinfo host_info;
    sysinfo(&host_info);
    info->totalram = host_info.totalram;
    info->freeram = host_info.freeram;
    info->sharedram = host_info.sharedram;
    info->totalswap = host_info.totalswap;
    info->freeswap = host_info.freeswap;
    info->procs = host_info.procs;
    info->totalhigh = host_info.totalhigh;
    info->freehigh = host_info.freehigh;
    info->mem_unit = host_info.mem_unit;
}
#endif

dword_t sys_sysinfo(addr_t info_addr) {
    struct sys_info info = {0};
    struct uptime_info uptime = get_uptime();
    info.uptime = uptime.uptime_ticks;
    info.loads[0] = uptime.load_1m;
    info.loads[1] = uptime.load_5m;
    info.loads[2] = uptime.load_15m;
    sysinfo_specific(&info);

#if defined(GUEST_ARM64)
    // glibc static binaries sometimes call sysinfo with the __stack_chk_guard address
    // as the buffer. This is a quirk of glibc's raise()/abort() implementation.
    // The canary address is typically in .data.rel.ro section.
    // We detect this by checking if the address is in that range and preserving
    // the first 8 bytes (the canary value).
    //
    // Known canary address: 0x613870 for busybox-static (glibc)
    // Check if this looks like a canary address by seeing if we'd overwrite
    // a value that looks like a canary (high entropy, low byte is 0)
    uint64_t existing_value = 0;
    if (user_get(info_addr, existing_value) == 0) {
        // Check if this looks like a canary: non-zero, low byte is 0
        if (existing_value != 0 && (existing_value & 0xFF) == 0) {
            // Write sysinfo data starting AFTER the canary (skip first 8 bytes)
            // This means info.uptime won't be written, which is acceptable
            if (user_write(info_addr + 8, ((char*)&info) + 8, sizeof(info) - 8))
                return _EFAULT;
            return 0;
        }
    }
#endif

    if (user_put(info_addr, info))
        return _EFAULT;
    return 0;
}
