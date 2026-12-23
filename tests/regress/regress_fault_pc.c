// A load or store that faults in the middle of a block reports its own pc and the
// registers as of it, also when the block went on past branches before it (JIT).
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <setjmp.h>
#include <ucontext.h>
#include <stdint.h>
static sigjmp_buf jb; static volatile uint64_t gpc, gsp, gx9, gx10, gaddr;
static void h(int s, siginfo_t *si, void *u) { ucontext_t *c = u; gpc = c->uc_mcontext.pc; gsp = c->uc_mcontext.sp; gx9 = c->uc_mcontext.regs[9]; gx10 = c->uc_mcontext.regs[10]; gaddr = (uint64_t) si->si_addr; siglongjmp(jb, 1); }
#define T(name, insn) extern char name##_at[]; void name(uint64_t); __asm__(".text\n.p2align 4\n.global " #name "\n" #name ":\n" \
  "mov x9, #1\n sub sp, sp, #64\n str x30, [sp]\n mov x9, #2\n mov x10, #7\n" #name "_at:\n" insn "\n mov x9, #3\n ldr x30, [sp]\n add sp, sp, #64\n ret\n");
T(f_ldr, "ldr x1, [x0]") T(f_ldr_off, "ldr x1, [x0, #56]") T(f_ldrb, "ldrb w1, [x0]") T(f_ldp, "ldp x1, x2, [x0, #16]")
T(f_str, "str x10, [x0]") T(f_stp, "stp x9, x10, [x0]") T(f_ldrq, "ldr q1, [x0]") T(f_ldpq, "ldp q1, q2, [x0]") T(f_post, "ldr x1, [x0], #8")
T(f_ldar, "ldar x1, [x0]") T(f_ldxr, "ldxr x1, [x0]") T(f_ldadd, "add x3, x0, #8\n .arch armv8.1-a\n") T(f_ldr2, "ldr x1, [x0, x10]") T(f_ldrsw, "ldrsw x1, [x0]") T(f_ld1, "ld1 {v0.16b}, [x0]") T(f_stlr, "stlr x10, [x0]") T(f_strb, "strb w10, [x0]")
// the access is in the second block: after a branch not taken, one taken, a loop, a call
#define P(name, before) extern char name##_at[]; void name(uint64_t); __asm__(".text\n.p2align 4\n.global " #name "\n" #name ":\n" \
  "mov x9, #1\n" before " str x30, [sp, #-64]!\n mov x9, #2\n mov x10, #7\n" #name "_at:\n ldr x1, [x0, #8]\n mov x9, #3\n ldr x30, [sp], #64\n ret\n1: ret\n9: ret\n");
P(f_nottaken, "cmp x9, #5\n b.eq 1f\n") P(f_cbz, "cbz x9, 1f\n") P(f_taken, "cbnz x9, 2f\n nop\n nop\n2:\n") P(f_jump, "b 2f\n nop\n2:\n")
P(f_loop, "mov x11, #40\n3: subs x11, x11, #1\n b.ne 3b\n") P(f_call, "mov x12, x30\n bl 9f\n mov x30, x12\n") P(f_two, "cbz x9, 1f\n tbnz x9, #5, 1f\n")
P(f_many, "cbz x9, 1f\n tbnz x9, #5, 1f\n cbz x9, 1f\n tbnz x9, #6, 1f\n cbz x9, 1f\n") P(f_far, "b 7f\n.rept 1500\n nop\n.endr\n7: cbz x9, 1f\n cbz x9, 1f\n cbz x9, 1f\n")
P(f_taken3, "cbnz x9, 2f\n nop\n2: cbnz x9, 3f\n nop\n3: cbnz x9, 4f\n nop\n4:\n") P(f_loop2, "mov x11, #40\n3: subs x11, x11, #1\n b.ne 3b\n mov x11, #40\n4: subs x11, x11, #1\n b.ne 4b\n")
#define R(n) { #n, n, n##_at }
static struct { const char *n; void (*f)(uint64_t); char *at; } t[] = { R(f_ldr), R(f_ldr_off), R(f_ldrb), R(f_ldp), R(f_str), R(f_stp), R(f_ldrq), R(f_ldpq), R(f_post), R(f_ldar), R(f_ldxr), R(f_ldr2), R(f_ldrsw), R(f_ld1), R(f_stlr), R(f_strb), R(f_nottaken), R(f_cbz), R(f_taken), R(f_jump), R(f_loop), R(f_call), R(f_two), R(f_many), R(f_far), R(f_taken3), R(f_loop2) };
int main(void) {
    struct sigaction sa = { .sa_sigaction = h, .sa_flags = SA_SIGINFO }; sigaction(SIGSEGV, &sa, 0); int bad = 0;
    static uint64_t ok[64] __attribute__((aligned(64)));
    for (int warm = 0; warm < 2; warm++) for (unsigned i = 0; i < sizeof(t)/sizeof(*t); i++) {
        if (warm) for (int k = 0; k < 20000; k++) t[i].f((uint64_t) ok);
        uint64_t sp; __asm__("mov %0, sp" : "=r"(sp)); gpc = 0;
        if (!sigsetjmp(jb, 1)) t[i].f(0);
        if (gpc != (uint64_t) t[i].at || gx9 != 2 || gx10 != 7 || gsp != sp - 64) { bad++; printf("  %s %-10s pc off %ld x9=%ld x10=%ld sp off %ld\n", warm ? "warm" : "cold", t[i].n, (long)(gpc - (uint64_t) t[i].at), (long) gx9, (long) gx10, (long)(gsp - sp)); }
    }
    printf("%s: %d bad\n", bad ? "FAIL" : "PASS", bad); return bad != 0;
}
