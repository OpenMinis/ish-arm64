// madvise(MADV_DONTNEED) of anonymous memory outside the 32GB window, then
// the kernel and the guest must see the same bytes there. Under the Mac
// hypervisor engine the discard gave the data object fresh host pages while
// the VM kept the old ones: the guest read and wrote one copy, the kernel
// the other. chromium's readdir() then got zeros from getdents64 (d_reclen
// 0) and returned the same empty entry for ever. A pass under the JIT says
// little; the test is for the ish-hvf build.
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define AT ((char *) 0x2c00000000ull)   // past the window (2^35)
#define LEN (1u << 20)

static int fails;
static void check(const char *what, int ok) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

int main(void) {
    char *m = mmap(AT, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (m == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    for (unsigned i = 0; i < LEN; i += 4096)
        m[i] = 1;   // the guest touches every page: the VM maps them
    for (int round = 0; round < 4; round++) {
        char *r = m + 64 * 1024 * (round + 1);   // 16K aligned, whole host pages
        if (madvise(r, 64 * 1024, MADV_DONTNEED) != 0) {
            perror("madvise");
            return 1;
        }
        check("zero after DONTNEED", r[0] == 0 && r[16 * 1024] == 0);
        // guest writes, the kernel reads (write() to a pipe)
        int p[2];
        pipe(p);
        memcpy(r + 100, "guest-wrote", 12);
        write(p[1], r + 100, 12);
        char back[16] = {0};
        read(p[0], back, 12);
        check("kernel reads what the guest wrote", memcmp(back, "guest-wrote", 12) == 0);
        // the kernel writes (read() from a pipe), the guest reads
        write(p[1], "kernel-wrote", 13);
        read(p[0], r + 20000, 13);
        check("guest reads what the kernel wrote", memcmp(r + 20000, "kernel-wrote", 13) == 0);
        close(p[0]);
        close(p[1]);
        // getdents64 into it, as readdir() does
        int d = open("/", O_RDONLY | O_DIRECTORY);
        long n = syscall(SYS_getdents64, d, r + 32768, 4096);
        close(d);
        unsigned short reclen;
        memcpy(&reclen, r + 32768 + 16, 2);
        check("getdents64 entries visible", n > 0 && reclen >= 20);
    }
    puts(fails ? "FAIL" : "PASS");
    return fails != 0;
}
