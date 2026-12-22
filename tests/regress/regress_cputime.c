// CPU time of a process: times(), getrusage(), clock_gettime() and /proc/self/stat
// count all its threads, running and gone; times() returns the time in ticks;
// struct tms and struct rusage have the guest's longs.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(cond, ...) do { if (!(cond)) { bad++; printf("FAIL %s: ", #cond); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double clk(clockid_t id) { struct timespec t; clock_gettime(id, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double tv(struct rusage *r) { return r->ru_utime.tv_sec + r->ru_stime.tv_sec + (r->ru_utime.tv_usec + r->ru_stime.tv_usec) / 1e6; }
static void burn(double s) { for (double end = clk(CLOCK_THREAD_CPUTIME_ID) + s; clk(CLOCK_THREAD_CPUTIME_ID) < end;) for (volatile int i = 0; i < 10000; i++); }
static void *burner(void *arg) { burn(.2); if (arg) sleep(2); return NULL; }

int main(void) {
    // children this process had before exec would count: measure in a new one
    pid_t test = fork();
    if (test != 0) {
        int st = 1;
        waitpid(test, &st, 0);
        return st != 0;
    }
    struct tms t0, t1;
    clock_t start = times(&t0);
    pthread_t gone, alive;
    pthread_create(&gone, NULL, burner, NULL);
    pthread_join(gone, NULL);
    pthread_create(&alive, NULL, burner, &alive);
    usleep(1000000);
    burn(.1);

    struct rusage self, thread;
    memset(&self, 0xff, sizeof(self));
    CHECK(getrusage(RUSAGE_SELF, &self) == 0, "getrusage");
    CHECK(getrusage(RUSAGE_THREAD, &thread) == 0, "getrusage(RUSAGE_THREAD)");
    double process = clk(CLOCK_PROCESS_CPUTIME_ID);
    clock_t end = times(&t1);
    CHECK(tv(&self) > .45 && tv(&self) < 5, "%f", tv(&self));
    CHECK(tv(&thread) >= .09 && tv(&thread) < tv(&self) - .3, "%f of %f", tv(&thread), tv(&self));
    CHECK(process > .45 && process < 5, "%f", process);
    CHECK(self.ru_nivcsw >= 0 && self.ru_nsignals == 0, "%ld %ld", self.ru_nivcsw, self.ru_nsignals);
    long cpu = t1.tms_utime + t1.tms_stime;
    CHECK(cpu >= 45 && cpu < 500, "%ld", cpu);
    CHECK(t1.tms_cutime == 0 && t1.tms_cstime == 0, "%ld %ld", t1.tms_cutime, t1.tms_cstime);
    CHECK(end - start >= 100 && end - start < 6000, "%ld", end - start);

    FILE *f = fopen("/proc/self/stat", "r");
    long utime = -1, stime = -1, vsize = -1, rss = -1;
    if (f != NULL && fscanf(f, "%*d (%*[^)]) %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld %*d %*d %*d %*d %*d %*d %*u %ld %ld",
                &utime, &stime, &vsize, &rss) != 4)
        CHECK(0, "/proc/self/stat");
    CHECK(utime + stime >= cpu - 2 && vsize > 0 && rss >= 0, "%ld %ld %ld %ld", utime, stime, vsize, rss);

    double last = 0;
    for (int i = 0; i < 200; i++) {
        // never backwards, whatever threads come and go
        pthread_t t[2];
        for (int k = 0; k < 2; k++) pthread_create(&t[k], NULL, (void *(*)(void *)) getpid, NULL);
        for (int k = 0; k < 20; k++) {
            double now = clk(CLOCK_PROCESS_CPUTIME_ID);
            CHECK(now >= last - .00005, "%f after %f", now, last);
            last = now;
        }
        for (int k = 0; k < 2; k++) pthread_join(t[k], NULL);
    }

    if (fork() == 0) { burn(.2); _exit(0); }
    wait(NULL);
    times(&t1);
    CHECK(t1.tms_cutime + t1.tms_cstime >= 18 && t1.tms_cutime + t1.tms_cstime < 200, "%ld %ld", t1.tms_cutime, t1.tms_cstime);

    // a child's own reaped children count too
    long before = t1.tms_cutime + t1.tms_cstime;
    if (fork() == 0) {
        if (fork() == 0) { burn(.2); _exit(0); }
        wait(NULL);
        _exit(0);
    }
    wait(NULL);
    times(&t1);
    CHECK(t1.tms_cutime + t1.tms_cstime - before >= 18, "%ld after %ld", t1.tms_cutime + t1.tms_cstime, before);
    printf("%s CPU time accounting\n", bad ? "FAIL" : "PASS");
    return bad != 0;
}
