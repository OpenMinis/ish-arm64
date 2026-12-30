// A codec for tests of the video devices (fs/video.h), without any library: its
// "streams" are pictures as they are, behind a head that says their size. It works as
// real ones do otherwise: it keeps a few pictures before it gives the first, it is
// not done at once, and it knows a stream only after its first packet.
//   ISH_TEST_VIDEO=1
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "fs/video.h"

#define KEPT 3
struct head { uint32_t magic, width, height, key; };
struct one { uint8_t *data; size_t size; uint64_t number, ready; bool key; struct one *next; };
struct toy {
    bool encoder, finished;
    struct video_encoder_setup setup;
    struct one *first, *last, *now;
    int count, since_key;
    struct video_picture picture;
};

static uint64_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
static const uint32_t *toy_coded(bool encoder) {
    static const uint32_t in[] = {PIX_H264, PIX_VP9, 0}, out[] = {PIX_H264, 0};
    return encoder ? out : in;
}
static void *toy_decoder(uint32_t coded) {
    (void) coded;
    return calloc(1, sizeof(struct toy));
}
static void *toy_encoder(const struct video_encoder_setup *setup) {
    struct toy *toy = calloc(1, sizeof(*toy));
    toy->encoder = true;
    toy->setup = *setup;
    toy->picture = setup->picture;
    return toy;
}
static void free_one(struct one *one) {
    if (one != NULL)
        free(one->data);
    free(one);
}
static void toy_flush(void *codec) {
    struct toy *toy = codec;
    for (struct one *one = toy->first, *next; one != NULL; one = next)
        next = one->next, free_one(one);
    free_one(toy->now);
    toy->first = toy->last = toy->now = NULL;
    toy->count = 0;
}
static void toy_close(void *codec) {
    toy_flush(codec);
    free(codec);
}
static void put(struct toy *toy, uint8_t *data, size_t size, uint64_t number, bool key) {
    struct one *one = calloc(1, sizeof(*one));
    *one = (struct one) {.data = data, .size = size, .number = number, .ready = now_ms() + 3, .key = key};
    *(toy->last != NULL ? &toy->last->next : &toy->first) = one;
    toy->last = one;
    toy->count++;
}
static bool toy_decode(void *codec, const void *data, size_t size, uint64_t number) {
    struct toy *toy = codec;
    struct head head;
    if (size < sizeof(head))
        return false;
    memcpy(&head, data, sizeof(head));
    if (head.magic != 0x31594f54 || size != sizeof(head) + (size_t) head.width * head.height * 3 / 2)
        return false;
    uint8_t *copy = malloc(size);
    memcpy(copy, data, size);
    toy->picture = (struct video_picture) {.width = head.width, .height = head.height, .depth = 8, .colorspace = 3};
    put(toy, copy, size, number, head.key);
    return true;
}
// NV12 in the stream, whatever the program has.
static bool toy_encode(void *codec, const void *memory, struct video_layout layout, uint64_t number, bool key) {
    struct toy *toy = codec;
    const int width = toy->picture.width, height = toy->picture.height;
    key = key || toy->since_key == 0;
    toy->since_key = toy->setup.gop > 0 ? (key ? 1 : toy->since_key + 1) % toy->setup.gop : 0;
    size_t size = sizeof(struct head) + (size_t) width * height * 3 / 2;
    uint8_t *packet = malloc(size), *to = packet + sizeof(struct head);
    memcpy(packet, &(struct head) {0x31594f54, width, height, key}, sizeof(struct head));
    const uint8_t *from = memory, *small = from + (size_t) layout.stride * layout.lines;
    for (int y = 0; y < height; y++, to += width)
        memcpy(to, from + (size_t) y * layout.stride, width);
    for (int y = 0; y < height / 2; y++, to += width) {
        const uint8_t *u = small + (size_t) y * layout.stride / 2, *v = u + (size_t) layout.stride / 2 * (layout.lines / 2);
        if (layout.pixels == PIX_NV12)
            memcpy(to, small + (size_t) y * layout.stride, width);
        else
            for (int x = 0; x < width / 2; x++)
                to[2 * x] = u[x], to[2 * x + 1] = v[x];
    }
    put(toy, packet, size, number, key);
    return true;
}
static void toy_finish(void *codec) {
    ((struct toy *) codec)->finished = true;
}
static enum codec_next toy_next(void *codec, uint64_t *number, uint32_t *kind) {
    struct toy *toy = codec;
    free_one(toy->now);
    toy->now = NULL;
    if (toy->first == NULL)
        return toy->finished ? CODEC_ENDED : CODEC_WAITS;
    if ((toy->count <= KEPT && !toy->finished) || toy->first->ready > now_ms())
        return CODEC_WAITS;
    toy->now = toy->first;
    toy->first = toy->now->next;
    if (toy->first == NULL)
        toy->last = NULL;
    toy->count--;
    *number = toy->now->number;
    *kind = toy->now->key ? VIDEO_KEYFRAME : VIDEO_PFRAME;
    return CODEC_HAS;
}
static bool toy_is_busy(void *codec) {
    struct toy *toy = codec;
    return toy->first != NULL && (toy->count > KEPT || toy->finished);
}
static bool toy_stream(void *codec, struct video_picture *picture) {
    *picture = ((struct toy *) codec)->picture;
    return picture->width != 0;
}
static struct video_picture toy_picture(void *codec) {
    struct head head;
    memcpy(&head, ((struct toy *) codec)->now->data, sizeof(head));
    return (struct video_picture) {.width = head.width, .height = head.height, .depth = 8, .colorspace = 3};
}
static void toy_copy(void *codec, void *memory, struct video_layout layout) {
    struct toy *toy = codec;
    struct head head;
    memcpy(&head, toy->now->data, sizeof(head));
    const uint8_t *from = toy->now->data + sizeof(head);
    uint8_t *to = memory, *small = to + (size_t) layout.stride * layout.lines;
    for (unsigned y = 0; y < head.height; y++, from += head.width)
        memcpy(to + (size_t) y * layout.stride, from, head.width);
    for (unsigned y = 0; y < head.height / 2; y++, from += head.width) {
        uint8_t *u = small + (size_t) y * layout.stride / 2, *v = u + (size_t) layout.stride / 2 * (layout.lines / 2);
        if (layout.pixels == PIX_NV12)
            memcpy(small + (size_t) y * layout.stride, from, head.width);
        else
            for (unsigned x = 0; x < head.width / 2; x++)
                u[x] = from[2 * x], v[x] = from[2 * x + 1];
    }
}
static const void *toy_packet(void *codec, size_t *size) {
    struct toy *toy = codec;
    *size = toy->now->size;
    return toy->now->data;
}

void test_video_install(void) {
    static const struct video_codecs codecs = {
        .coded = toy_coded, .open_decoder = toy_decoder, .open_encoder = toy_encoder, .close = toy_close, .flush = toy_flush,
        .decode = toy_decode, .encode = toy_encode, .finish = toy_finish, .next = toy_next, .is_busy = toy_is_busy,
        .stream = toy_stream, .picture = toy_picture, .copy_picture = toy_copy, .packet = toy_packet,
    };
    video_set_codecs(&codecs);
}
