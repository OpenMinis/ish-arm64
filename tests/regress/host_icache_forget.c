// [FIX-261212-14] kernel/icache_forget.h: cache maintenance on a host page the
// host keeps closed (a guest PROT_NONE mapping shown to a Hypervisor.framework
// VM) must not fault, and must leave the page as closed as it was.
//
// Build and run on a macOS arm64 host:
//   cc -I. -o /tmp/host_icache_forget tests/regress/host_icache_forget.c && /tmp/host_icache_forget
// The first case shows the crash the fix is for: plain sys_icache_invalidate()
// on such a page dies with SIGBUS (in a child, so the test goes on).
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "kernel/icache_forget.h"

static int failures;
#define CHECK(cond, what) do { \
    if (cond) printf("  ok    %s\n", what); else { printf("  FAIL  %s\n", what); failures++; } \
} while (0)

static vm_prot_t prot_of(char *p) {
    mach_vm_address_t at = (mach_vm_address_t) (uintptr_t) p;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t) &info, &count,
                       &object) != KERN_SUCCESS || at > (mach_vm_address_t) (uintptr_t) p)
        return -1;
    return info.protection;
}

int main(void) {
    size_t size = 48 << 20;   // a JVM's code cache, reserved
    char *res = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    char *p = res + (5 << 20) + 0x1000;   // a 4K guest page inside a 16K host page

    pid_t pid = fork();
    if (pid == 0) {
        sys_icache_invalidate(p, 4096);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && (WTERMSIG(st) == SIGBUS || WTERMSIG(st) == SIGSEGV),
          "plain sys_icache_invalidate on a closed page faults (the crash)");

    CHECK(icache_forget(p, 4096) == 1, "icache_forget opens a closed page for the maintenance");
    CHECK(prot_of(p) == VM_PROT_NONE, "and closes it again");

    char *open_page = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    memset(open_page, 0, 4096);
    CHECK(icache_forget(open_page, 4096) == 0, "a readable page is invalidated as it is");
    CHECK(prot_of(open_page) == (VM_PROT_READ | VM_PROT_WRITE), "and keeps its protection");

    // the second crash: a range starting in a readable host page and running
    // into a closed one (16K from a 4K-aligned address)
    char *two = mmap(NULL, 2 * vm_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    memset(two, 0, vm_page_size);
    mprotect(two + vm_page_size, vm_page_size, PROT_NONE);
    CHECK(icache_forget(two + vm_page_size - 4096, vm_page_size) == 1,
          "a range running into a closed host page opens only that one");
    CHECK(prot_of(two) == (VM_PROT_READ | VM_PROT_WRITE) && prot_of(two + vm_page_size) == VM_PROT_NONE,
          "and both keep their protection");

    munmap(res, size);
    CHECK(icache_forget(p, 4096) == 0, "an unmapped page is skipped");

    printf(failures ? "FAILED: %d\n" : "all passed\n", failures);
    return failures != 0;
}
