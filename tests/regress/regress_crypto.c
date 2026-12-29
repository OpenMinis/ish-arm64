// The instructions for AES, SHA-1, SHA-2 and carry-less multiplication, over pseudo-random registers, with sums from a real
// ARM64 processor. A host may lack them: then they are done in software, which ISH_HOST_CRYPTO=0 and ISH_HOST_SHA512=0 ask
// for. "make" prints the table; only on a real processor. And /proc/cpuinfo names the features that AT_HWCAP has.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>

typedef struct { uint64_t v[2]; } reg;
static uint64_t seed = 0x9e3779b97f4a7c15u;
static uint64_t next(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }

// v0 is changed, v1 and v2 are read; then all three registers are the same one.
#define RUN(name, text, same) \
    static void name(reg *d, const reg *n, const reg *m) { \
        reg r; \
        __asm__ volatile(".arch armv8.2-a+crypto+sha3\n" \
            "ldr q0, [%1]\n ldr q1, [%2]\n ldr q2, [%3]\n" text "\n str q0, [%1]\n ldr q5, [%2]\n" same "\n str q5, [%0]" \
            : : "r"(&r), "r"(d), "r"(n), "r"(m) : "v0", "v1", "v2", "v5", "memory"); \
        d->v[0] ^= r.v[0] * 3; \
        d->v[1] ^= r.v[1] * 5; \
    }
RUN(aese, "aese v0.16b, v1.16b", "aese v5.16b, v5.16b")
RUN(aesd, "aesd v0.16b, v1.16b", "aesd v5.16b, v5.16b")
RUN(aesmc, "aesmc v0.16b, v1.16b", "aesmc v5.16b, v5.16b")
RUN(aesimc, "aesimc v0.16b, v1.16b", "aesimc v5.16b, v5.16b")
RUN(sha1c, "sha1c q0, s1, v2.4s", "sha1c q5, s5, v5.4s")
RUN(sha1p, "sha1p q0, s1, v2.4s", "sha1p q5, s5, v5.4s")
RUN(sha1m, "sha1m q0, s1, v2.4s", "sha1m q5, s5, v5.4s")
RUN(sha1h, "sha1h s0, s1", "sha1h s5, s5")
RUN(sha1su0, "sha1su0 v0.4s, v1.4s, v2.4s", "sha1su0 v5.4s, v5.4s, v5.4s")
RUN(sha1su1, "sha1su1 v0.4s, v1.4s", "sha1su1 v5.4s, v5.4s")
RUN(sha256h, "sha256h q0, q1, v2.4s", "sha256h q5, q5, v5.4s")
RUN(sha256h2, "sha256h2 q0, q1, v2.4s", "sha256h2 q5, q5, v5.4s")
RUN(sha256su0, "sha256su0 v0.4s, v1.4s", "sha256su0 v5.4s, v5.4s")
RUN(sha256su1, "sha256su1 v0.4s, v1.4s, v2.4s", "sha256su1 v5.4s, v5.4s, v5.4s")
RUN(sha512h, "sha512h q0, q1, v2.2d", "sha512h q5, q5, v5.2d")
RUN(sha512h2, "sha512h2 q0, q1, v2.2d", "sha512h2 q5, q5, v5.2d")
RUN(sha512su0, "sha512su0 v0.2d, v1.2d", "sha512su0 v5.2d, v5.2d")
RUN(sha512su1, "sha512su1 v0.2d, v1.2d, v2.2d", "sha512su1 v5.2d, v5.2d, v5.2d")
RUN(pmull, "pmull v0.1q, v1.1d, v2.1d", "pmull v5.1q, v5.1d, v5.1d")
RUN(pmull2, "pmull2 v0.1q, v1.2d, v2.2d", "pmull2 v5.1q, v5.2d, v5.2d")

static const struct { const char *name; void (*run)(reg *, const reg *, const reg *); uint64_t sum; } all[] = {
#define ONE(name, sum) {#name, name, sum}
    ONE(aese, 0x76707ee31b6e6441u),
    ONE(aesd, 0xb9ad523dce98d172u),
    ONE(aesmc, 0xda9413e9f00fe95fu),
    ONE(aesimc, 0x1e961072db784b13u),
    ONE(sha1c, 0x26f9a60069f6ad72u),
    ONE(sha1p, 0xeda4f3e0220f3026u),
    ONE(sha1m, 0x320dc7b8588d89cau),
    ONE(sha1h, 0xb99b31f66efeeeddu),
    ONE(sha1su0, 0x0cc17496ceef7fbeu),
    ONE(sha1su1, 0x91d94aa7c01817e3u),
    ONE(sha256h, 0x0ec569f56810c26du),
    ONE(sha256h2, 0xcf5f8d59df63255eu),
    ONE(sha256su0, 0xb478a0c61001d6ceu),
    ONE(sha256su1, 0x0e155702c3414d6eu),
    ONE(sha512h, 0xdbae70ecea3a8f09u),
    ONE(sha512h2, 0xb9be639a964511cbu),
    ONE(sha512su0, 0x30690c8f8c8c32fdu),
    ONE(sha512su1, 0x61eea48bc7f84f6fu),
    ONE(pmull, 0x95bcc718ace2bdbcu),
    ONE(pmull2, 0x4e43536c220b9a04u),
};

static int cpuinfo_is_as_hwcap(void) {
    static const struct { int bit; const char *name; } known[] = {{0, " fp "}, {1, " asimd "}, {3, " aes "}, {4, " pmull "}, {5, " sha1 "}, {6, " sha2 "}, {7, " crc32 "}, {8, " atomics "}, {21, " sha512 "}};
    char line[2048];
    int found = 0, same = 1;
    FILE *f = fopen("/proc/cpuinfo", "r");
    while (f && !found && fgets(line, sizeof(line), f)) found = strncmp(line, "Features", 8) == 0;
    if (f) fclose(f);
    if (!found) return 0;
    line[strcspn(line, "\n")] = ' ';
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if ((getauxval(AT_HWCAP) >> known[i].bit & 1) != (strstr(line, known[i].name) != NULL)) printf("FAIL cpuinfo:%s\n", known[i].name), same = 0;
    return same;
}

int main(int argc, char **argv) {
    int make = argc > 1 && strcmp(argv[1], "make") == 0, passed = 0, failed = 0;
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        uint64_t sum = 14695981039346656037u;
        for (int k = 0; k < 500; k++) {
            reg r[3];
            for (int j = 0; j < 3; j++)
                r[j].v[0] = next(), r[j].v[1] = next();
            all[i].run(&r[0], &r[1], &r[2]);
            sum = (sum ^ r[0].v[0]) * 1099511628211u;
            sum = (sum ^ r[0].v[1]) * 1099511628211u;
        }
        if (make)
            printf("    ONE(%s, 0x%016llxu),\n", all[i].name, (unsigned long long) sum);
        else if (sum == all[i].sum)
            passed++;
        else
            printf("FAIL %s\n", all[i].name), failed++;
    }
    if (!make) {
        if (cpuinfo_is_as_hwcap()) passed++;
        else printf("FAIL /proc/cpuinfo\n"), failed++;
        printf("%d passed, %d failed\n", passed, failed);
    }
    return failed != 0;
}
