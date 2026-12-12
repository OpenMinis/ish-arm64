#ifndef KERNEL_ICACHE_FORGET_H
#define KERNEL_ICACHE_FORGET_H
// The instruction caches forget [p, p + len) (within one host page), through
// the host's own mapping of it (macOS). kernel/hvf.c, and
// tests/regress/host_icache_forget.c, which runs it on the host.
//
// That mapping may let nothing through while a Hypervisor.framework VM's does:
// a guest PROT_NONE mapping is host PROT_NONE memory (kernel/memory.c
// pt_map_nothing), and the VM is shown it all the same (kernel/hvf.c
// put_page). Cache maintenance there faults like a store: SIGBUS, the whole
// app gone (FIX-261212-14, a JVM's 48MB code cache, reserved PROT_NONE, with
// the pages around its code mapped for an instruction fetch). Such a page is
// opened to reads for the maintenance and given its protection back: the
// callers hold mem->lock for reading, and protections only change under its
// write lock, so what is put back is still right. 1 if it was opened, 0 if
// not (readable already, or nothing mapped there: nothing cached through it
// either), -1 if it could not be opened (then nothing was done).
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>

static inline int icache_forget(char *p, size_t len) {
    mach_vm_size_t host_page = vm_page_size;
    mach_vm_address_t hp = (mach_vm_address_t) (uintptr_t) p & ~(host_page - 1);
    mach_vm_address_t at = hp;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t) &info, &count, &object) != KERN_SUCCESS || at > hp)
        return 0;
    if (info.protection & VM_PROT_READ) {
        sys_icache_invalidate(p, len);
        return 0;
    }
    if (!(info.max_protection & VM_PROT_READ) ||
            mach_vm_protect(mach_task_self(), hp, host_page, FALSE, info.protection | VM_PROT_READ) != KERN_SUCCESS)
        return -1;
    sys_icache_invalidate(p, len);
    mach_vm_protect(mach_task_self(), hp, host_page, FALSE, info.protection);
    return 1;
}

#endif
