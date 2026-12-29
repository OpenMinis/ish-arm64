// Opens one of everything that takes a descriptor of the host's, says "open",
// and waits. host_open_fds.c looks at the emulator from outside meanwhile: none
// of them is for the programs that an embedding app starts.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t held = PTHREAD_MUTEX_INITIALIZER;
static void *waits(void *unused) { pthread_mutex_lock(&held); return NULL; }
static void *polls(void *fd) { struct pollfd p = {.fd = *(int *) fd, .events = POLLIN}; poll(&p, 1, -1); return NULL; }

int main(int argc, char **argv) {
    char dir[] = "/tmp/host_cloexec_XXXXXX", name[100];
    mkdir("/tmp", 0777);
    if (mkdtemp(dir) == NULL) return perror("mkdtemp"), 1;
    int p[2], pair[2];
    pipe(p);
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);

    struct sockaddr_in in = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(in);
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    bind(listener, (void *) &in, sizeof(in));
    listen(listener, 1);
    getsockname(listener, (void *) &in, &len);
    connect(client, (void *) &in, sizeof(in));
    int accepted = accept(listener, NULL, NULL);
    socket(AF_INET, SOCK_DGRAM, 0);
    socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_un un = {.sun_family = AF_UNIX};
    snprintf(un.sun_path, sizeof(un.sun_path), "%s/socket", dir);
    int named = socket(AF_UNIX, SOCK_STREAM, 0), other = socket(AF_UNIX, SOCK_STREAM, 0);
    bind(named, (void *) &un, sizeof(un));
    listen(named, 1);
    connect(other, (void *) &un, sizeof(un));
    int named_client = accept4(named, NULL, NULL, 0);

    snprintf(name, sizeof(name), "%s/file", dir);
    int file = open(name, O_CREAT | O_RDWR, 0600);
    write(file, "x", 1);
    mmap(NULL, 4096, PROT_READ, MAP_SHARED, file, 0);
    dup(file);
    fcntl(file, F_DUPFD, 40);
    flock(file, 2);
    DIR *listing = opendir(dir);
    readdir(listing);
    snprintf(name, sizeof(name), "%s/fifo", dir);
    mkfifo(name, 0600);
    int fifo = open(name, O_RDWR);
    // One is sent, so the kernel has its placeholder for passed files.
    char byte = 'x', room[CMSG_SPACE(sizeof(int))] __attribute__((aligned(8))) = {0};
    struct iovec iov = {&byte, 1};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof(room)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &file, sizeof(int));
    sendmsg(pair[0], &m, 0);
    recvmsg(pair[1], &m, 0);

    int set = epoll_create1(0), event = eventfd(0, 0), timer = timerfd_create(CLOCK_MONOTONIC, 0);
    struct epoll_event e = {.events = EPOLLIN};
    epoll_ctl(set, EPOLL_CTL_ADD, p[0], &e);
    epoll_ctl(set, EPOLL_CTL_ADD, event, &e);
    epoll_wait(set, &e, 1, 1);
    inotify_init1(0);
    pthread_mutex_lock(&held);
    pthread_t threads[3];
    pthread_create(&threads[0], NULL, waits, NULL);
    pthread_create(&threads[1], NULL, polls, &p[0]);
    pthread_create(&threads[2], NULL, polls, &listener);
    usleep(200000);
    printf("open\n");
    fflush(stdout);
    int seconds = argc > 1 ? atoi(argv[1]) : 3;
    (void) accepted, (void) named_client, (void) fifo, (void) timer;
    sleep(seconds);
    snprintf(name, sizeof(name), "rm -rf %s", dir);
    system(name);
    return 0;
}
