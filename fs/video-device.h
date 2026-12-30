// Between the two halves of the video devices: fs/video.c, which knows the kernel, and
// fs/video-device.c, which knows V4L2. An error is a negative number of Linux's.
#ifndef FS_VIDEO_DEVICE_H
#define FS_VIDEO_DEVICE_H

#include <stdint.h>

struct video_codecs;

// `wake` is called, by any thread that holds no lock, whenever another answer of ready(),
// or of a call that had nothing to give, may be due. NULL: not, and why.
void *video_session_open(const struct video_codecs *codecs, int device, void (*wake)(void *context), void *context, int *error);
// No `wake` comes after it.
void video_session_close(void *session);
// One ioctl with Linux's number and structure, the pointers inside to memory of this
// process. Never waits: EAGAIN (VIDIOC_DQBUF) and ENOENT (VIDIOC_DQEVENT) when there is
// nothing yet.
int video_session_ioctl(void *session, uint32_t command, void *argument);
// Which of poll()'s events there are.
int video_session_ready(void *session);
// The memory of the buffer at `offset`, which VIDIOC_QUERYBUF told; it stays until
// `release(owner)`, also after the session has ended.
int video_session_map(void *session, uint64_t offset, uint64_t size, void **memory, void (**release)(void *owner), void **owner);

#endif
