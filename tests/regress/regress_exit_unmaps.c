// What a process had mapped is free once its parent knows that it ended: the
// file system the file is on can be unmounted right after waitpid(). The
// address space was kept until the process's threads were gone from the host,
// a moment later, and umount() said EBUSY now and then.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DIR "/tmp/regress_exit_unmaps"
#define ROUNDS 300

static void *waits(void *arg) {
    pause();
    return arg;
}

int main(void) {
    mkdir("/tmp", 0777);
    mkdir(DIR, 0700);
    int busy = 0, other = 0;
    for (int i = 0; i < ROUNDS; i++) {
        // A folder of the host's: tmpfs has no mmap.
        if (mount("/etc", DIR, "real", MS_RDONLY, NULL) < 0 || (i == 0 && access(DIR "/hosts", R_OK) < 0)) {
            printf("SKIP: no /etc/hosts of the host's (%s)\n", strerror(errno));
            return 0;
        }
        pid_t child = fork();
        if (child == 0) {
            int fd = open(DIR "/hosts", O_RDONLY);
            char *map = mmap(NULL, 4096, PROT_READ, i % 2 ? MAP_SHARED : MAP_PRIVATE, fd, 0);
            if (map == MAP_FAILED || *(volatile char *) map == 0)
                _exit(2);
            pthread_t thread;
            for (int n = 0; n < i % 4; n++)
                pthread_create(&thread, NULL, waits, NULL);
            _exit(0);
        }
        int status = -1;
        waitpid(child, &status, 0);
        if (status != 0)
            other++;
        if (umount(DIR) < 0) {
            if (errno == EBUSY)
                busy++;
            else
                other++;
            for (int n = 0; n < 200 && umount(DIR) < 0; n++)
                usleep(10000);
        }
    }
    rmdir(DIR);
    printf("%s: %d of %d busy, %d other errors\n", busy || other ? "FAIL" : "PASS", busy, ROUNDS, other);
    return busy || other;
}
