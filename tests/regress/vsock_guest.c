// The guest's half of run_vsock.sh.
//   echo PORT      says "ready", takes connections, and gives back what comes
//   apart PORT     the same in a network namespace of its own; says its number, too
//   to PORT        connects to the host's port, sends "from the guest", prints what comes
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

struct vm { uint16_t family, reserved; uint32_t port, cid; uint8_t flags, zero[3]; };

int main(int argc, char **argv) {
    if (argc != 3)
        return 2;
    static char buf[65536];
    int s = -1, n;
    unsigned cid = 0;
    struct vm at = {.family = 40, .cid = 0xffffffffu, .port = atoi(argv[2])}, peer;
    socklen_t len = sizeof(peer);
    if (strcmp(argv[1], "apart") == 0 && unshare(CLONE_NEWNET) != 0)
        return perror("unshare"), 1;
    s = socket(40, SOCK_STREAM, 0);
    if (strcmp(argv[1], "to") == 0) {
        at.cid = 2;
        if (connect(s, (void *) &at, sizeof(at)) != 0)
            return printf("connect: %s\n", strerror(errno)), 1;
        write(s, "from the guest", 14);
        shutdown(s, SHUT_WR);
        while ((n = read(s, buf, sizeof(buf))) > 0)
            fwrite(buf, 1, n, stdout);
        puts("");
        return 0;
    }
    if (bind(s, (void *) &at, sizeof(at)) != 0 || listen(s, 20) != 0)
        return perror("listen"), 1;
    ioctl(open("/dev/vsock", O_RDONLY), 0x7b9, &cid);
    printf("ready %u\n", cid);
    fflush(stdout);
    signal(SIGCHLD, SIG_IGN);
    for (;;) {
        int c = accept(s, (void *) &peer, &len);
        if (c < 0)
            return perror("accept"), 1;
        if (fork() == 0) {
            if (peer.cid != 2)
                _exit(1);
            while ((n = read(c, buf, sizeof(buf))) > 0)
                for (int done = 0, w; done < n; done += w)
                    if ((w = write(c, buf + done, n - done)) <= 0)
                        _exit(1);
            _exit(0);
        }
        close(c);
    }
}
