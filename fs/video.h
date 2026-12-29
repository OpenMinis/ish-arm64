// /dev/video0 and /dev/video1: a decoder and an encoder for video, with Linux's V4L2
// interface for such devices, as FFmpeg (h264_v4l2m2m and the like), GStreamer and
// Chromium use it. ish has no codec: the host gives one, which may be the hardware's.
// Without one the devices are not there (ENXIO), as on a Linux without the driver.
//
// Who may use them says the device node, as on Linux: a container has them if its
// /dev has.
#ifndef FS_VIDEO_H
#define FS_VIDEO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef FOURCC
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#endif
// V4L2's names of what is compressed,
#define PIX_H264 FOURCC('H', '2', '6', '4')
#define PIX_HEVC FOURCC('H', 'E', 'V', 'C')
#define PIX_VP8 FOURCC('V', 'P', '8', '0')
#define PIX_VP9 FOURCC('V', 'P', '9', '0')
#define PIX_AV1 FOURCC('A', 'V', '0', '1')
#define PIX_MPEG2 FOURCC('M', 'P', 'G', '2')
#define PIX_MPEG4 FOURCC('M', 'P', 'G', '4')
// and of pictures.
#define PIX_NV12 FOURCC('N', 'V', '1', '2')
#define PIX_YUV420 FOURCC('Y', 'U', '1', '2')
#define PIX_P010 FOURCC('P', '0', '1', '0')

// How pictures are laid out in a buffer: the planes one after the other, `stride` bytes a
// line (half of it for each of the two small planes of YUV420), `lines` lines of luma.
struct video_layout {
    uint32_t pixels;
    int stride, lines;
};

// The pictures of a stream. The last four are V4L2's numbers, 0 where the stream does not
// say.
struct video_picture {
    int width, height, depth;
    uint8_t colorspace, ycbcr_enc, quantization, xfer_func;
};

struct video_encoder_setup {
    uint32_t coded;
    struct video_picture picture;
    int rate, rate_base; // frames in a second: rate / rate_base
    int64_t bitrate, peak;
    bool constant;
    int gop, b_frames, profile, level; // the last two are V4L2's menu numbers, -1 for any
};

// codec_next(): what is at hand, V4L2's flags of a buffer
#define VIDEO_KEYFRAME 0x8
#define VIDEO_PFRAME 0x10
#define VIDEO_BFRAME 0x20

enum codec_next { CODEC_WAITS, CODEC_HAS, CODEC_ENDED };

// What the host does. One thread at a time uses a codec; several codecs may be at work at
// once.
struct video_codecs {
    // Which there are, in the order they are listed; 0 behind the last. The same each time.
    const uint32_t *(*coded)(bool encoder);

    // NULL: it cannot be.
    void *(*open_decoder)(uint32_t coded);
    void *(*open_encoder)(const struct video_encoder_setup *setup);
    void (*close)(void *codec);
    // Forgets all it was given: the stream goes on somewhere else.
    void (*flush)(void *codec);

    // Numbers go up by one, and come back with what was made of what was given with them.
    // A decoder gets whole pictures. False: that was broken.
    bool (*decode)(void *codec, const void *data, size_t size, uint64_t number);
    bool (*encode)(void *codec, const void *memory, struct video_layout layout, uint64_t number, bool key);
    // No more comes: next() gives the rest.
    void (*finish)(void *codec);

    // The next picture or packet, which stays until the next call. `kind` is one of the
    // VIDEO_* above.
    enum codec_next (*next)(void *codec, uint64_t *number, uint32_t *kind);
    // It said that it waits, but works on what it has, and does not tell when that is done:
    // it is to be asked again.
    bool (*is_busy)(void *codec);

    // The stream's pictures as far as is known; false: nothing yet.
    bool (*stream)(void *codec, struct video_picture *picture);
    // Of the one at hand.
    struct video_picture (*picture)(void *codec);
    void (*copy_picture)(void *codec, void *memory, struct video_layout layout);
    const void *(*packet)(void *codec, size_t *size);
};

// Once, before a guest runs.
void video_set_codecs(const struct video_codecs *codecs);
bool video_has_codecs(void);

// The device nodes: character devices with this major number.
#define VIDEO_MAJOR 81
#define DEV_VIDEO_DECODER_MINOR 0
#define DEV_VIDEO_ENCODER_MINOR 1

struct dev_ops;
extern struct dev_ops video_dev;

#endif
