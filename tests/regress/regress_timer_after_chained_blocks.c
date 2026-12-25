// Regression: a thread running chained blocks still reaches the timer and
// lets go of its address space's lock.
//
// The run loop raised its timer when its own count of blocks hit a multiple
// of 1024, but chained code counts the blocks it runs in the same counter
// and comes back exactly at a multiple of 1024, so the run loop's count was
// always one past it. A thread looping without system calls then never left
// guest code and kept the address space's lock read-held: another thread's
// mprotect waited until the loop ended. The Dart VM's background compiler
// mprotects the code it installs, so optimized code came late or never.
//
// Usage: regress_timer_after_chained_blocks
// Prints "PASS" or "FAIL ...". Exit status 0 on pass.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static atomic_int spinning;
static atomic_int stop;

static long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// No system calls at all, not even to read a clock: on leaving guest code for
// one, the thread lets a waiting writer have the lock, which hides the bug.
// The count ends the loop after several seconds when nothing stops it.
static void *spin(void *unused) {
    (void) unused;
    const unsigned long limit = 400000000;
    atomic_store(&spinning, 1);
    unsigned long count = 0;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        if (++count == limit)
            break;
    }
    return (void *) count;
}

int main(void) {
    long page = sysconf(_SC_PAGESIZE);
    char *code = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t spinner;
    pthread_create(&spinner, NULL, spin, NULL);
    while (!atomic_load(&spinning))
        usleep(1000);
    usleep(100 * 1000);

    long start = now_ms();
    for (int i = 0; i < 3; i++)
        mprotect(code, page, (i & 1) ? PROT_READ | PROT_WRITE : PROT_READ);
    long took = now_ms() - start;
    atomic_store(&stop, 1);
    pthread_join(spinner, NULL);

    if (took > 3000) {
        printf("FAIL 3 mprotects took %ld ms while another thread looped\n", took);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
