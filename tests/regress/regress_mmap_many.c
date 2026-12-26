// Thousands of small anonymous mappings once the low 4GB are used up.
//
// A process whose heap outgrows the low region (cc1 -O3 -g on a 3MB parser.c
// makes a 4GB heap in 1MB mallocs) gets its mappings from above 4GB. The
// high scanner used to skip every 512GB subtree that held a page table, so
// each such mapping took a fresh subtree and the 513th got ENOMEM with the
// address space all but empty. Nothing here is touched: it is the address
// space that is tested, not the memory.
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

#define MB (1024 * 1024)
#define COUNT 6000   // 6GB of VA: cannot fit below 4GB

int main(void) {
    int pass = 0, fail = 0;
    void **p = calloc(COUNT, sizeof *p);
    int got = 0;
    for (int i = 0; i < COUNT; i++) {
        p[i] = mmap(NULL, MB, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p[i] == MAP_FAILED)
            break;
        got++;
    }
    if (got == COUNT) pass++; else { fail++; printf("FAIL only %d of %d 1MB mappings\n", got, COUNT); }

    // they are distinct and none overlaps another
    int overlap = 0;
    for (int i = 0; i < got && !overlap; i++)
        for (int j = i + 1; j < got; j++)
            if ((char *) p[j] < (char *) p[i] + MB && (char *) p[i] < (char *) p[j] + MB) { overlap = 1; break; }
    if (!overlap) pass++; else { fail++; printf("FAIL overlapping mappings\n"); }

    // unmapping every other one and mapping again reuses the holes: the
    // address space does not keep growing
    char *top = 0;
    for (int i = 0; i < got; i++)
        if ((char *) p[i] + MB > top) top = (char *) p[i] + MB;
    for (int i = 0; i < got; i += 2) { munmap(p[i], MB); p[i] = NULL; }
    int reused = 1;
    for (int i = 0; i < got; i += 2) {
        p[i] = mmap(NULL, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p[i] == MAP_FAILED || (char *) p[i] + MB > top) { reused = 0; break; }
    }
    if (reused) pass++; else { fail++; printf("FAIL remapping after munmap did not reuse the holes\n"); }

    for (int i = 0; i < got; i++)
        if (p[i]) munmap(p[i], MB);
    printf("%d passed, %d failed\n", pass, fail);
    return fail != 0;
}
