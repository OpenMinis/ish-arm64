// lock-prefixed read-modify-write on memory: the value left in memory and
// the flags, at every operand size, then a threaded check that each one is
// atomic. Pure user-mode code: the same program built natively is the
// reference, on real hardware: Rosetta gets AF wrong.
//   gcc -O1 -static -no-pie -pthread atomic.c   (also -m32, for an i386 guest)
//
// Found on codex (tokio): `lock not qword [rax]` was an illegal instruction,
// and the x86_64 host's atomic gadgets took CF/OF from their own
// lock cmpxchg (always clear) and lost the carry that adc/sbb read.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __x86_64__
typedef uint64_t word;
#define AX "%rax"
#define CX "%rcx"
#define DX "%rdx"
#define SI "%rsi"
#define PUSHF "pushfq"
#define POPF "popfq"
#define LEA "lea mem(%rip), %rdx"
#define MOV "mov"
#define SFX "q"
#else
typedef uint32_t word;
#define AX "%eax"
#define CX "%ecx"
#define DX "%edx"
#define SI "%esi"
#define PUSHF "pushfl"
#define POPF "popfl"
#define LEA "lea mem, %edx"
#define MOV "mov"
#define SFX "l"
#endif
word mem;
word in_a, in_b;

// One test: mem = in_a, ax = in_b, every flag set but CF, which is in_b's
// low bit (so what an instruction leaves alone shows), run the instruction,
// return the flags (CF PF AF ZF SF OF) and leave mem.
#define FN(n, insn) \
    word n(void); \
    __asm__(".text\n.globl " #n "\n" #n ":\n push " SI "\n " MOV " in_a, " CX "\n " MOV " " CX ", mem\n " MOV " in_b, " AX "\n" \
            " mov %eax, %esi\n and $1, %esi\n or $0x8d4, %esi\n push " SI "\n " POPF "\n " LEA "\n " insn "\n " PUSHF "\n pop " AX "\n" \
            " and $0x8d5, %eax\n pop " SI "\n ret\n");

#ifdef __x86_64__
#define Q(x) x
#else
#define Q(x)
#endif
#define SIZES(X, op, s8, s16, s32, s64) \
    X(op##8, s8) X(op##16, s16) X(op##32, s32) Q(X(op##64, s64))
#define BIN(X, op) SIZES(X, op, "lock " #op "b %al, (" DX ")", "lock " #op "w %ax, (" DX ")", \
                         "lock " #op "l %eax, (" DX ")", "lock " #op "q %rax, (%rdx)")
#define IMM(X, op) SIZES(X, op##_imm, "lock " #op "b $0x81, (" DX ")", "lock " #op "w $0x7f, (" DX ")", \
                         "lock " #op "l $-1, (" DX ")", "lock " #op "q $1, (%rdx)")
#define UN(X, op) SIZES(X, op, "lock " #op "b (" DX ")", "lock " #op "w (" DX ")", \
                        "lock " #op "l (" DX ")", "lock " #op "q (%rdx)")
#define OPS(X) \
    BIN(X, add) BIN(X, sub) BIN(X, adc) BIN(X, sbb) BIN(X, and) BIN(X, or) BIN(X, xor) BIN(X, xadd) \
    IMM(X, add) IMM(X, sub) IMM(X, adc) IMM(X, sbb) \
    UN(X, inc) UN(X, dec) UN(X, not) UN(X, neg) \
    X(xchg32, "lock xchgl %eax, (" DX ")") X(xchg8, "lock xchgb %al, (" DX ")") \
    X(cmpxchg32, "mov %ecx, %eax\n mov $5, %esi\n lock cmpxchgl %esi, (" DX ")") \
    X(bts32, "lock btsl $3, (" DX ")") X(btr32, "lock btrl $0, (" DX ")") \
    Q(X(xchg64, "lock xchgq %rax, (%rdx)") X(bts64, "lock btsq $3, (%rdx)") \
      X(cmpxchg64, "mov %rcx, %rax\n mov $5, %rsi\n lock cmpxchgq %rsi, (%rdx)"))

#define DEF(n, insn) FN(t_##n, insn)
OPS(DEF)

struct t { const char *name; word (*fn)(void); };
#define ENT(n, insn) {#n, t_##n},
static const struct t tests[] = { OPS(ENT) };

// Atomicity: every thread applies the operation to one shared word; with an
// even count per thread the word ends where an atomic version leaves it.
#define THREADS 4
#define ROUNDS 20000
static word shared;
static void *spin_not(void *arg) {
    (void) arg;
    for (int i = 0; i < ROUNDS; i++)
        __asm__ volatile("lock not" SFX " %0" : "+m"(shared));
    return NULL;
}
static void *spin_neg(void *arg) {
    (void) arg;
    for (int i = 0; i < ROUNDS; i++)
        __asm__ volatile("lock neg" SFX " %0" : "+m"(shared) :: "cc");
    return NULL;
}
static void *spin_add(void *arg) {
    (void) arg;
    for (int i = 0; i < ROUNDS; i++)
        __asm__ volatile("lock add" SFX " $3, %0" : "+m"(shared) :: "cc");
    return NULL;
}
static word race(void *(*fn)(void *), word start) {
    pthread_t th[THREADS];
    shared = start;
    for (int i = 0; i < THREADS; i++)
        pthread_create(&th[i], NULL, fn, NULL);
    for (int i = 0; i < THREADS; i++)
        pthread_join(th[i], NULL);
    return shared;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    static const uint64_t vals[][2] = {
        {0, 0}, {0, 1}, {1, 0xffffffffffffffffull}, {0x7f, 1}, {0x80, 0x80}, {0xff, 1},
        {0x7fff, 1}, {0x8000, 0xffff}, {0x7fffffff, 1}, {0x80000000, 0x80000000},
        {0x7fffffffffffffffull, 1}, {0x8000000000000000ull, 0x8000000000000001ull},
        {0x1234567890abcdefull, 0xfedcba0987654321ull},
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        for (unsigned v = 0; v < sizeof(vals) / sizeof(vals[0]); v++) {
            in_a = (word) vals[v][0];
            in_b = (word) vals[v][1];
            uint64_t fl = tests[i].fn();
            // what the manual leaves undefined: AF after a logic operation,
            // all but CF (and ZF, kept) after a bit test
            if (strncmp(tests[i].name, "and", 3) == 0 || strncmp(tests[i].name, "or", 2) == 0 ||
                    strncmp(tests[i].name, "xor", 3) == 0)
                fl &= ~0x10ull;
            if (strncmp(tests[i].name, "bt", 2) == 0)
                fl &= 0x41;
            printf("%-12s %016llx %016llx -> %016llx fl=%03llx\n", tests[i].name,
                   (unsigned long long) in_a, (unsigned long long) in_b,
                   (unsigned long long) mem, (unsigned long long) fl);
        }
    }
    printf("race not %016llx\n", (unsigned long long) race(spin_not, (word) 0x0123456789abcdefull));
    printf("race neg %016llx\n", (unsigned long long) race(spin_neg, (word) 0x0123456789abcdefull));
    printf("race add %016llx\n", (unsigned long long) race(spin_add, 0));
    return 0;
}
