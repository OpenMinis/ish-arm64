// What the host this build runs on can do for ish, as build-time capabilities.
// Code that needs a capability tests its macro here, never the operating
// system: _WIN32 / __APPLE__ / __linux__ belong in platform/<os>/ alone.
// (Runtime support - a hypervisor present, a sandbox allowing it - is asked
// of the capability's own interface: px_vm_supported(), hvf_on() ...)
#ifndef PLATFORM_HOST_H
#define PLATFORM_HOST_H

// The guest window: the x86_64 guest's low 4GB at one place in the host's
// address space, reached by translated code without a check (FASTMEM in
// kernel/memory.h, platform/hostmem.h). Windows: VirtualAlloc with write
// watch; Linux: a memfd mapped shared, so that another process can map it.
#if defined(GUEST_X86_64) && (defined(_WIN32) || (defined(__linux__) && defined(__x86_64__)))
#define ISH_HOST_WINDOW 1
#else
#define ISH_HOST_WINDOW 0
#endif

// The window is a file (Linux' memfd): a file's pages go in it with
// px_fm_fill, without a page fault for each as a read into its memory takes.
#if ISH_HOST_WINDOW && defined(__linux__)
#define ISH_HOST_WINDOW_FILL 1
#else
#define ISH_HOST_WINDOW_FILL 0
#endif

// Address spaces run as is by a host backend, on the window
// (asbestos/guest-x86_64/vm.c): Windows Hypervisor Platform (whp.c); Linux,
// a host process per address space whose system calls come back to ish
// (platform/linux/hostproc.c). Needs the window.
#define ISH_HOST_VM ISH_HOST_WINDOW

// A page such a backend misses costs so much (a VM exit) that kernel/memory.c
// reads mapped files in ahead and keeps unmapped pages to use again. Not
// where a miss is a signal in a helper process: reading in what is never
// used costs more there.
#if ISH_HOST_VM && defined(_WIN32)
#define ISH_HOST_VM_EAGER 1
#else
#define ISH_HOST_VM_EAGER 0
#endif

#endif
