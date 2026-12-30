// /dev/video0 and /dev/video1 by V4L2's interface for codecs (stateful, multi-planar),
// with the codec of video_host.c (ISH_TEST_VIDEO=1): pictures go through the encoder
// and the decoder and come back as they were. Has to be root (mknod).
//
// Build: aarch64-linux-gnu-gcc -static -O1
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int (*test)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        alarm(20);
        _exit(test());
    }
    int st = 0;
    waitpid(child, &st, 0);
    printf("%-60s %s\n", what, st == 1 << 8 ? "ok" : "FAIL");
    if (st == 1 << 8) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { errno = 0; if (!(what)) { int e_ = errno; printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(e_)); fflush(stdout); return 0; } } while (0)

enum { OUT = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, CAP = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
struct queue { int type, count, size; unsigned char *memory[32]; };
static int device(int encoder, int flags) { return open(encoder ? "/dev/video1" : "/dev/video0", O_RDWR | flags); }

static int buffers(int fd, struct queue *q, int type, int count) {
    struct v4l2_requestbuffers r = {.type = type, .count = count, .memory = V4L2_MEMORY_MMAP};
    if (ioctl(fd, VIDIOC_REQBUFS, &r) != 0)
        return 0;
    q->type = type, q->count = r.count;
    for (int i = 0; i < q->count; i++) {
        struct v4l2_plane plane = {0};
        struct v4l2_buffer b = {.type = type, .index = i, .memory = V4L2_MEMORY_MMAP, .m.planes = &plane, .length = 1};
        if (ioctl(fd, VIDIOC_QUERYBUF, &b) != 0)
            return 0;
        q->size = plane.length;
        q->memory[i] = mmap(NULL, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, plane.m.mem_offset);
        if (q->memory[i] == MAP_FAILED)
            return 0;
    }
    return 1;
}
static int queue(int fd, struct queue *q, int i, int used, long time) {
    struct v4l2_plane plane = {.bytesused = used};
    struct v4l2_buffer b = {.type = q->type, .index = i, .memory = V4L2_MEMORY_MMAP, .m.planes = &plane, .length = 1, .timestamp = {time, time * 10}};
    return ioctl(fd, VIDIOC_QBUF, &b) == 0;
}
static int dequeue(int fd, struct queue *q, struct v4l2_buffer *b, struct v4l2_plane *plane) {
    *plane = (struct v4l2_plane) {0};
    *b = (struct v4l2_buffer) {.type = q->type, .memory = V4L2_MEMORY_MMAP, .m.planes = plane, .length = 1};
    return ioctl(fd, VIDIOC_DQBUF, b) == 0 ? (int) b->index : -1;
}
// A mapping has the device open, too: away with them first.
static void done(int fd, struct queue *from, struct queue *to) {
    for (int i = 0; i < from->count; i++)
        munmap(from->memory[i], from->size);
    for (int i = 0; i < to->count; i++)
        munmap(to->memory[i], to->size);
    close(fd);
}
static int on(int fd, int type) { return ioctl(fd, VIDIOC_STREAMON, &type) == 0; }
static int off(int fd, int type) { return ioctl(fd, VIDIOC_STREAMOFF, &type) == 0; }

static void draw(unsigned char *to, int k, int width, int height, int stride, int lines) {
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++)
            to[y * stride + x] = x * 3 + y * 5 + k * 7;
    for (int y = 0; y < height / 2; y++)
        for (int x = 0; x < width; x++)
            to[(lines + y) * stride + x] = x + y * 2 + k * 11 + 100;
}
static int is_drawn(const unsigned char *is, int k, int width, int height, int stride, int lines) {
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++)
            if (is[y * stride + x] != (unsigned char) (x * 3 + y * 5 + k * 7))
                return printf("  picture %d differs at %d,%d\n", k, x, y), 0;
    for (int y = 0; y < height / 2; y++)
        for (int x = 0; x < width; x++)
            if (is[(lines + y) * stride + x] != (unsigned char) (x + y * 2 + k * 11 + 100))
                return printf("  the colors of picture %d differ at %d,%d\n", k, x, y), 0;
    return 1;
}

struct stream { unsigned char *data[64]; int size[64], key[64], count; long time[64]; };
static int encode(struct stream *s, int width, int height, int count) {
    int fd = device(1, 0);
    struct v4l2_format in = {.type = OUT, .fmt.pix_mp = {.width = width, .height = height, .pixelformat = V4L2_PIX_FMT_NV12}}, out = {.type = CAP, .fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264};
    struct v4l2_ext_control gop = {.id = V4L2_CID_MPEG_VIDEO_GOP_SIZE, .value = 5};
    struct v4l2_ext_controls controls = {.which = V4L2_CTRL_CLASS_MPEG, .count = 1, .controls = &gop};
    struct queue from, to;
    struct v4l2_buffer b;
    struct v4l2_plane plane;
    SURE(fd >= 0 && ioctl(fd, VIDIOC_S_FMT, &in) == 0 && ioctl(fd, VIDIOC_S_FMT, &out) == 0 && ioctl(fd, VIDIOC_S_EXT_CTRLS, &controls) == 0);
    struct v4l2_selection crop = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .target = V4L2_SEL_TGT_CROP, .r = {0, 0, width, height}};
    SURE(ioctl(fd, VIDIOC_S_SELECTION, &crop) == 0 && crop.r.width == width && crop.r.height == height);
    SURE(buffers(fd, &from, OUT, 4) && buffers(fd, &to, CAP, 4) && on(fd, OUT) && on(fd, CAP));
    for (int i = 0; i < to.count; i++)
        SURE(queue(fd, &to, i, 0, 0));
    const int stride = in.fmt.pix_mp.plane_fmt[0].bytesperline, lines = in.fmt.pix_mp.height;
    s->count = 0;
    for (int given = 0, ended = 0; !ended;) {
        struct pollfd p = {.fd = fd, .events = POLLIN | POLLOUT};
        int i = -1;
        if (given >= from.count)
            SURE(poll(&p, 1, 5000) == 1);
        if (given < from.count)
            i = given;
        else if (p.revents & POLLOUT)
            i = dequeue(fd, &from, &b, &plane);
        if (i >= 0 && given < count) {
            draw(from.memory[i], given, width, height, stride, lines);
            SURE(queue(fd, &from, i, stride * lines * 3 / 2, given + 1));
            if (++given == count) {
                struct v4l2_encoder_cmd stop = {.cmd = V4L2_ENC_CMD_STOP};
                SURE(ioctl(fd, VIDIOC_ENCODER_CMD, &stop) == 0);
            }
        }
        if (p.revents & POLLIN) {
            SURE((i = dequeue(fd, &to, &b, &plane)) >= 0);
            if (plane.bytesused > 0) {
                s->data[s->count] = memcpy(malloc(plane.bytesused), to.memory[i], plane.bytesused);
                s->size[s->count] = plane.bytesused, s->time[s->count] = b.timestamp.tv_sec, s->key[s->count++] = !!(b.flags & V4L2_BUF_FLAG_KEYFRAME);
            }
            ended = !!(b.flags & V4L2_BUF_FLAG_LAST);
            if (!ended)
                SURE(queue(fd, &to, i, 0, 0));
        }
    }
    SURE(FAILS(EPIPE, ioctl(fd, VIDIOC_DQBUF, &b)));
    done(fd, &from, &to);
    return 1;
}
// Gives a decoder these streams one after the other, and looks at what comes out.
static int decode(struct stream *streams, const int (*sizes)[2], int count, int flags) {
    int fd = device(0, flags), stream = 0, packet = 0, out = 0, set_up = 0, stopped = 0;
    struct v4l2_format in = {.type = OUT, .fmt.pix_mp = {.width = 64, .height = 64, .pixelformat = V4L2_PIX_FMT_H264, .plane_fmt[0].sizeimage = 1 << 20}}, f = {.type = CAP};
    struct v4l2_event_subscription change = {.type = V4L2_EVENT_SOURCE_CHANGE}, eos = {.type = V4L2_EVENT_EOS};
    struct queue from, to = {0};
    struct v4l2_buffer b;
    struct v4l2_plane plane;
    SURE(fd >= 0 && ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &change) == 0 && ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &eos) == 0 && ioctl(fd, VIDIOC_S_FMT, &in) == 0 && buffers(fd, &from, OUT, 3) && on(fd, OUT));
    int spare[32], spares = from.count, changes = 0;
    for (int i = 0; i < spares; i++)
        spare[i] = i;
    for (int at = 0; at < count;) {        // the stream whose pictures come out
        while (spares > 0 && stream < count) {
            int i = spare[--spares];
            memcpy(from.memory[i], streams[stream].data[packet], streams[stream].size[packet]);
            SURE(queue(fd, &from, i, streams[stream].size[packet], stream * 100 + packet + 1));
            if (++packet == streams[stream].count)
                packet = 0, stream++;
        }
        if (stream == count && !stopped) {
            struct v4l2_decoder_cmd stop = {.cmd = V4L2_DEC_CMD_STOP};
            SURE(ioctl(fd, VIDIOC_DECODER_CMD, &stop) == 0);
            stopped = 1;
        }
        struct pollfd p = {.fd = fd, .events = POLLIN | POLLOUT | POLLPRI};
        SURE(poll(&p, 1, 5000) == 1);
        if (p.revents & POLLOUT)
            SURE((spare[spares++] = dequeue(fd, &from, &b, &plane)) >= 0);
        int last = 0;
        if (set_up && p.revents & POLLIN) {
            int i = dequeue(fd, &to, &b, &plane);
            SURE(i >= 0);
            if (plane.bytesused > 0) {
                SURE(b.timestamp.tv_sec == at * 100 + out + 1 && b.timestamp.tv_usec == b.timestamp.tv_sec * 10);
                SURE(is_drawn(to.memory[i], out, sizes[at][0], sizes[at][1], f.fmt.pix_mp.plane_fmt[0].bytesperline, f.fmt.pix_mp.height));
                out++;
            }
            last = !!(b.flags & V4L2_BUF_FLAG_LAST);
            if (!last)
                SURE(queue(fd, &to, i, 0, 0));
        }
        if (p.revents & POLLPRI) {
            struct v4l2_event e;
            SURE(ioctl(fd, VIDIOC_DQEVENT, &e) == 0);
            changes += e.type == V4L2_EVENT_SOURCE_CHANGE && e.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION;
        }
        if (set_up ? last && changes > at + 1 : changes > 0) {
            if (set_up) {
                SURE(out == streams[at].count);
                at++, out = 0;
                SURE(off(fd, CAP));
                for (int i = 0; i < to.count; i++)
                    munmap(to.memory[i], to.size);
            }
            f = (struct v4l2_format) {.type = CAP};
            struct v4l2_selection seen = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE};
            struct v4l2_requestbuffers none = {.type = CAP, .memory = V4L2_MEMORY_MMAP};
            SURE(ioctl(fd, VIDIOC_G_FMT, &f) == 0 && ioctl(fd, VIDIOC_G_SELECTION, &seen) == 0 && (int) seen.r.width == sizes[at][0] && (int) seen.r.height == sizes[at][1]);
            SURE(ioctl(fd, VIDIOC_REQBUFS, &none) == 0 && buffers(fd, &to, CAP, 5) && on(fd, CAP));
            for (int i = 0; i < to.count; i++)
                SURE(queue(fd, &to, i, 0, 0));
            set_up = 1;
        } else if (last) {
            SURE(stopped && out == streams[at].count);
            at++;
        }
    }
    done(fd, &from, &to);
    return 1;
}

static int about(void) {
    struct v4l2_capability c;
    struct v4l2_fmtdesc f = {.type = OUT};
    struct v4l2_format fmt = {.type = CAP};
    int fd = device(0, 0), other = device(1, 0);
    SURE(fd >= 0 && other >= 0 && ioctl(fd, VIDIOC_QUERYCAP, &c) == 0 && c.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE && c.device_caps & V4L2_CAP_STREAMING);
    SURE(ioctl(fd, VIDIOC_ENUM_FMT, &f) == 0 && f.pixelformat == V4L2_PIX_FMT_H264 && f.flags & V4L2_FMT_FLAG_COMPRESSED && (f.index = 1, ioctl(fd, VIDIOC_ENUM_FMT, &f)) == 0 && f.pixelformat == V4L2_PIX_FMT_VP9 && (f.index = 2, FAILS(EINVAL, ioctl(fd, VIDIOC_ENUM_FMT, &f))));
    SURE(ioctl(fd, VIDIOC_G_FMT, &fmt) == 0 && fmt.fmt.pix_mp.pixelformat == V4L2_PIX_FMT_NV12 && fmt.fmt.pix_mp.num_planes == 1);
    SURE(FAILS(ENOTTY, ioctl(fd, VIDIOC_G_STD, &fmt)) && FAILS(EFAULT, ioctl(fd, VIDIOC_QUERYCAP, NULL)) && FAILS(EINVAL, mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0)));
    int q = CAP;
    SURE(FAILS(EINVAL, ioctl(fd, VIDIOC_STREAMON, &q)) && FAILS(EINVAL, ioctl(fd, VIDIOC_STREAMOFF, (q = 77, &q))));
    SURE(FAILS(ENXIO, open("/dev/video2", O_RDWR)));
    return 1;
}
static struct stream a, b;
static int back_again(void) {
    static const int size[1][2] = {{320, 240}};
    SURE(encode(&a, 320, 240, 24) && a.count == 24 && a.key[0] && a.key[5] && !a.key[6] && a.time[0] == 1 && a.time[23] == 24);
    return decode(&a, size, 1, 0) && decode(&a, size, 1, O_NONBLOCK);
}
static int another_size(void) {
    static const int sizes[2][2] = {{320, 240}, {640, 358}};
    SURE(encode(&a, 320, 240, 9) && encode(&b, 640, 358, 12));
    struct stream both[2] = {a, b};
    return decode(both, sizes, 2, 0);
}
static int memory_stays(void) {
    int fd = device(1, 0);
    struct queue q;
    struct v4l2_requestbuffers none = {.type = OUT, .memory = V4L2_MEMORY_MMAP};
    SURE(buffers(fd, &q, OUT, 4));
    memset(q.memory[1], 7, q.size);
    SURE(ioctl(fd, VIDIOC_REQBUFS, &none) == 0 && q.memory[1][q.size - 1] == 7);
    close(fd);
    SURE(q.memory[1][0] == 7 && munmap(q.memory[1], q.size) == 0 && munmap(q.memory[0], q.size) == 0);
    pid_t child = fork();
    if (child == 0)
        _exit(q.memory[2][0] == 0);
    int st;
    SURE(waitpid(child, &st, 0) == child && st == 1 << 8);
    return 1;
}
static int waiting(void) {
    int fd = device(0, 0), quick = device(0, O_NONBLOCK);
    struct queue q;
    struct v4l2_format in = {.type = OUT, .fmt.pix_mp = {.width = 64, .height = 64, .pixelformat = V4L2_PIX_FMT_H264}};
    struct v4l2_buffer b;
    struct v4l2_plane plane;
    SURE(ioctl(quick, VIDIOC_S_FMT, &in) == 0 && buffers(quick, &q, OUT, 2) && on(quick, OUT) && dequeue(quick, &q, &b, &plane) == -1 && errno == EAGAIN);
    // what is no stream comes back at once, marked
    SURE(ioctl(fd, VIDIOC_S_FMT, &in) == 0 && buffers(fd, &q, OUT, 2) && on(fd, OUT) && queue(fd, &q, 0, 100, 1) && dequeue(fd, &q, &b, &plane) == 0 && b.flags & V4L2_BUF_FLAG_ERROR);
    // who waits for nothing is still told of a signal
    pid_t child = fork();
    if (child == 0) {
        dequeue(fd, &q, &b, &plane);
        _exit(1);
    }
    usleep(100000);
    int st;
    SURE(waitpid(child, &st, WNOHANG) == 0 && kill(child, SIGTERM) == 0 && waitpid(child, &st, 0) == child && st == SIGTERM);
    return 1;
}
static int several(void) {
    int st, good = 1;
    for (int i = 0; i < 4; i++)
        if (fork() == 0)
            _exit(back_again());
    while (wait(&st) > 0)
        good &= st == 1 << 8;
    // any number may be open, and eight at work
    int fds[100], n = 0, working = 0;
    struct queue q;
    while (n < 100 && (fds[n] = device(0, 0)) >= 0)
        n++;
    for (int i = 0; i < 9 && buffers(fds[i], &q, OUT, 2) && on(fds[i], OUT); i++)
        working++;
    SURE(good && n == 100 && working == 8);
    return 1;
}

int main(void) {
    mknod("/dev/video0", S_IFCHR | 0660, makedev(81, 0));
    mknod("/dev/video1", S_IFCHR | 0660, makedev(81, 1));
    mknod("/dev/video2", S_IFCHR | 0660, makedev(81, 2));
    int fd = device(0, 0);
    if (fd < 0)
        return printf("no video devices: %s%s\n", strerror(errno), errno == ENXIO ? " (without ISH_TEST_VIDEO=1 that is right)" : ""), 77;
    close(fd);
    check("what they say of themselves", about);
    check("encoded and decoded: the same pictures", back_again);
    check("another size in the middle", another_size);
    check("mapped memory outlives the buffers", memory_stays);
    check("waiting", waiting);
    check("several at once", several);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
