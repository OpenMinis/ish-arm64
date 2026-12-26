// System V shared memory: a segment shared by two mappings and across fork,
// nattch as IPC_STAT reports it, lookup by key, IPC_RMID with and without
// attachments. Prints "shm ok" and exits 0 when everything holds.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s errno=%d\n", __FILE__, __LINE__, #c, errno); return 1; } } while (0)
int main(void) {
    int id = shmget(IPC_PRIVATE, 100000, IPC_CREAT | 0600);
    CHECK(id >= 0);
    struct shmid_ds ds;
    CHECK(shmctl(id, IPC_STAT, &ds) == 0);
    CHECK(ds.shm_segsz == 100000 && ds.shm_nattch == 0 && ds.shm_cpid == getpid());
    char *p = shmat(id, NULL, 0);
    CHECK(p != (void *) -1);
    strcpy(p, "hello");
    p[99999] = 7;
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 1);
    char *q = shmat(id, NULL, SHM_RDONLY);   // a second mapping of the same pages
    CHECK(q != (void *) -1 && q != p && strcmp(q, "hello") == 0 && q[99999] == 7);
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 2);
    CHECK(shmdt(q) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        if (strcmp(p, "hello") != 0) _exit(10);
        strcpy(p, "child");
        struct shmid_ds c;
        if (shmctl(id, IPC_STAT, &c) != 0 || c.shm_nattch != 2) _exit(11 + (c.shm_nattch & 0xf));
        _exit(0);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(strcmp(p, "child") == 0);
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 1);
    // by key: create, exclusive create fails, size check
    key_t key = 0x4a5b6c7d;
    int id2 = shmget(key, 4096, IPC_CREAT | 0600);
    CHECK(id2 >= 0 && id2 != id);
    CHECK(shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600) == -1 && errno == EEXIST);
    CHECK(shmget(key, 8192, 0600) == -1 && errno == EINVAL);
    CHECK(shmget(key, 4096, 0600) == id2);
    CHECK(shmget(0x11223344, 4096, 0600) == -1 && errno == ENOENT);
    CHECK(shmctl(id2, IPC_RMID, NULL) == 0);
    CHECK(shmget(key, 4096, 0600) == -1 && errno == ENOENT);
    CHECK(shmctl(id2, IPC_STAT, &ds) == -1 && errno == EINVAL);   // freed: nothing was attached
    // RMID while attached: stays until detached (postgres' pattern)
    CHECK(shmctl(id, IPC_RMID, NULL) == 0);
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 1 && (ds.shm_perm.mode & SHM_DEST));
    CHECK(strcmp(p, "child") == 0);
    CHECK(shmdt(p) == 0);
    CHECK(shmdt(p) == -1 && errno == EINVAL);
    CHECK(shmget(IPC_PRIVATE, 0, IPC_CREAT | 0600) == -1 && errno == EINVAL);
    printf("shm ok\n");
    return 0;
}
