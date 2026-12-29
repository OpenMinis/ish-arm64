// Register access in an aarch64 host signal context: Darwin's mcontext is a
// pointer with __ss/__es, Linux's is inline with the ESR in a __reserved record.
// Taken from rcarmo/ios-linuxkit (platform/host_context_aarch64.h), which is
// licensed like iSH (GPLv3, see LICENSE.md and LICENSE.IOS).
#ifndef HOST_CONTEXT_AARCH64_H
#define HOST_CONTEXT_AARCH64_H

#include <signal.h>   // ucontext_t on Darwin (its <ucontext.h> wants _XOPEN_SOURCE)
#include <stdbool.h>
#include <stdint.h>

// On Windows it is platform/nt's own, filled from the exception (platform/nt/memory.c).
#if defined(__linux__) && defined(__aarch64__) && !defined(PLATFORM_NT)
#include <ucontext.h>
#include <asm/sigcontext.h>
#endif

#if defined(__aarch64__)

static inline uint64_t host_ctx_aarch64_reg(const ucontext_t *uc, unsigned reg) {
#if defined(__APPLE__)
    return uc->uc_mcontext->__ss.__x[reg];
#else
    return uc->uc_mcontext.regs[reg];
#endif
}

static inline void host_ctx_aarch64_set_reg(ucontext_t *uc, unsigned reg, uint64_t value) {
#if defined(__APPLE__)
    uc->uc_mcontext->__ss.__x[reg] = value;
#else
    uc->uc_mcontext.regs[reg] = value;
#endif
}

static inline uint64_t host_ctx_aarch64_pc(const ucontext_t *uc) {
#if defined(__APPLE__)
    return uc->uc_mcontext->__ss.__pc;
#else
    return uc->uc_mcontext.pc;
#endif
}

static inline uint64_t host_ctx_aarch64_sp(const ucontext_t *uc) {
#if defined(__APPLE__)
    return uc->uc_mcontext->__ss.__sp;
#else
    return uc->uc_mcontext.sp;
#endif
}

static inline uint64_t host_ctx_aarch64_lr(const ucontext_t *uc) {
#if defined(__APPLE__)
    return uc->uc_mcontext->__ss.__lr;
#else
    return uc->uc_mcontext.regs[30];
#endif
}

static inline void host_ctx_aarch64_set_pc(ucontext_t *uc, uint64_t pc) {
#if defined(__APPLE__)
    uc->uc_mcontext->__ss.__pc = pc;
#else
    uc->uc_mcontext.pc = pc;
#endif
}

static inline void host_ctx_aarch64_set_sp(ucontext_t *uc, uint64_t sp) {
#if defined(__APPLE__)
    uc->uc_mcontext->__ss.__sp = sp;
#else
    uc->uc_mcontext.sp = sp;
#endif
}

// The fault's ESR (bit 6, WnR, is set for a write); 0 when Linux gave none.
static inline uint64_t host_ctx_aarch64_esr(const ucontext_t *uc) {
#if defined(__APPLE__)
    return uc->uc_mcontext->__es.__esr;
#elif defined(PLATFORM_NT)
    return uc->uc_mcontext.esr;
#else
    const char *ptr = (const char *) uc->uc_mcontext.__reserved;
    size_t remaining = sizeof(uc->uc_mcontext.__reserved);
    while (remaining >= sizeof(struct _aarch64_ctx)) {
        const struct _aarch64_ctx *head = (const struct _aarch64_ctx *) ptr;
        if (head->magic == 0 || head->size == 0)
            break;
        if (head->size < sizeof(struct _aarch64_ctx) || head->size > remaining)
            break;
        if (head->magic == ESR_MAGIC && head->size >= sizeof(struct esr_context))
            return ((const struct esr_context *) head)->esr;
        ptr += head->size;
        remaining -= head->size;
    }
    return 0;
#endif
}

// Whether a data abort is an access that was not aligned, not one to a page that is not there. On Darwin si_code does not say.
static inline bool host_ctx_aarch64_is_alignment(const ucontext_t *uc) { return (host_ctx_aarch64_esr(uc) & 0x3f) == 0x21; }

#endif // __aarch64__

#endif
