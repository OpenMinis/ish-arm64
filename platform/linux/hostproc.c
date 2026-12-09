// Address spaces run as is on Linux (platform/hostmem.h's px_vm_*, for
// asbestos/guest-x86_64/vm.c): planned as a host process per address space
// mapping the window's memfd (platform/linux/window.c) at the guest's own
// addresses, its system calls and faults caught (seccomp, SIGSEGV) and handed
// to ish through a mailbox, as whp.c's stub does in a VM. Not there yet: no
// backend, so address spaces are translated.
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "platform/hostmem.h"

bool px_vm_verbose;
void (*px_about_to_block)(void);

bool px_vm_supported(void) { return false; }
bool px_vm_present(void) { return false; }
void px_vm_prepare(bool check) { (void) check; }
void px_vm_cpuid(uint32_t leaf, uint32_t eax, uint32_t ebx, uint32_t ecx, uint32_t edx) {
    (void) leaf; (void) eax; (void) ebx; (void) ecx; (void) edx;
}
struct px_vm *px_vm_new(void) { return NULL; }
void px_vm_attach(struct px_vm *vm, void *window) { (void) vm; (void) window; }
void px_vm_detach(struct px_vm *vm) { (void) vm; }
void *px_vm_window(struct px_vm *vm) { (void) vm; return NULL; }
void px_vm_forget(void *window) { (void) window; }
int px_vm_vcpu(struct px_vm *vm) { (void) vm; return -1; }
void px_vm_vcpu_release(struct px_vm *vm, int vp) { (void) vm; (void) vp; }
struct px_vm_mailbox *px_vm_mailbox(struct px_vm *vm, int vp) { (void) vm; (void) vp; return NULL; }
int px_vm_wait(struct px_vm *vm, int vp, struct px_vm_exit *x, volatile bool *poked) {
    (void) vm; (void) vp; (void) x; (void) poked;
    return -1;
}
void px_vm_answer(struct px_vm *vm, int vp, uint64_t rax) { (void) vm; (void) vp; (void) rax; }
void px_vm_answer_full(struct px_vm *vm, int vp) { (void) vm; (void) vp; }
bool px_vm_get(struct px_vm *vm, int vp, struct px_vm_regs *r) { (void) vm; (void) vp; (void) r; return false; }
bool px_vm_set(struct px_vm *vm, int vp, const struct px_vm_regs *r) { (void) vm; (void) vp; (void) r; return false; }
bool px_vm_get_sse(struct px_vm *vm, int vp, void *xmm16, uint32_t *mxcsr) {
    (void) vm; (void) vp; (void) xmm16; (void) mxcsr;
    return false;
}
bool px_vm_set_sse(struct px_vm *vm, int vp, const void *xmm16, uint32_t mxcsr) {
    (void) vm; (void) vp; (void) xmm16; (void) mxcsr;
    return false;
}
void px_vm_go(struct px_vm *vm, int vp) { (void) vm; (void) vp; }
void px_vm_cancel(struct px_vm *vm, int vp) { (void) vm; (void) vp; }
uint64_t px_vm_stub_stops(void) { return 0; }
bool px_vm_stopped_waiting(struct px_vm *vm, int vp) { (void) vm; (void) vp; return false; }
void px_vm_counters(uint64_t *nested_faults, uint64_t *nested_us, uint64_t *intercepts, uint64_t *run_us) {
    *nested_faults = *nested_us = *intercepts = *run_us = 0;
}
void px_vm_populate_stats(uint64_t *calls, uint64_t *bytes, uint64_t *us) { *calls = *bytes = *us = 0; }
bool px_vm_map_page(struct px_vm *vm, uint64_t va, void *host, void *base, size_t size, bool write, bool exec) {
    (void) vm; (void) va; (void) host; (void) base; (void) size; (void) write; (void) exec;
    return false;
}
bool px_vm_unmap_pages(struct px_vm *vm, uint64_t va, uint64_t len) { (void) vm; (void) va; (void) len; return false; }
void px_vm_shootdown(struct px_vm *vm) { (void) vm; }
void px_vm_hold(struct px_vm *vm, bool hold) { (void) vm; (void) hold; }
void px_vm_forget_host(void *host, size_t len) { (void) host; (void) len; }
void px_vm_populate(void *addr, size_t len, bool write) { (void) addr; (void) len; (void) write; }
