// What the video devices do (fs/video.h): a decoder and an encoder with V4L2's interface
// for such (memory-to-memory, stateful, multi-planar: https://docs.kernel.org/
// userspace-api/media/v4l/dev-decoder.html and dev-encoder.html). Each open descriptor
// is a device of its own, with a thread that takes what is queued, has the host's codec
// do it, and fills the buffers of the other queue. It knows nothing of the kernel:
// that is in fs/video.c.
#if defined(__linux__)
#define _GNU_SOURCE // pthread_setname_np
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include "fs/v4l2.h"
#include "fs/video.h"
#include "fs/video-device.h"

// They are the memory of the process that ish runs in.
#define MAX_SESSIONS 8 // at work; open may be any number
#define MAX_BUFFERS 32
#define MAX_MEMORY (384ll << 20)
#define MIN_SIDE 16
#define MAX_SIDE 8192
#define PAGE 16384
#define ALIGN(n, to) (((n) + (to) - 1) / (to) * (to))

static const struct video_codecs *codecs; // set once, before the first session
static atomic_int sessions;
static atomic_llong memory_used;

// ==== Buffers ====

// Mapped by the guest, it outlives its queue.
struct memory {
    void *bytes;
    size_t size;
    atomic_int holders;
};

// Whole pages of the system's, all zeros: the guest gets them as its own.
#if defined(_WIN32)
static void *pages_new(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}
static void pages_free(void *bytes, size_t size) {
    (void) size, VirtualFree(bytes, 0, MEM_RELEASE);
}
#else
static void *pages_new(size_t size) {
    void *const bytes = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return bytes == MAP_FAILED ? NULL : bytes;
}
static void pages_free(void *bytes, size_t size) {
    munmap(bytes, size);
}
#endif

static struct memory *memory_new(size_t size) {
    size = ALIGN(size, PAGE);
    if (atomic_fetch_add(&memory_used, (long long) size) + (long long) size > MAX_MEMORY)
        goto no;
    void *bytes = pages_new(size);
    if (!bytes)
        goto no;
    struct memory *memory = malloc(sizeof(*memory));
    *memory = (struct memory){.bytes = bytes, .size = size, .holders = 1};
    return memory;
no:
    atomic_fetch_sub(&memory_used, (long long) size);
    return NULL;
}

static void memory_release(void *owner) {
    struct memory *memory = owner;
    if (atomic_fetch_sub(&memory->holders, 1) != 1)
        return;
    pages_free(memory->bytes, memory->size);
    atomic_fetch_sub(&memory_used, (long long) memory->size);
    free(memory);
}

enum state { WITH_GUEST, QUEUED, WORKING, DONE };

struct slot {
    struct memory *memory;
    enum state state;
    size_t used, offset;
    uint32_t flags, sequence;
    int64_t seconds, microseconds;
    uint8_t timecode[16];
    bool key_wanted;
};

struct line {
    int index[MAX_BUFFERS], count;
};
static void push(struct line *line, int index) {
    line->index[line->count++] = index;
}
static int pull(struct line *line) {
    const int first = line->index[0];
    memmove(line->index, line->index + 1, (size_t) --line->count * sizeof(int));
    return first;
}

struct queue {
    uint32_t type;
    struct format format;
    bool streaming;
    int count;
    size_t size; // of each buffer
    struct slot slots[MAX_BUFFERS];
    struct line queued, done;
    uint32_t sequence;
};

// ==== Controls ====

struct setting {
    uint32_t id, type;
    const char *name;
    int64_t minimum, maximum, step, standard;
    uint32_t flags;
    const char *const *menu; // NULL where there is a hole
};

static const char *const bitrate_modes[] = {"Variable Bitrate", "Constant Bitrate"};
static const char *const header_modes[] = {"Separate Buffer", "Joined With 1st Frame"};
static const char *const h264_profiles[] = {"Baseline", "Constrained Baseline", "Main", NULL, "High"};
static const char *const h264_levels[] = {
        "1", "1b", "1.1", "1.2", "1.3", "2", "2.1", "2.2", "3", "3.1", "3.2", "4", "4.1", "4.2", "5", "5.1"};
static const char *const hevc_profiles[] = {"Main"};

static const struct setting decoder_settings[] = {
        {CID_USER_CLASS, CTRL_CLASS, "User Controls", 0, 0, 0, 0, CTRL_READ_ONLY | CTRL_WRITE_ONLY, NULL},
        {CID_MIN_CAPTURE, CTRL_INTEGER, "Min Number of Capture Buffers", 1, MAX_BUFFERS, 1, 2, CTRL_READ_ONLY | CTRL_VOLATILE,
                NULL},
};
static const struct setting encoder_settings[] = {
        {CID_USER_CLASS, CTRL_CLASS, "User Controls", 0, 0, 0, 0, CTRL_READ_ONLY | CTRL_WRITE_ONLY, NULL},
        {CID_MIN_OUTPUT, CTRL_INTEGER, "Min Number of Output Buffers", 1, MAX_BUFFERS, 1, 2, CTRL_READ_ONLY | CTRL_VOLATILE,
                NULL},
        {CID_CODEC_CLASS, CTRL_CLASS, "Codec Controls", 0, 0, 0, 0, CTRL_READ_ONLY | CTRL_WRITE_ONLY, NULL},
        {CID_B_FRAMES, CTRL_INTEGER, "Video B Frames", 0, 4, 1, 0, 0, NULL},
        {CID_GOP_SIZE, CTRL_INTEGER, "Video GOP Size", 0, 3600, 1, 60, 0, NULL},
        {CID_BITRATE_MODE, CTRL_MENU, "Video Bitrate Mode", 0, 1, 0, 0, 0, bitrate_modes},
        {CID_BITRATE, CTRL_INTEGER, "Video Bitrate", 16000, 200000000, 1, 4000000, 0, NULL},
        {CID_BITRATE_PEAK, CTRL_INTEGER, "Video Peak Bitrate", 16000, 400000000, 1, 8000000, 0, NULL},
        {CID_FRAME_RC, CTRL_BOOLEAN, "Frame Level Rate Control Enable", 0, 1, 1, 1, 0, NULL},
        {CID_HEADER_MODE, CTRL_MENU, "Sequence Header Mode", 1, 1, 0, 1, 0, header_modes},
        {CID_FORCE_KEY, CTRL_BUTTON, "Force Key Frame", 0, 0, 0, 0, CTRL_WRITE_ONLY | CTRL_EXECUTE_ON_WRITE, NULL},
        {CID_H264_LEVEL, CTRL_MENU, "H264 Level", 0, 15, 0, 11, 0, h264_levels},
        {CID_H264_PROFILE, CTRL_MENU, "H264 Profile", 0, 4, 0, 4, 0, h264_profiles},
        {CID_HEVC_PROFILE, CTRL_MENU, "HEVC Profile", 0, 0, 0, 0, 0, hevc_profiles},
};
#define COUNT(array) (int) (sizeof(array) / sizeof((array)[0]))
#define MAX_SETTINGS COUNT(encoder_settings)

// ==== One open device ====

#define NUMBERS 256 // how many may be inside a codec at once
#define MAX_EVENTS 8
#define MAX_ASKED 200 // how often a codec is asked whether it has something now, two seconds in all

struct session {
    bool encoder;
    void (*wake)(void *context);
    void *context;

    pthread_mutex_t lock;
    pthread_cond_t work, rest; // something for the thread; the thread is done with a buffer
    pthread_t thread;
    bool has_thread, closing, busy;

    struct queue output, capture;
    const struct setting *settings;
    int settings_count;
    int64_t values[MAX_SETTINGS];
    bool level_set, key_wanted;
    uint32_t priority, rate, rate_base;

    bool wants_eos, wants_change;
    bool wants_control[MAX_SETTINGS], wants_own[MAX_SETTINGS]; // own: what this one changes itself, too
    struct event events[MAX_EVENTS];
    int events_count;
    uint32_t events_sequence;

    void *codec;
    uint64_t number;
    struct {
        int64_t seconds, microseconds;
        uint32_t flags;
        uint8_t timecode[16];
    } stamps[NUMBERS];
    struct video_picture picture; // of the stream, or of what is to be encoded
    bool is_known;                // the decoder has seen what the stream is
    bool has_made;                // the codec's next picture or packet is there and has no buffer yet
    uint64_t made_number;
    uint32_t made_kind;
    int until_stop;        // CMD_STOP: this many of the queued buffers still go before it; -1: none was given
    bool finishing;        // the codec was told that no more comes
    bool owes_last;        // the next CAPTURE buffer goes back empty, with BUF_LAST
    bool at_last;          // it did: nothing more until CAPTURE starts again
    bool last_taken;       // and the program has it
    bool waits_for_format; // the stream's pictures became others, and CAPTURE still has the buffers for the old ones
};

static struct queue *queue_of(struct session *s, uint32_t type) {
    return type == TYPE_OUTPUT ? &s->output : type == TYPE_CAPTURE ? &s->capture : NULL;
}
static struct queue *raw(struct session *s) {
    return s->encoder ? &s->output : &s->capture;
}

static int64_t *value_of(struct session *s, uint32_t id) {
    for (int i = 0; i < s->settings_count; i++)
        if (s->settings[i].id == id)
            return &s->values[i];
    return NULL;
}

static void push_event(struct session *s, struct event event) {
    if (s->events_count == MAX_EVENTS)
        memmove(s->events, s->events + 1, sizeof(struct event) * (size_t) --s->events_count);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    event.sequence = s->events_sequence++;
    event.seconds = now.tv_sec;
    event.nanoseconds = now.tv_nsec;
    s->events[s->events_count++] = event;
}
static void add_event(struct session *s, uint32_t type, uint32_t changes) {
    if (type == EVENT_EOS ? s->wants_eos : s->wants_change)
        push_event(s, (struct event){.type = type, .changes = changes});
}
static void add_control_event(struct session *s, int i, uint32_t changes) {
    const struct setting *c = &s->settings[i];
    const struct event_control what = {.changes = changes,
            .type = c->type,
            .value = c->flags & CTRL_WRITE_ONLY ? 0 : (int32_t) s->values[i],
            .flags = c->flags,
            .minimum = (int32_t) c->minimum,
            .maximum = (int32_t) c->maximum,
            .step = c->type == CTRL_MENU ? 1 : (int32_t) c->step,
            .default_value = (int32_t) c->standard};
    struct event event = {.type = EVENT_CTRL, .id = c->id};
    memcpy(event.data, &what, sizeof(what));
    push_event(s, event);
}

// Waits until the thread is done with what it has at hand: the lock is held again then.
static void settle(struct session *s) {
    while (s->busy)
        pthread_cond_wait(&s->rest, &s->lock);
}

static void drop_codec(struct session *s) {
    if (s->codec)
        codecs->close(s->codec);
    s->codec = NULL;
    s->has_made = s->finishing = false;
    s->until_stop = -1;
}

// ==== Formats ====

static bool is_coded(bool encoder, uint32_t pixels) {
    for (const uint32_t *has = codecs->coded(encoder); *has; has++)
        if (*has == pixels)
            return true;
    return false;
}

// The layouts of pictures: 10 bits only for what has 10.
static int raw_formats(struct session *s, uint32_t formats[3]) {
    int count = 0;
    if (!s->encoder && s->is_known && s->picture.depth > 8)
        formats[count++] = PIX_P010;
    formats[count++] = PIX_NV12;
    formats[count++] = PIX_YUV420;
    return count;
}

static struct video_layout layout_of(const struct format *format) {
    return (struct video_layout){
            .pixels = format->pixelformat, .stride = (int) format->plane[0].bytesperline, .lines = (int) format->height};
}

static uint32_t side(uint32_t given) {
    return given < MIN_SIDE ? MIN_SIDE : given > MAX_SIDE ? MAX_SIDE : given;
}

// Makes a format one that can be, as VIDIOC_TRY_FMT says.
static void adjust(struct session *s, const struct queue *queue, struct format *f) {
    const bool is_raw = queue == raw(s);
    const uint32_t width = f->width, height = f->height, size = f->plane[0].sizeimage;
    struct format made = {.type = queue->type, .field = FIELD_NONE, .num_planes = 1, .pixelformat = f->pixelformat};
    // The colors are the program's to say on OUTPUT; CAPTURE has the same.
    const struct format *colors = queue->type == TYPE_OUTPUT ? f : &s->output.format;
    made.colorspace = colors->colorspace, made.ycbcr_enc = colors->ycbcr_enc, made.quantization = colors->quantization,
    made.xfer_func = colors->xfer_func;
    if (is_raw) {
        uint32_t formats[3];
        const int count = raw_formats(s, formats);
        bool is_one = false;
        for (int i = 0; i < count; i++)
            is_one |= formats[i] == made.pixelformat;
        if (!is_one)
            made.pixelformat = formats[0];
        // A decoder's pictures are as large as the stream's.
        made.width = s->encoder ? side(width) & ~1u : ALIGN(side((uint32_t) s->picture.width), 16);
        made.height = s->encoder ? side(height) & ~1u : ALIGN(side((uint32_t) s->picture.height), 16);
        if (!s->encoder && s->is_known) {
            made.colorspace = s->picture.colorspace ? s->picture.colorspace : made.colorspace;
            made.ycbcr_enc = s->picture.ycbcr_enc, made.quantization = s->picture.quantization,
            made.xfer_func = s->picture.xfer_func;
        }
        const uint32_t line = ALIGN(made.width * (made.pixelformat == PIX_P010 ? 2 : 1), 64);
        made.plane[0].bytesperline = line;
        made.plane[0].sizeimage = line * made.height * 3 / 2;
    } else {
        if (!is_coded(s->encoder, made.pixelformat))
            made.pixelformat = codecs->coded(s->encoder)[0];
        // An encoder's stream is as large as its pictures.
        made.width = s->encoder ? (uint32_t) s->picture.width : side(width);
        made.height = s->encoder ? (uint32_t) s->picture.height : side(height);
        const uint32_t least = ALIGN(made.width, 16) * ALIGN(made.height, 16) * 3 / 4;
        const uint32_t standard = least < (512u << 10) ? 512u << 10 : least, most = 32u << 20;
        made.plane[0].sizeimage = size == 0 ? standard : size < 4096 ? 4096 : size > most ? most : size;
    }
    *f = made;
}

static int set_format(struct session *s, struct queue *queue, struct format *f) {
    if (queue->count > 0)
        return -L_EBUSY;
    if (s->encoder || queue->type == TYPE_OUTPUT) {
        settle(s);
        drop_codec(s);
    }
    adjust(s, queue, f);
    queue->format = *f;
    if (queue->type == TYPE_OUTPUT) {
        // What the program says of its stream or pictures; a decoder finds out by itself, and says so.
        s->picture.width = (int) f->width, s->picture.height = (int) f->height;
        if (!s->encoder)
            s->is_known = false, s->picture.depth = 8;
        s->picture.colorspace = (uint8_t) f->colorspace, s->picture.ycbcr_enc = f->ycbcr_enc,
        s->picture.quantization = f->quantization, s->picture.xfer_func = f->xfer_func;
        if (s->capture.count == 0) {
            struct format other = s->capture.format;
            adjust(s, &s->capture, &other);
            s->capture.format = other;
        }
    }
    return 0;
}

static void put_name(void *to, const char *name, size_t size) {
    snprintf(to, size, "%s", name);
}

static const char *name_of(uint32_t pixels) {
    switch (pixels) {
        case PIX_H264:
            return "H.264";
        case PIX_HEVC:
            return "HEVC";
        case PIX_VP8:
            return "VP8";
        case PIX_VP9:
            return "VP9";
        case PIX_AV1:
            return "AV1";
        case PIX_MPEG2:
            return "MPEG-2 ES";
        case PIX_MPEG4:
            return "MPEG-4 Part 2 ES";
        case PIX_NV12:
            return "Y/UV 4:2:0";
        case PIX_YUV420:
            return "Planar YUV 4:2:0";
        default:
            return "10-bit Y/UV 4:2:0";
    }
}

static int enum_format(struct session *s, struct fmtdesc *d) {
    struct queue *queue = queue_of(s, d->type);
    if (!queue || d->mbus_code)
        return -L_EINVAL;
    uint32_t formats[3], pixels = 0;
    if (queue == raw(s)) {
        if (d->index < (uint32_t) raw_formats(s, formats))
            pixels = formats[d->index];
    } else {
        const uint32_t *has = codecs->coded(s->encoder);
        for (uint32_t i = 0; has[i] && !pixels; i++)
            if (i == d->index)
                pixels = has[i];
    }
    if (!pixels)
        return -L_EINVAL;
    *d = (struct fmtdesc){.index = d->index,
            .type = d->type,
            .pixelformat = pixels,
            .flags = queue == raw(s) ? 0 : FMT_COMPRESSED | (s->encoder ? 0 : FMT_DYN_RESOLUTION)};
    put_name(d->description, name_of(pixels), sizeof(d->description));
    return 0;
}

// What of a picture is to be seen: its buffers are a little larger.
static int select_rect(struct session *s, struct selection *sel, bool set) {
    struct queue *queue = sel->type == TYPE_OUTPUT_SINGLE    ? &s->output
                          : sel->type == TYPE_CAPTURE_SINGLE ? &s->capture
                                                             : queue_of(s, sel->type);
    if (!queue || queue != raw(s))
        return -L_EINVAL;
    memset(sel->reserved, 0, sizeof(sel->reserved));
    const struct rect seen = {.width = (uint32_t) s->picture.width, .height = (uint32_t) s->picture.height},
                      all = {.width = queue->format.width, .height = queue->format.height};
    if (s->encoder) {
        if (sel->target != SEL_CROP && sel->target != SEL_CROP_DEFAULT && sel->target != SEL_CROP_BOUNDS)
            return -L_EINVAL;
        if (set) {
            if (sel->target != SEL_CROP)
                return -L_EINVAL;
            if (queue->count > 0)
                return -L_EBUSY;
            // From the corner, in steps of two.
            const uint32_t width = sel->r.width & ~1u, height = sel->r.height & ~1u;
            s->picture.width = (int) (width < MIN_SIDE ? MIN_SIDE : width > all.width ? all.width : width);
            s->picture.height = (int) (height < MIN_SIDE ? MIN_SIDE : height > all.height ? all.height : height);
            struct format f = s->capture.format;
            if (s->capture.count == 0)
                adjust(s, &s->capture, &f), s->capture.format = f;
        }
        sel->r = sel->target == SEL_CROP
                         ? (struct rect){.width = (uint32_t) s->picture.width, .height = (uint32_t) s->picture.height}
                         : all;
        return 0;
    }
    switch (sel->target) {
        // To set either is to be told the only one there is: FFmpeg asks so what is to be seen.
        case SEL_COMPOSE:
        case SEL_CROP:
            sel->r = seen;
            return 0;
        case SEL_CROP_DEFAULT:
        case SEL_CROP_BOUNDS:
        case SEL_COMPOSE_DEFAULT:
        case SEL_COMPOSE_BOUNDS:
            if (set)
                return -L_EINVAL;
            sel->r = seen;
            return 0;
        case SEL_COMPOSE_PADDED:
            if (set)
                return -L_EINVAL;
            sel->r = all;
            return 0;
        default:
            return -L_EINVAL;
    }
}

// What came before those calls does the same by another name: for pictures that go in,
// it said "crop" of what is "compose" now, which this device has not.
static int select_older(struct session *s, uint32_t command, void *argument) {
    const uint32_t type = *(uint32_t *) argument;
    const bool gives = type == TYPE_OUTPUT || type == TYPE_OUTPUT_SINGLE;
    struct selection sel = {.type = type, .target = gives ? SEL_COMPOSE : SEL_CROP};
    if (command == CROPCAP) {
        struct cropcap *cap = argument;
        sel.target = gives ? SEL_COMPOSE_BOUNDS : SEL_CROP_BOUNDS;
        int err = select_rect(s, &sel, false);
        if (err)
            return err;
        cap->bounds = sel.r;
        sel.target = gives ? SEL_COMPOSE_DEFAULT : SEL_CROP_DEFAULT;
        err = select_rect(s, &sel, false);
        cap->standard = sel.r;
        cap->numerator = cap->denominator = 1;
        return err;
    }
    struct crop *crop = argument;
    sel.r = crop->c;
    const int err = select_rect(s, &sel, command == S_CROP);
    if (!err && command == G_CROP)
        crop->c = sel.r;
    return err;
}

// ==== Controls ====

static int find_setting(struct session *s, uint32_t id, bool next) {
    for (int i = 0; i < s->settings_count; i++)
        if (next ? s->settings[i].id > id : s->settings[i].id == id)
            return i;
    return -1;
}

static int query_control(struct session *s, struct query_ext_ctrl *q) {
    // There are no compound ones: asking for the next of those alone finds none.
    const bool next = q->id & CTRL_NEXT, compound = q->id & CTRL_NEXT_COMPOUND;
    if (compound && !next)
        return -L_EINVAL;
    const int i = find_setting(s, q->id & ~(CTRL_NEXT | CTRL_NEXT_COMPOUND), next);
    if (i < 0)
        return -L_EINVAL;
    const struct setting *c = &s->settings[i];
    *q = (struct query_ext_ctrl){.id = c->id,
            .type = c->type,
            .minimum = c->minimum,
            .maximum = c->maximum,
            .step = (uint64_t) c->step,
            .default_value = c->standard,
            .flags = c->flags,
            .elem_size = c->type == CTRL_BUTTON || c->type == CTRL_CLASS ? 0 : 4,
            .elems = 1};
    if (c->type == CTRL_MENU)
        q->step = 1;
    put_name(q->name, c->name, sizeof(q->name));
    return 0;
}

static int query_menu(struct session *s, struct querymenu *q) {
    const int i = find_setting(s, q->id, false);
    if (i < 0 || s->settings[i].type != CTRL_MENU)
        return -L_EINVAL;
    const struct setting *c = &s->settings[i];
    if (q->index < c->minimum || q->index > c->maximum || !c->menu[q->index])
        return -L_EINVAL;
    memset(q->name, 0, sizeof(q->name));
    put_name(q->name, c->menu[q->index], sizeof(q->name));
    q->reserved = 0;
    return 0;
}

static int get_control(struct session *s, uint32_t id, bool standard, int32_t *value) {
    const int i = find_setting(s, id, false);
    if (i < 0)
        return -L_EINVAL;
    if (s->settings[i].flags & CTRL_WRITE_ONLY)
        return -L_EACCES;
    *value = (int32_t) (standard ? s->settings[i].standard : s->values[i]);
    return 0;
}

// Values out of range become the nearest, but not those of menus.
static int set_control(struct session *s, uint32_t id, int32_t *value, bool really) {
    const int i = find_setting(s, id, false);
    if (i < 0)
        return -L_EINVAL;
    const struct setting *c = &s->settings[i];
    if (c->flags & CTRL_READ_ONLY)
        return -L_EACCES;
    if (c->type == CTRL_BUTTON) {
        if (really)
            s->key_wanted = true;
        return 0;
    }
    if (c->type == CTRL_MENU) {
        if (*value < c->minimum || *value > c->maximum)
            return -L_ERANGE;
        if (!c->menu[*value])
            return -L_EINVAL;
    }
    if (c->type == CTRL_BOOLEAN)
        *value = *value != 0;
    *value = (int32_t) (*value < c->minimum ? c->minimum : *value > c->maximum ? c->maximum : *value);
    if (really) {
        const bool changes = s->values[i] != *value;
        s->values[i] = *value;
        if (changes && s->wants_own[i])
            add_control_event(s, i, CONTROL_VALUE);
        if (id == CID_H264_LEVEL)
            s->level_set = true;
    }
    return 0;
}

static int ext_controls(struct session *s, uint32_t command, struct ext_controls *all) {
    // Before anything is done, an error names none of them.
    all->error_index = all->count;
    if (all->which == WHICH_REQUEST || (all->which == WHICH_DEFAULT && command != G_EXT_CTRLS))
        return -L_EINVAL;
    const uint32_t class = all->which == WHICH_DEFAULT ? 0 : all->which & 0x0fff0000;
    if (all->count == 0) {
        for (int i = 0; class && i < s->settings_count; i++)
            if ((s->settings[i].id & 0x0fff0000) == class)
                return 0;
        return class ? -L_EINVAL : 0;
    }
    if (!all->controls)
        return -L_EINVAL;
    for (int round = 0; round < (command == S_EXT_CTRLS ? 2 : 1); round++) {
        for (uint32_t i = 0; i < all->count; i++) {
            struct ext_control *c = &all->controls[i];
            int32_t value = c->value;
            int err = class && (c->id & 0x0fff0000) != class ? -L_EINVAL : 0;
            if (!err)
                err = command == G_EXT_CTRLS ? get_control(s, c->id, all->which == WHICH_DEFAULT, &value)
                                             : set_control(s, c->id, &value, round == 1);
            if (err) {
                // Of what was only looked at there is no saying, but for who asks just that.
                if (command == TRY_EXT_CTRLS || round == 1)
                    all->error_index = i;
                return err;
            }
            c->value = value;
        }
    }
    return 0;
}

// ==== What the thread does ====

static void give_back(struct queue *queue, int index, bool broken) {
    struct slot *slot = &queue->slots[index];
    slot->state = DONE;
    if (broken)
        slot->flags |= BUF_ERROR;
    push(&queue->done, index);
}

// Empties `queue`: the buffers are the program's again.
static void take_all_back(struct queue *queue) {
    for (int i = 0; i < queue->count; i++) {
        queue->slots[i].state = WITH_GUEST;
        queue->slots[i].flags = 0;
    }
    queue->queued.count = queue->done.count = 0;
}

static int take(struct queue *queue) {
    const int index = pull(&queue->queued);
    queue->slots[index].state = WORKING;
    return index;
}

static void wake(struct session *s) {
    pthread_mutex_unlock(&s->lock);
    s->wake(s->context);
    pthread_mutex_lock(&s->lock);
}

// Around what takes a while; what it uses stays as it is until then (`settle`).
static void let_go(struct session *s) {
    s->busy = true;
    pthread_mutex_unlock(&s->lock);
}
static void hold_again(struct session *s) {
    pthread_mutex_lock(&s->lock);
    s->busy = false;
    pthread_cond_broadcast(&s->rest);
}

static bool is_same(struct video_picture a, struct video_picture b) {
    return a.width == b.width && a.height == b.height && (a.depth > 8) == (b.depth > 8);
}

// The pictures are not what CAPTURE was set up for. A program that has buffers already gets one marked as the last, and sets
// up others.
static void announce(struct session *s, struct video_picture picture) {
    s->picture = picture;
    s->is_known = true;
    s->waits_for_format = s->capture.count > 0;
    adjust(s, &s->capture, &s->capture.format);
    add_event(s, EVENT_SOURCE_CHANGE, CHANGE_RESOLUTION);
}

// The program begins CAPTURE again, with buffers that may be large enough for the new pictures, too.
static void capture_again(struct session *s) {
    s->owes_last = s->at_last = s->last_taken = false;
    if (s->capture.format.plane[0].sizeimage <= s->capture.size)
        s->waits_for_format = false;
}

static bool end_stream(struct session *s) {
    s->owes_last = true;
    add_event(s, EVENT_EOS, 0);
    wake(s);
    return true;
}

// Whether buffers of CAPTURE, as it is set up, are right for a picture.
static bool fits(struct session *s, struct video_picture picture) {
    return s->is_known && is_same(picture, s->picture) && !s->waits_for_format;
}

static bool open_codec(struct session *s) {
    if (s->encoder) {
        struct video_encoder_setup setup = {
                .coded = s->capture.format.pixelformat,
                .picture = s->picture,
                .rate = (int) s->rate,
                .rate_base = (int) s->rate_base,
                .bitrate = *value_of(s, CID_BITRATE),
                .peak = *value_of(s, CID_BITRATE_PEAK),
                .constant = *value_of(s, CID_BITRATE_MODE) == 1,
                .gop = (int) *value_of(s, CID_GOP_SIZE),
                .b_frames = (int) *value_of(s, CID_B_FRAMES),
                .profile = s->capture.format.pixelformat == PIX_H264 ? (int) *value_of(s, CID_H264_PROFILE) : -1,
                .level = s->level_set ? (int) *value_of(s, CID_H264_LEVEL) : -1,
        };
        s->codec = codecs->open_encoder(&setup);
    } else {
        s->codec = codecs->open_decoder(s->output.format.pixelformat);
    }
    return s->codec != NULL;
}

// Puts what the codec made into a buffer of CAPTURE.
static void deliver(struct session *s) {
    const int index = take(&s->capture);
    struct slot *slot = &s->capture.slots[index];
    const struct video_layout layout = layout_of(&s->capture.format);
    size_t used = s->capture.format.plane[0].sizeimage;
    // `announce` sees to it that a picture has room.
    bool broken = !s->encoder && used > s->capture.size;
    if (broken)
        used = 0;
    let_go(s);
    if (s->encoder) {
        const void *data = codecs->packet(s->codec, &used);
        broken = used > s->capture.size;
        if (broken)
            used = 0;
        memcpy(slot->memory->bytes, data, used);
    } else if (!broken) {
        codecs->copy_picture(s->codec, slot->memory->bytes, layout);
    }
    hold_again(s);
    s->has_made = false;
    // CAPTURE stops only when this is done (`settle`): the buffer is still the thread's.
    const unsigned n = s->made_number % NUMBERS;
    slot->used = used, slot->offset = 0;
    slot->seconds = s->stamps[n].seconds, slot->microseconds = s->stamps[n].microseconds;
    memcpy(slot->timecode, s->stamps[n].timecode, sizeof(slot->timecode));
    slot->flags = s->made_kind | s->stamps[n].flags;
    slot->sequence = s->capture.sequence++;
    give_back(&s->capture, index, broken);
    wake(s);
}

static void deliver_last(struct session *s) {
    const int index = take(&s->capture);
    struct slot *slot = &s->capture.slots[index];
    slot->used = slot->offset = 0;
    slot->flags = BUF_LAST;
    slot->sequence = s->capture.sequence++;
    s->owes_last = false;
    s->at_last = true;
    give_back(&s->capture, index, false);
    wake(s);
}

// Gives the codec the next buffer of OUTPUT.
static void feed(struct session *s) {
    const int index = take(&s->output);
    struct slot *slot = &s->output.slots[index];
    const uint64_t number = s->number++;
    const unsigned n = number % NUMBERS;
    s->stamps[n].seconds = slot->seconds, s->stamps[n].microseconds = slot->microseconds,
    s->stamps[n].flags = slot->flags & BUF_TIMECODE;
    memcpy(s->stamps[n].timecode, slot->timecode, sizeof(slot->timecode));
    if (s->until_stop > 0)
        s->until_stop--;
    const bool key = slot->key_wanted || slot->flags & BUF_KEYFRAME;
    const struct video_layout layout = layout_of(&s->output.format);
    bool fine = s->codec || open_codec(s);
    struct video_picture found;
    bool is_found = false;
    let_go(s);
    if (fine) {
        const uint8_t *data = (const uint8_t *) slot->memory->bytes + slot->offset;
        const size_t size = slot->used - slot->offset;
        if (s->encoder)
            fine = codecs->encode(s->codec, slot->memory->bytes, layout, number, key);
        else
            fine = size == 0 || codecs->decode(s->codec, data, size, number);
        is_found = !s->encoder && codecs->stream(s->codec, &found) && found.width <= MAX_SIDE && found.height <= MAX_SIDE;
    }
    hold_again(s);
    slot->sequence = s->output.sequence++;
    give_back(&s->output, index, !fine);
    // Before the first picture is out: a program waits for this to make its buffers.
    if (is_found && !s->is_known) {
        // The buffers there are may be for what the program said of the stream, and that may be right.
        const struct format had = s->capture.format;
        const struct video_picture said = s->picture;
        s->is_known = true, s->picture = found;
        adjust(s, &s->capture, &s->capture.format);
        const struct format *now = &s->capture.format;
        if (s->capture.count == 0 || !is_same(said, found) || now->width != had.width || now->height != had.height ||
                now->plane[0].sizeimage > s->capture.size)
            announce(s, found);
    }
    wake(s);
}

// One thing, if there is one to do.
static bool step(struct session *s) {
    if (s->owes_last) {
        if (!s->capture.streaming || s->capture.queued.count == 0)
            return false;
        deliver_last(s);
        return true;
    }
    if (s->at_last || !s->output.streaming || (s->encoder && !s->capture.streaming))
        return false;
    if (s->has_made) {
        const struct video_picture made = s->encoder ? s->picture : codecs->picture(s->codec);
        if (made.width > MAX_SIDE || made.height > MAX_SIDE) {
            s->has_made = false;
            return true;
        }
        if (!s->encoder && !fits(s, made)) {
            if (s->waits_for_format) {
                s->owes_last = s->capture.streaming;
                return s->owes_last;
            }
            announce(s, made);
            wake(s);
            return true;
        }
        if (!s->capture.streaming || s->capture.queued.count == 0)
            return false;
        deliver(s);
        return true;
    }
    if (s->codec) {
        let_go(s);
        uint64_t number = 0;
        uint32_t kind = 0;
        const enum codec_next next = codecs->next(s->codec, &number, &kind);
        hold_again(s);
        if (next == CODEC_HAS) {
            s->has_made = true, s->made_number = number, s->made_kind = kind;
            return true;
        }
        if (next == CODEC_ENDED) {
            codecs->close(s->codec);
            s->codec = NULL;
            s->finishing = false;
            return end_stream(s);
        }
    }
    if (s->until_stop == 0) {
        s->until_stop = -1;
        if (!s->codec)
            return end_stream(s);
        s->finishing = true;
        let_go(s);
        codecs->finish(s->codec);
        hold_again(s);
        return true;
    }
    if (s->output.queued.count == 0)
        return false;
    feed(s);
    return true;
}

static void *run(void *argument) {
    struct session *s = argument;
#if defined(__APPLE__)
    pthread_setname_np("ish.video");
#else
    pthread_setname_np(pthread_self(), "ish.video");
#endif
    pthread_mutex_lock(&s->lock);
    for (int asked = 0; !s->closing;) {
        if (step(s)) {
            asked = 0;
        } else if (s->codec && !s->has_made && (asked < MAX_ASKED || s->finishing) && codecs->is_busy(s->codec)) {
            // Less and less often: some of what goes in never comes out.
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += (1 + asked / 8) * 1000000l;
            if (asked < MAX_ASKED)
                asked++;
            if (until.tv_nsec >= 1000000000l)
                until.tv_sec++, until.tv_nsec -= 1000000000l;
            pthread_cond_timedwait(&s->work, &s->lock, &until);
        } else {
            pthread_cond_wait(&s->work, &s->lock);
        }
    }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

// ==== Queues ====

static int request_buffers(struct session *s, struct requestbuffers *r) {
    struct queue *queue = queue_of(s, r->type);
    if (!queue || r->memory != MEMORY_MMAP)
        return -L_EINVAL;
    r->capabilities = BUF_CAP_MMAP | BUF_CAP_ORPHANED;
    r->flags = 0;
    memset(r->reserved, 0, sizeof(r->reserved));
    if (queue->streaming)
        return -L_EBUSY;
    settle(s);
    take_all_back(queue);
    for (int i = 0; i < queue->count; i++)
        memory_release(queue->slots[i].memory);
    memset(queue->slots, 0, sizeof(queue->slots));
    queue->count = 0;
    if (queue == &s->capture)
        s->waits_for_format = false;
    if (r->count == 0)
        return 0;
    const uint32_t wanted = r->count < 2 ? 2 : r->count > MAX_BUFFERS ? MAX_BUFFERS : r->count;
    queue->size = queue->format.plane[0].sizeimage;
    while (queue->count < (int) wanted) {
        struct memory *memory = memory_new(queue->size);
        if (!memory)
            break;
        queue->slots[queue->count++].memory = memory;
    }
    if (queue->count < 2) {
        if (queue->count == 1)
            memory_release(queue->slots[0].memory);
        memset(queue->slots, 0, sizeof(queue->slots));
        queue->count = 0;
        return -L_ENOMEM;
    }
    r->count = (uint32_t) queue->count;
    return 0;
}

static uint64_t offset_of(const struct queue *queue, int index) {
    return ((queue->type == TYPE_CAPTURE ? 1ull : 0) << 30) + ((uint64_t) index << 24);
}

static void describe(const struct queue *queue, int index, struct buffer *b) {
    const struct slot *slot = &queue->slots[index];
    struct plane *planes = b->planes;
    *b = (struct buffer){.index = (uint32_t) index,
            .type = queue->type,
            .memory = MEMORY_MMAP,
            .field = queue->type == TYPE_OUTPUT && slot->state == WITH_GUEST ? FIELD_ANY : FIELD_NONE,
            .seconds = slot->seconds,
            .microseconds = slot->microseconds,
            .sequence = slot->sequence,
            .planes = planes,
            .length = 1,
            .flags = slot->flags | BUF_TIMESTAMP_COPY};
    memcpy(b->timecode, slot->timecode, sizeof(b->timecode));
    if (atomic_load(&slot->memory->holders) > 1)
        b->flags |= BUF_MAPPED;
    if (slot->state == QUEUED || slot->state == WORKING)
        b->flags |= BUF_QUEUED;
    if (slot->state == DONE)
        b->flags |= BUF_DONE;
    if (planes)
        *planes = (struct plane){.bytesused = (uint32_t) slot->used,
                .length = (uint32_t) queue->size,
                .offset = offset_of(queue, index),
                .data_offset = (uint32_t) slot->offset};
}

static int check_buffer(struct session *s, const struct buffer *b, struct queue **queue) {
    *queue = queue_of(s, b->type);
    if (!*queue || b->index >= (uint32_t) (*queue)->count || !b->planes || b->length < 1)
        return -L_EINVAL;
    return 0;
}

static int queue_buffer(struct session *s, struct buffer *b) {
    struct queue *queue;
    const int err = check_buffer(s, b, &queue);
    if (err || b->memory != MEMORY_MMAP || b->length > 8)
        return -L_EINVAL;
    struct slot *slot = &queue->slots[b->index];
    if (slot->state != WITH_GUEST)
        return -L_EINVAL;
    slot->flags = 0;
    if (queue->type == TYPE_OUTPUT) {
        const struct plane *plane = b->planes;
        if (plane->bytesused > queue->size || (plane->data_offset > 0 && plane->data_offset >= plane->bytesused))
            return -L_EINVAL;
        if (b->field != FIELD_ANY && b->field != FIELD_NONE)
            return -L_EINVAL;
        slot->used = plane->bytesused, slot->offset = plane->data_offset;
        slot->seconds = b->seconds, slot->microseconds = b->microseconds;
        slot->flags = b->flags & (BUF_KEYFRAME | BUF_PFRAME | BUF_BFRAME | BUF_TIMECODE);
        // V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME is about the next buffer that is queued, not about one that waits already.
        slot->key_wanted = s->key_wanted, s->key_wanted = false;
        if (b->flags & BUF_TIMECODE)
            memcpy(slot->timecode, b->timecode, sizeof(slot->timecode));
        // Raw pictures are whole; a program that says nothing means that.
        if (queue == raw(s) && slot->used == 0)
            slot->used = queue->format.plane[0].sizeimage;
    } else {
        slot->used = slot->offset = 0;
    }
    slot->state = QUEUED;
    push(&queue->queued, (int) b->index);
    describe(queue, (int) b->index, b);
    return 0;
}

static int dequeue_buffer(struct session *s, struct buffer *b) {
    struct queue *queue = queue_of(s, b->type);
    if (!queue || b->memory != MEMORY_MMAP || !b->planes || b->length < 1 || !queue->streaming)
        return -L_EINVAL;
    if (queue->done.count == 0)
        return queue == &s->capture && s->last_taken ? -L_EPIPE : -L_EAGAIN;
    const int index = pull(&queue->done);
    struct slot *slot = &queue->slots[index];
    slot->state = WITH_GUEST;
    describe(queue, index, b);
    b->field = FIELD_NONE;
    if (slot->flags & BUF_LAST && s->at_last)
        s->last_taken = true;
    slot->flags &= ~(uint32_t) (BUF_LAST | BUF_ERROR);
    return 0;
}

static int stream_on(struct session *s, struct queue *queue) {
    if (queue->streaming)
        return 0;
    if (queue->count == 0)
        return -L_EINVAL;
    if (!s->has_thread) {
        const bool too_many = atomic_fetch_add(&sessions, 1) >= MAX_SESSIONS;
        if (too_many || pthread_create(&s->thread, NULL, run, s) != 0) {
            atomic_fetch_sub(&sessions, 1);
            return too_many ? -L_EBUSY : -L_ENOMEM;
        }
        s->has_thread = true;
    }
    queue->streaming = true;
    queue->sequence = 0;
    return 0;
}

static int stream_off(struct session *s, struct queue *queue) {
    const bool was = queue->streaming;
    queue->streaming = false;
    settle(s);
    take_all_back(queue);
    if (!was)
        return 0;
    if (s->encoder) {
        // Either: what comes next is a stream of its own.
        drop_codec(s);
        capture_again(s);
    } else if (queue == &s->output) {
        // The stream goes on somewhere else, maybe as another one.
        if (s->codec) {
            if (s->finishing || s->until_stop != -1)
                drop_codec(s);
            else
                codecs->flush(s->codec);
        }
        s->has_made = s->finishing = false;
        s->until_stop = -1;
        if (!s->waits_for_format)
            capture_again(s);
    } else {
        capture_again(s);
    }
    return 0;
}

static int codec_command(struct session *s, uint32_t command, struct codec_cmd *c) {
    const bool is_try = command == TRY_DECODER_CMD || command == TRY_ENCODER_CMD;
    if (s->encoder != (command == ENCODER_CMD || command == TRY_ENCODER_CMD))
        return -L_ENOTTY;
    if (c->cmd != CMD_START && c->cmd != CMD_STOP)
        return -L_EINVAL;
    const size_t size = SIZE_OF(command);
    const uint32_t cmd = c->cmd;
    memset(c, 0, size);
    c->cmd = cmd;
    if (is_try)
        return 0;
    if (cmd == CMD_STOP) {
        // Without a stream there is nothing to end.
        if (!s->output.streaming || (s->at_last && !s->waits_for_format))
            return 0;
        if (s->until_stop >= 0 || s->finishing)
            return -L_EBUSY;
        s->until_stop = s->output.queued.count;
    } else {
        if (s->until_stop >= 0 || s->finishing || s->owes_last)
            return -L_EBUSY;
        capture_again(s);
    }
    return 0;
}

// ==== Calls ====

static int ready_locked(struct session *s) {
    int ready = s->events_count > 0 ? READY_PRIORITY : 0;
    const bool output = s->output.streaming && s->output.queued.count + s->output.done.count + (s->busy ? 1 : 0) > 0;
    const bool capture =
            s->capture.streaming && (s->capture.queued.count + s->capture.done.count + (s->busy ? 1 : 0) > 0 || s->last_taken);
    if (!output && !capture)
        return ready | READY_ERROR;
    if (s->output.done.count > 0)
        ready |= READY_WRITE;
    if (s->capture.done.count > 0 || (s->capture.streaming && s->last_taken))
        ready |= READY_READ;
    return ready;
}

static int subscribe(struct session *s, const struct event_subscription *e, bool on) {
    const int i = e->type == EVENT_CTRL ? find_setting(s, e->id, false) : -1;
    if (e->type == EVENT_ALL && !on) {
        s->wants_eos = s->wants_change = false;
        memset(s->wants_control, false, sizeof(s->wants_control));
        memset(s->wants_own, false, sizeof(s->wants_own));
    } else if (i >= 0) {
        s->wants_control[i] = on;
        s->wants_own[i] = on && e->flags & SUBSCRIBE_ALLOW_FEEDBACK;
        if (on && e->flags & SUBSCRIBE_SEND_INITIAL && s->settings[i].type != CTRL_CLASS)
            add_control_event(s, i, CONTROL_VALUE | CONTROL_FLAGS);
    } else if (e->type == EVENT_EOS) {
        s->wants_eos = on;
    } else if (e->type == EVENT_SOURCE_CHANGE && !s->encoder && e->id == 0) {
        s->wants_change = on;
    } else {
        return -L_EINVAL;
    }
    if (on)
        return 0;
    int kept = 0;
    for (int k = 0; k < s->events_count; k++) {
        const struct event *event = &s->events[k];
        const int about = event->type == EVENT_CTRL ? find_setting(s, event->id, false) : -1;
        if (about >= 0 ? s->wants_control[about] : event->type == EVENT_EOS ? s->wants_eos : s->wants_change)
            s->events[kept++] = *event;
    }
    s->events_count = kept;
    return 0;
}

// Who has a device open says how important that is; while somebody has it open with a
// higher priority, others change nothing. Of each device, how many have which.
static atomic_int priorities[2][4];
static uint32_t highest_priority(bool encoder) {
    for (uint32_t priority = 3; priority > 0; priority--)
        if (atomic_load(&priorities[encoder][priority]) > 0)
            return priority;
    return 2;
}
static void set_priority(struct session *s, uint32_t priority) { // 0: it goes
    if (s->priority != 0)
        atomic_fetch_sub(&priorities[s->encoder][s->priority], 1);
    if (priority != 0)
        atomic_fetch_add(&priorities[s->encoder][priority], 1);
    s->priority = priority;
}
static bool changes_something(uint32_t command) {
    static const uint32_t those[] = {S_FMT, REQBUFS, STREAMON, STREAMOFF, S_PARM, S_CTRL, S_EXT_CTRLS, S_CROP, S_SELECTION,
            S_PRIORITY, ENCODER_CMD, DECODER_CMD};
    for (int i = 0; i < COUNT(those); i++)
        if (those[i] == command)
            return true;
    return false;
}

static int call(struct session *s, uint32_t command, void *argument) {
    if (changes_something(command) && s->priority < highest_priority(s->encoder))
        return -L_EBUSY;
    switch (command) {
        case QUERYCAP: {
            struct capability *c = argument;
            *c = (struct capability){
                    .version = 6 << 16 | 8 << 8, .device_caps = CAP_M2M_MPLANE | CAP_STREAMING | CAP_EXT_PIX_FORMAT};
            c->capabilities = c->device_caps | CAP_DEVICE_CAPS;
            put_name(c->driver, "ish-codec", sizeof(c->driver));
            put_name(c->card, s->encoder ? "ish video encoder" : "ish video decoder", sizeof(c->card));
            put_name(c->bus_info, s->encoder ? "platform:ish-enc" : "platform:ish-dec", sizeof(c->bus_info));
            return 0;
        }
        case ENUM_FMT:
            return enum_format(s, argument);
        case G_FMT:
        case TRY_FMT:
        case S_FMT: {
            struct format *f = argument;
            struct queue *queue = queue_of(s, f->type);
            if (!queue)
                return -L_EINVAL;
            if (command == S_FMT)
                return set_format(s, queue, f);
            if (command == TRY_FMT)
                adjust(s, queue, f);
            else
                *f = queue->format;
            return 0;
        }
        case REQBUFS:
            return request_buffers(s, argument);
        case QUERYBUF: {
            struct buffer *b = argument;
            struct queue *queue;
            const int err = check_buffer(s, b, &queue);
            if (!err)
                describe(queue, (int) b->index, b);
            return err;
        }
        case QBUF:
            return queue_buffer(s, argument);
        case DQBUF:
            return dequeue_buffer(s, argument);
        case STREAMON:
        case STREAMOFF: {
            struct queue *queue = queue_of(s, *(uint32_t *) argument);
            return !queue ? -L_EINVAL : command == STREAMON ? stream_on(s, queue) : stream_off(s, queue);
        }
        case G_PARM:
        case S_PARM: {
            struct streamparm *p = argument;
            if (!s->encoder)
                return -L_ENOTTY;
            // How fast they come is said of the pictures.
            if (queue_of(s, p->type) != &s->output)
                return -L_EINVAL;
            if (command == S_PARM) {
                const bool is_set = p->numerator && p->denominator && p->denominator / p->numerator <= 1000 &&
                                    p->numerator < 1u << 24 && p->denominator < 1u << 24;
                s->rate = is_set ? p->denominator : 30, s->rate_base = is_set ? p->numerator : 1;
            }
            *p = (struct streamparm){
                    .type = p->type, .capability = CAP_TIMEPERFRAME, .numerator = s->rate_base, .denominator = s->rate};
            return 0;
        }
        case QUERY_EXT_CTRL:
            return query_control(s, argument);
        case QUERYCTRL: {
            struct queryctrl *q = argument;
            struct query_ext_ctrl wide = {.id = q->id};
            const int err = query_control(s, &wide);
            if (err)
                return err;
            *q = (struct queryctrl){.id = wide.id,
                    .type = wide.type,
                    .minimum = (int32_t) wide.minimum,
                    .maximum = (int32_t) wide.maximum,
                    .step = (int32_t) wide.step,
                    .default_value = (int32_t) wide.default_value,
                    .flags = wide.flags};
            memcpy(q->name, wide.name, sizeof(q->name));
            return 0;
        }
        case QUERYMENU:
            return query_menu(s, argument);
        case G_CTRL:
            return get_control(s, ((struct control *) argument)->id, false, &((struct control *) argument)->value);
        case S_CTRL:
            return set_control(s, ((struct control *) argument)->id, &((struct control *) argument)->value, true);
        case G_EXT_CTRLS:
        case S_EXT_CTRLS:
        case TRY_EXT_CTRLS:
            return ext_controls(s, command, argument);
        case ENUM_FRAMESIZES: {
            struct frmsizeenum *e = argument;
            uint32_t formats[3];
            bool is_one = is_coded(s->encoder, e->pixelformat);
            const int count = raw_formats(s, formats);
            for (int i = 0; i < count; i++)
                is_one |= formats[i] == e->pixelformat;
            if (e->index != 0 || !is_one)
                return -L_EINVAL;
            *e = (struct frmsizeenum){.pixelformat = e->pixelformat,
                    .type = FRMSIZE_STEPWISE,
                    .min_width = MIN_SIDE,
                    .max_width = MAX_SIDE,
                    .step_width = 2,
                    .min_height = MIN_SIDE,
                    .max_height = MAX_SIDE,
                    .step_height = 2};
            return 0;
        }
        case G_SELECTION:
        case S_SELECTION:
            return select_rect(s, argument, command == S_SELECTION);
        case CROPCAP:
        case G_CROP:
        case S_CROP:
            return select_older(s, command, argument);
        case G_PRIORITY:
            *(uint32_t *) argument = highest_priority(s->encoder);
            return 0;
        case S_PRIORITY:
            if (*(uint32_t *) argument < 1 || *(uint32_t *) argument > 3)
                return -L_EINVAL;
            set_priority(s, *(uint32_t *) argument);
            return 0;
        case DECODER_CMD:
        case TRY_DECODER_CMD:
        case ENCODER_CMD:
        case TRY_ENCODER_CMD:
            return codec_command(s, command, argument);
        case SUBSCRIBE_EVENT:
            return subscribe(s, argument, true);
        case UNSUBSCRIBE_EVENT:
            return subscribe(s, argument, false);
        case DQEVENT: {
            struct event *e = argument;
            if (s->events_count == 0)
                return -L_ENOENT;
            *e = s->events[0];
            memmove(s->events, s->events + 1, sizeof(struct event) * (size_t) --s->events_count);
            e->pending = (uint32_t) s->events_count;
            return 0;
        }
        default:
            return -L_ENOTTY;
    }
}

int video_session_ioctl(void *session, uint32_t command, void *argument) {
    struct session *s = session;
    pthread_mutex_lock(&s->lock);
    const int result = call(s, command, argument);
    pthread_cond_signal(&s->work);
    pthread_mutex_unlock(&s->lock);
    // Whoever waits for a buffer or an event that will not come now.
    if (result == 0 && (command == STREAMOFF || command == DECODER_CMD || command == ENCODER_CMD))
        s->wake(s->context);
    return result;
}

int video_session_ready(void *session) {
    struct session *s = session;
    pthread_mutex_lock(&s->lock);
    const int ready = ready_locked(s);
    pthread_mutex_unlock(&s->lock);
    return ready;
}

int video_session_map(void *session, uint64_t offset, uint64_t size, void **memory, void (**release)(void *owner), void **owner) {
    struct session *s = session;
    int result = -L_EINVAL;
    pthread_mutex_lock(&s->lock);
    struct queue *queues[2] = {&s->output, &s->capture};
    for (int q = 0; q < 2; q++) {
        for (int i = 0; i < queues[q]->count; i++) {
            struct memory *found = queues[q]->slots[i].memory;
            if (offset_of(queues[q], i) != offset || size > found->size)
                continue;
            atomic_fetch_add(&found->holders, 1);
            *memory = found->bytes, *release = memory_release, *owner = found;
            result = 0;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return result;
}

void *video_session_open(const struct video_codecs *with, int device, void (*wake)(void *context), void *context, int *error) {
    codecs = with;
    struct session *s = calloc(1, sizeof(*s));
    if (!s) {
        *error = -L_ENOMEM;
        return NULL;
    }
    s->encoder = device == 1;
    s->wake = wake, s->context = context;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->work, NULL);
    pthread_cond_init(&s->rest, NULL);
    s->settings = s->encoder ? encoder_settings : decoder_settings;
    s->settings_count = s->encoder ? COUNT(encoder_settings) : COUNT(decoder_settings);
    for (int i = 0; i < s->settings_count; i++)
        s->values[i] = s->settings[i].standard;
    s->until_stop = -1;
    set_priority(s, 2);
    s->rate = 30, s->rate_base = 1;
    s->picture = (struct video_picture){.width = 640, .height = 480, .depth = 8};
    s->output.type = TYPE_OUTPUT, s->capture.type = TYPE_CAPTURE;
    struct format f = {.type = TYPE_OUTPUT, .width = 640, .height = 480, .colorspace = 3};
    set_format(s, &s->output, &f);
    return s;
}

void video_session_close(void *session) {
    struct session *s = session;
    pthread_mutex_lock(&s->lock);
    s->closing = true;
    pthread_cond_signal(&s->work);
    pthread_mutex_unlock(&s->lock);
    if (s->has_thread)
        pthread_join(s->thread, NULL);
    drop_codec(s);
    if (s->has_thread)
        atomic_fetch_sub(&sessions, 1);
    set_priority(s, 0);
    struct queue *queues[2] = {&s->output, &s->capture};
    for (int q = 0; q < 2; q++)
        for (int i = 0; i < queues[q]->count; i++)
            memory_release(queues[q]->slots[i].memory);
    pthread_mutex_destroy(&s->lock);
    pthread_cond_destroy(&s->work);
    pthread_cond_destroy(&s->rest);
    free(s);
}
