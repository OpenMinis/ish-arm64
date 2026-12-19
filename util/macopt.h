#ifndef UTIL_MACOPT_H
#define UTIL_MACOPT_H

// ISH_MAC_OPT: the optimizations made for running ish on a Mac (see
// benchmark/macjit) -- the shadow window, precise TLB invalidation, the
// code region flush, the leaner dispatch, the path component cache and
// the rest. Everything they change is under #if ISH_MAC_OPT, so an iOS
// build compiles exactly what it did before them.
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
// -DISH_MAC_OPT=0 on a Mac builds what iOS builds, abi included: Minis's
// AOJIT recorder (deps/aot/tools/record_local.sh) needs that, since jit_abi()
// hashes more fields under ISH_OPT and a Mac-abi image is rejected on iOS.
#ifndef ISH_MAC_OPT
#if defined(__APPLE__) && TARGET_OS_OSX && defined(__aarch64__)
#define ISH_MAC_OPT 1
#else
#define ISH_MAC_OPT 0
#endif
#endif
// ISH_OPT: the part of those that is no Darwin's -- precise TLB invalidation,
// P_CODE pages, the code region flush, the leaner dispatch, the mm-writer
// exit, the mmap start -- on Linux arm64 hosts too. ISH_MAC_OPT keeps what
// needs Darwin or its 16KB pages: the PMU, HVF, the 16KB stack layout.
#if ISH_MAC_OPT || (defined(__linux__) && defined(__aarch64__) && defined(GUEST_ARM64))
#define ISH_OPT 1
#else
#define ISH_OPT 0
#endif
// ISH_JIT_FLUSH: the JIT code region starts over once it is full (asbestos.c
// world_enter/leave, jit_region_reset()) -- wherever ISH_OPT is, and on iOS,
// whose 120 MB region otherwise fills in a long session and leaves everything
// compiled after that to the gadgets until the app is restarted. Not in an
// AOT-only build (ISH_JIT_NO_EMIT): it has no region to fill.
// -DISH_JIT_FLUSH=0/1 overrides it, so a Mac can build what an iOS runtime-JIT
// build has (-DISH_MAC_OPT=0 -DISH_JIT_FLUSH=1) and read its abi: Minis's
// packaging check compares that with the abi its AOT images were recorded for.
#ifndef ISH_JIT_FLUSH
#if ISH_OPT || (defined(__APPLE__) && TARGET_OS_IPHONE && !defined(ISH_JIT_NO_EMIT))
#define ISH_JIT_FLUSH 1
#else
#define ISH_JIT_FLUSH 0
#endif
#endif
// the shadow window (kernel/sba.h) is for the ARM64 guest, on macOS and on
// Linux arm64 hosts
#if ISH_OPT && defined(GUEST_ARM64)
#define ISH_SBA 1
#else
#define ISH_SBA 0
#endif
// guest code run in a Hypervisor.framework VM (kernel/hvf.h), on the window
#if ISH_SBA && ISH_MAC_OPT
#define ISH_HVF 1
#else
#define ISH_HVF 0
#endif

#endif
