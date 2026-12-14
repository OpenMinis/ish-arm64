// Flags that live across a return: a block ends in a jump to a ret, and the
// bytes after that ret write every flag. xlat's look at what the jump's
// target reads (succ_live) read on past the ret, took those writes for this
// path's, and the jump dropped the flags the caller then tested: claude's
// JIT code went wrong on an x86_64 guest. The same through a call and an
// indirect jump. Pure user-mode code: the same program built natively is
// the reference.  gcc -O1 -static -no-pie succ.c
#include <stdint.h>
#include <stdio.h>

uint64_t s_a, s_b;

// cmp a, b; jmp to a ret that a flag-writing xor follows; the caller reads CF and ZF
uint64_t via_ret(void);
__asm__(".text\n.globl via_ret\nvia_ret:\n"
        " call 1f\n"
        " setc %al\n setz %ah\n movzwl %ax, %eax\n ret\n"
        "1: mov s_a(%rip), %rcx\n cmp s_b(%rip), %rcx\n jmp 2f\n"
        "2: ret\n xor %ecx, %ecx\n ret\n");

// the flags reach a callee that reads them before writing any
uint64_t via_call(void);
__asm__(".text\n.globl via_call\nvia_call:\n"
        " mov s_a(%rip), %rcx\n cmp s_b(%rip), %rcx\n jmp 3f\n"
        "3: call 4f\n xor %ecx, %ecx\n ret\n"
        "4: setb %al\n sete %ah\n movzwl %ax, %eax\n ret\n");

// through an indirect jump to code that reads them
uint64_t via_jmpi(void);
__asm__(".text\n.globl via_jmpi\nvia_jmpi:\n"
        " lea 6f(%rip), %rdx\n mov s_a(%rip), %rcx\n cmp s_b(%rip), %rcx\n jmp 5f\n"
        "5: jmp *%rdx\n xor %ecx, %ecx\n ret\n"
        "6: setb %al\n sete %ah\n movzwl %ax, %eax\n ret\n");

int main(void) {
    static const uint64_t vals[][2] = {{1, 2}, {2, 1}, {3, 3}, {0, 0xffffffffffffffffull}};
    uint64_t sum[3] = {0, 0, 0};
    // enough rounds for the blocks to get hot and be translated
    for (int round = 0; round < 200000; round++) {
        for (unsigned v = 0; v < 4; v++) {
            s_a = vals[v][0];
            s_b = vals[v][1];
            sum[0] = sum[0] * 3 + via_ret();
            sum[1] = sum[1] * 3 + via_call();
            sum[2] = sum[2] * 3 + via_jmpi();
        }
    }
    for (unsigned v = 0; v < 4; v++) {
        s_a = vals[v][0];
        s_b = vals[v][1];
        printf("%llu %llu: ret %04llx call %04llx jmpi %04llx\n", (unsigned long long) s_a,
               (unsigned long long) s_b, (unsigned long long) via_ret(),
               (unsigned long long) via_call(), (unsigned long long) via_jmpi());
    }
    printf("sums %016llx %016llx %016llx\n", (unsigned long long) sum[0],
           (unsigned long long) sum[1], (unsigned long long) sum[2]);
    return 0;
}
