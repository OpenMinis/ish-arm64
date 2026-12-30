// Threads that read and write memory while another one forks: each fork makes the pages shared, and the next write to one gets
// a copy in its place. A thread that was just using the old page must not notice (nor the host: it is freed with the child).
// Passes on hardware; prints "N passed, M failed".
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGES 64
#define THREADS 4
static volatile int stop;
static uint64_t *area;
static uint64_t counts[THREADS], wrong[THREADS];

static void *work(void *arg) {
    int me = (int) (intptr_t) arg;
    uint64_t n = 0;
    while (!stop) {
        for (int p = 0; p < PAGES; p++) {
            uint64_t *mine = area + p * 512 + me * 8, was = *mine;
            for (int i = 1; i <= 50; i++) *(volatile uint64_t *) mine = was + i;
            if (*(volatile uint64_t *) mine != was + 50) wrong[me]++;
            n++;
        }
    }
    counts[me] = n;
    return NULL;
}
static void *maps(void *arg) {
    (void) arg;
    while (!stop) {
        char *m = mmap(NULL, 1 << 18, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (int i = 0; i < 1 << 18; i += 4096) m[i] = 1;
        munmap(m, 1 << 18);
    }
    return NULL;
}
int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 5, forks = 0, bad = 0;
    area = mmap(NULL, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t t[THREADS + 1];
    for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, work, (void *) (intptr_t) i);
    pthread_create(&t[THREADS], NULL, maps, NULL);
    for (time_t end = time(NULL) + seconds; time(NULL) < end; forks++) {
        pid_t pid = fork();
        if (pid == 0) { for (int p = 0; p < PAGES; p += 7) area[p * 512 + 500] = 1; _exit(area[500] == 1 ? 0 : 1); }
        int st; waitpid(pid, &st, 0); bad += st != 0;
    }
    stop = 1;
    uint64_t total = 0, lost = 0, sum = 0, want = 0;
    for (int i = 0; i <= THREADS; i++) pthread_join(t[i], NULL);
    for (int i = 0; i < THREADS; i++) { total += counts[i]; lost += wrong[i]; want += counts[i] * 50; for (int p = 0; p < PAGES; p++) sum += area[p * 512 + i * 8]; }
    printf("%d forks, %lu rounds, %lu wrong at once, %s in the end, %d children wrong\n", forks, total, lost, sum == want ? "all there" : "WRITES LOST", bad);
    int ok = lost == 0 && sum == want && bad == 0 && forks > 0;
    printf("%d passed, %d failed\n", ok, !ok);
    return !ok;
}
