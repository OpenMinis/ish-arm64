// The parts of Linux's V4L2 interface that a video codec device needs, as a 64-bit
// program sees them: numbers and layouts only, written down from the interface's
// documentation (https://docs.kernel.org/userspace-api/media/v4l/v4l2.html).
#ifndef FS_V4L2_H
#define FS_V4L2_H

#include <stdint.h>

#ifndef FOURCC
#define FOURCC(a, b, c, d) ((uint32_t) (a) | (uint32_t) (b) << 8 | (uint32_t) (c) << 16 | (uint32_t) (d) << 24)
#endif

enum {
    QUERYCAP = 0x80685600,
    ENUM_FMT = 0xc0405602,
    G_FMT = 0xc0d05604,
    S_FMT = 0xc0d05605,
    TRY_FMT = 0xc0d05640,
    REQBUFS = 0xc0145608,
    QUERYBUF = 0xc0585609,
    QBUF = 0xc058560f,
    DQBUF = 0xc0585611,
    STREAMON = 0x40045612,
    STREAMOFF = 0x40045613,
    G_PARM = 0xc0cc5615,
    S_PARM = 0xc0cc5616,
    G_CTRL = 0xc008561b,
    S_CTRL = 0xc008561c,
    QUERYCTRL = 0xc0445624,
    QUERYMENU = 0xc02c5625,
    QUERY_EXT_CTRL = 0xc0e85667,
    G_EXT_CTRLS = 0xc0205647,
    S_EXT_CTRLS = 0xc0205648,
    TRY_EXT_CTRLS = 0xc0205649,
    ENUM_FRAMESIZES = 0xc02c564a,
    G_SELECTION = 0xc040565e,
    S_SELECTION = 0xc040565f,
    G_PRIORITY = 0x80045643,
    S_PRIORITY = 0x40045644,
    ENCODER_CMD = 0xc028564d,
    TRY_ENCODER_CMD = 0xc028564e,
    DECODER_CMD = 0xc0485660,
    TRY_DECODER_CMD = 0xc0485661,
    DQEVENT = 0x80885659,
    SUBSCRIBE_EVENT = 0x4020565a,
    UNSUBSCRIBE_EVENT = 0x4020565b,
};

// Linux's error numbers, which are not all this system's.
enum {
    L_ENOENT = 2,
    L_EAGAIN = 11,
    L_ENOMEM = 12,
    L_EBUSY = 16,
    L_EINVAL = 22,
    L_ENOTTY = 25,
    L_EPIPE = 32,
    L_ERANGE = 34,
    L_EMFILE = 24,
    L_EACCES = 13
};

// What is compressed goes in one queue, pictures in the other: OUTPUT is what the program gives, CAPTURE what it takes.
enum { TYPE_CAPTURE = 9, TYPE_OUTPUT = 10, TYPE_CAPTURE_SINGLE = 1, TYPE_OUTPUT_SINGLE = 2 };
enum { MEMORY_MMAP = 1, FIELD_ANY = 0, FIELD_NONE = 1 };
enum { READY_READ = 1, READY_PRIORITY = 2, READY_WRITE = 4, READY_ERROR = 8 };

struct capability {
    uint8_t driver[16], card[32], bus_info[32];
    uint32_t version, capabilities, device_caps, reserved[3];
};
enum { CAP_M2M_MPLANE = 0x4000, CAP_EXT_PIX_FORMAT = 0x200000, CAP_STREAMING = 0x4000000, CAP_DEVICE_CAPS = 0x80000000 };

struct fmtdesc {
    uint32_t index, type, flags;
    uint8_t description[32];
    uint32_t pixelformat, mbus_code, reserved[3];
};
enum { FMT_COMPRESSED = 1, FMT_DYN_RESOLUTION = 8 };

struct plane_format {
    uint32_t sizeimage, bytesperline;
    uint16_t reserved[6];
};
struct format {
    uint32_t type, pad;
    uint32_t width, height, pixelformat, field, colorspace;
    struct plane_format plane[8];
    uint8_t num_planes, flags, ycbcr_enc, quantization, xfer_func, reserved[7];
    uint8_t rest[8];
};

struct requestbuffers {
    uint32_t count, type, memory, capabilities;
    uint8_t flags, reserved[3];
};
enum { BUF_CAP_MMAP = 1, BUF_CAP_ORPHANED = 0x10 };

struct plane {
    uint32_t bytesused, length;
    uint64_t offset;
    uint32_t data_offset, reserved[11];
};
struct buffer {
    uint32_t index, type, bytesused, flags, field, pad;
    int64_t seconds, microseconds;
    uint8_t timecode[16];
    uint32_t sequence, memory;
    struct plane *planes;
    uint32_t length, reserved2, request, pad2;
};
enum {
    BUF_MAPPED = 1,
    BUF_QUEUED = 2,
    BUF_DONE = 4,
    BUF_KEYFRAME = 8,
    BUF_PFRAME = 0x10,
    BUF_BFRAME = 0x20,
    BUF_ERROR = 0x40,
    BUF_TIMECODE = 0x100,
    BUF_TIMESTAMP_COPY = 0x4000,
    BUF_LAST = 0x100000,
};

struct streamparm {
    uint32_t type, capability, mode, numerator, denominator, more[46];
};
enum { CAP_TIMEPERFRAME = 0x1000 };

struct control {
    uint32_t id;
    int32_t value;
};
#pragma pack(push, 1)
struct ext_control {
    uint32_t id, size, reserved;
    union {
        int32_t value;
        int64_t value64;
    };
};
#pragma pack(pop)
struct ext_controls {
    uint32_t which, count, error_index;
    int32_t request;
    uint32_t reserved, pad;
    struct ext_control *controls;
};
enum { WHICH_DEFAULT = 0x0f000000, WHICH_REQUEST = 0x0f010000 };
struct queryctrl {
    uint32_t id, type;
    uint8_t name[32];
    int32_t minimum, maximum, step, default_value;
    uint32_t flags, reserved[2];
};
struct query_ext_ctrl {
    uint32_t id, type;
    char name[32];
    int64_t minimum, maximum;
    uint64_t step;
    int64_t default_value;
    uint32_t flags, elem_size, elems, nr_of_dims, dims[4], reserved[32];
};
#pragma pack(push, 1)
struct querymenu {
    uint32_t id, index;
    uint8_t name[32];
    uint32_t reserved;
};
#pragma pack(pop)
enum { CTRL_INTEGER = 1, CTRL_BOOLEAN = 2, CTRL_MENU = 3, CTRL_BUTTON = 4, CTRL_CLASS = 6 };
enum {
    CTRL_READ_ONLY = 4,
    CTRL_WRITE_ONLY = 0x40,
    CTRL_VOLATILE = 0x80,
    CTRL_EXECUTE_ON_WRITE = 0x200,
    CTRL_NEXT_COMPOUND = 0x40000000
};
#define CTRL_NEXT 0x80000000u
enum {
    CID_USER_CLASS = 0x980001,
    CID_MIN_CAPTURE = 0x980927,
    CID_MIN_OUTPUT = 0x980928,
    CID_CODEC_CLASS = 0x990001,
    CID_B_FRAMES = 0x9909ca,
    CID_GOP_SIZE = 0x9909cb,
    CID_BITRATE_MODE = 0x9909ce,
    CID_BITRATE = 0x9909cf,
    CID_BITRATE_PEAK = 0x9909d0,
    CID_FRAME_RC = 0x9909d7,
    CID_HEADER_MODE = 0x9909d8,
    CID_FORCE_KEY = 0x9909e5,
    CID_H264_LEVEL = 0x990a67,
    CID_H264_PROFILE = 0x990a6b,
    CID_HEVC_PROFILE = 0x990b67,
};

struct frmsizeenum {
    uint32_t index, pixelformat, type;
    uint32_t min_width, max_width, step_width, min_height, max_height, step_height, reserved[2];
};
enum { FRMSIZE_STEPWISE = 3 };

struct rect {
    int32_t left, top;
    uint32_t width, height;
};
struct selection {
    uint32_t type, target, flags;
    struct rect r;
    uint32_t reserved[9];
};
enum {
    SEL_CROP = 0,
    SEL_CROP_DEFAULT = 1,
    SEL_CROP_BOUNDS = 2,
    SEL_COMPOSE = 0x100,
    SEL_COMPOSE_DEFAULT = 0x101,
    SEL_COMPOSE_BOUNDS = 0x102,
    SEL_COMPOSE_PADDED = 0x103
};

struct codec_cmd {
    uint32_t cmd, flags;
};
enum { CMD_START = 0, CMD_STOP = 1 };

struct event_subscription {
    uint32_t type, id, flags, reserved[5];
};
struct event {
    uint32_t type, pad;
    union {
        uint32_t changes;
        uint8_t data[64];
    };
    uint32_t pending, sequence;
    int64_t seconds, nanoseconds;
    uint32_t id, reserved[8], pad2;
};
enum { EVENT_ALL = 0, EVENT_EOS = 2, EVENT_CTRL = 3, EVENT_SOURCE_CHANGE = 5, CHANGE_RESOLUTION = 1 };
enum { SUBSCRIBE_SEND_INITIAL = 1, SUBSCRIBE_ALLOW_FEEDBACK = 2 };
// What an event about a control has as its data.
struct event_control {
    uint32_t changes, type;
    union {
        int32_t value;
        int64_t value64;
    };
    uint32_t flags;
    int32_t minimum, maximum, step, default_value;
};
enum { CONTROL_VALUE = 1, CONTROL_FLAGS = 2 };

// The older calls for what of a picture is to be seen.
enum { CROPCAP = 0xc02c563a, G_CROP = 0xc014563b, S_CROP = 0x4014563c };
struct crop {
    uint32_t type;
    struct rect c;
};
struct cropcap {
    uint32_t type;
    struct rect bounds, standard;
    uint32_t numerator, denominator;
};

#define SIZE_OF(command) ((command) >> 16 & 0x3fff)
_Static_assert(sizeof(struct capability) == SIZE_OF(QUERYCAP), "layout");
_Static_assert(sizeof(struct fmtdesc) == SIZE_OF(ENUM_FMT), "layout");
_Static_assert(sizeof(struct format) == SIZE_OF(G_FMT), "layout");
_Static_assert(sizeof(struct requestbuffers) == SIZE_OF(REQBUFS), "layout");
_Static_assert(sizeof(struct buffer) == SIZE_OF(QBUF) && sizeof(struct plane) == 64, "layout");
_Static_assert(sizeof(struct streamparm) == SIZE_OF(G_PARM), "layout");
_Static_assert(sizeof(struct ext_controls) == SIZE_OF(G_EXT_CTRLS) && sizeof(struct ext_control) == 20, "layout");
_Static_assert(
        sizeof(struct queryctrl) == SIZE_OF(QUERYCTRL) && sizeof(struct query_ext_ctrl) == SIZE_OF(QUERY_EXT_CTRL), "layout");
_Static_assert(
        sizeof(struct querymenu) == SIZE_OF(QUERYMENU) && sizeof(struct frmsizeenum) == SIZE_OF(ENUM_FRAMESIZES), "layout");
_Static_assert(sizeof(struct selection) == SIZE_OF(G_SELECTION), "layout");
_Static_assert(sizeof(struct crop) == SIZE_OF(G_CROP) && sizeof(struct cropcap) == SIZE_OF(CROPCAP), "layout");
_Static_assert(sizeof(struct event_control) == 40, "layout");
_Static_assert(
        sizeof(struct event_subscription) == SIZE_OF(SUBSCRIBE_EVENT) && sizeof(struct event) == SIZE_OF(DQEVENT), "layout");

#endif
