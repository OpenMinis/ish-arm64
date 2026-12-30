// The kernel's half of the video devices (fs/video.h): it copies what the pointers in a
// call point to, waits, and maps buffers. What is done is in fs/video-device.c.
#include <stdlib.h>
#include <string.h>
#include "fs/dev.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "fs/video-device.h"
#include "fs/video.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/memory.h"
#include "kernel/task.h"
#include "util/sync.h"

// The three calls whose structures point to others, and those that wait.
#define QUERYBUF 0xc0585609
#define QBUF 0xc058560f
#define DQBUF 0xc0585611
#define G_EXT_CTRLS 0xc0205647
#define S_EXT_CTRLS 0xc0205648
#define TRY_EXT_CTRLS 0xc0205649
#define DQEVENT 0x80885659

// struct v4l2_buffer: the kind of queue, its planes and how many; struct v4l2_ext_controls the same.
#define BUFFER_TYPE 4
#define BUFFER_PLANES 64
#define BUFFER_COUNT 72
#define PLANE_SIZE 64
#define MAX_PLANES 8
#define CONTROLS_COUNT 4
#define CONTROLS_LIST 24
#define CONTROL_SIZE 20
#define MAX_CONTROLS 64

static const struct video_codecs *codecs;

struct video {
    void *session;
    lock_t lock;
    cond_t changed;
    unsigned changes;
};

void video_set_codecs(const struct video_codecs *new_codecs) {
    __atomic_store_n(&codecs, new_codecs, __ATOMIC_RELEASE);
}
bool video_has_codecs(void) {
    return __atomic_load_n(&codecs, __ATOMIC_ACQUIRE) != NULL;
}

static void video_wake(void *context) {
    struct fd *fd = context;
    struct video *video = fd->data;
    lock(&video->lock);
    video->changes++;
    notify(&video->changed);
    unlock(&video->lock);
    poll_wakeup(fd, POLL_READ | POLL_WRITE | POLL_PRI | POLL_ERR);
}

static int video_open(int UNUSED(major), int minor, struct fd *fd) {
    const struct video_codecs *with = __atomic_load_n(&codecs, __ATOMIC_ACQUIRE);
    if (with == NULL || minor > DEV_VIDEO_ENCODER_MINOR || with->coded(minor == DEV_VIDEO_ENCODER_MINOR)[0] == 0)
        return _ENXIO;
    struct video *video = calloc(1, sizeof(*video));
    if (video == NULL)
        return _ENOMEM;
    lock_init(&video->lock);
    cond_init(&video->changed);
    fd->data = video;
    int err = _ENODEV;
    video->session = video_session_open(with, minor, video_wake, fd, &err);
    if (video->session == NULL) {
        fd->data = NULL;
        cond_destroy(&video->changed);
        free(video);
        return err;
    }
    return 0;
}

static int video_close(struct fd *fd) {
    struct video *video = fd->data;
    if (video == NULL)
        return 0;
    video_session_close(video->session);
    cond_destroy(&video->changed);
    free(video);
    fd->data = NULL;
    return 0;
}

static int video_poll(struct fd *fd) {
    struct video *video = fd->data;
    return video_session_ready(video->session);
}

// All copying is done here: Linux gives some structures back with an error, too.
static ssize_t video_ioctl_size(int cmd) { return (cmd >> 8 & 0xff) == 'V' ? 0 : -1; }

// Until there is something, for a descriptor that waits.
static int call_waiting(struct fd *fd, uint32_t cmd, void *arg) {
    struct video *video = fd->data;
    int nothing = cmd == DQBUF ? _EAGAIN : cmd == DQEVENT ? _ENOENT : 0;
    for (;;) {
        lock(&video->lock);
        unsigned seen = video->changes;
        unlock(&video->lock);
        int err = video_session_ioctl(video->session, cmd, arg);
        if (nothing == 0 || err != nothing || fd_getflags(fd) & O_NONBLOCK_)
            return err;
        lock(&video->lock);
        int stopped = 0;
        while (stopped == 0 && video->changes == seen)
            stopped = wait_for(&video->changed, &video->lock, NULL);
        unlock(&video->lock);
        if (stopped < 0)
            return stopped;
    }
}

static int video_ioctl(struct fd *fd, int command, void *address) {
    uint32_t cmd = (uint32_t) command;
    addr_t guest = (addr_t) (uintptr_t) address;
    size_t size = cmd >> 16 & 0x3fff;
    bool reads = cmd >> 30 & 1, writes = cmd >> 31 & 1;
    _Alignas(16) char arg[512];
    _Alignas(16) char inner[MAX_CONTROLS * CONTROL_SIZE];
    _Static_assert(sizeof(inner) >= MAX_PLANES * PLANE_SIZE, "room for either");
    if (size > sizeof(arg))
        return _ENOTTY;
    memset(arg, 0, sizeof(arg));
    if ((reads || cmd == G_EXT_CTRLS) && user_read(guest, arg, size))
        return _EFAULT;

    size_t at = 0, inner_size = 0;
    uint64_t inner_guest = 0;
    uint32_t count, type;
    if (cmd == QUERYBUF || cmd == QBUF || cmd == DQBUF) {
        memcpy(&type, arg + BUFFER_TYPE, sizeof(type));
        memcpy(&count, arg + BUFFER_COUNT, sizeof(count));
        // Those of the multi-planar kinds.
        if (type == 9 || type == 10) {
            at = BUFFER_PLANES;
            inner_size = (count > MAX_PLANES ? MAX_PLANES : count) * PLANE_SIZE;
        }
    } else if (cmd == G_EXT_CTRLS || cmd == S_EXT_CTRLS || cmd == TRY_EXT_CTRLS) {
        memcpy(&count, arg + CONTROLS_COUNT, sizeof(count));
        if (count > MAX_CONTROLS)
            return _EINVAL;
        at = CONTROLS_LIST;
        inner_size = count * CONTROL_SIZE;
    }
    if (at != 0) {
        memcpy(&inner_guest, arg + at, sizeof(inner_guest));
        void *list = inner_guest != 0 ? inner : NULL;
        if (list == NULL)
            inner_size = 0;
        if (inner_size != 0 && user_read((addr_t) inner_guest, inner, inner_size))
            return _EFAULT;
        memcpy(arg + at, &list, sizeof(list));
    }

    // Another thread may close it meanwhile.
    fd_retain(fd);
    int err = call_waiting(fd, cmd, arg);
    fd_close(fd);
    if (err < 0 && at != CONTROLS_LIST)
        return err;
    if (at != 0) {
        memcpy(arg + at, &inner_guest, sizeof(inner_guest));
        if (inner_size != 0 && user_write((addr_t) inner_guest, inner, inner_size))
            return _EFAULT;
    }
    if (writes && user_write(guest, arg, size))
        return _EFAULT;
    return err;
}

static int video_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    struct video *video = fd->data;
    if (!(flags & MMAP_SHARED))
        return _EINVAL;
    void *memory, *owner;
    void (*release)(void *owner);
    int err = video_session_map(video->session, offset, (uint64_t) pages << PAGE_BITS, &memory, &release, &owner);
    if (err < 0)
        return err;
    err = pt_map(mem, start, pages, memory, 0, prot);
    if (err < 0) {
        release(owner);
        return err;
    }
    struct data *data = mem_pt(mem, start)->data;
    data->release = release;
    data->owner = owner;
    return 0;
}

struct dev_ops video_dev = {
    .open = video_open,
    .fd = {
        .close = video_close,
        .poll = video_poll,
        .ioctl_size = video_ioctl_size,
        .ioctl = video_ioctl,
        .mmap = video_mmap,
    },
};
