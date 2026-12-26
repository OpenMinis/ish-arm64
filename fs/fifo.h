#ifndef FS_FIFO_H
#define FS_FIFO_H
struct fd;
// generic_openat: fd is a realfs descriptor of a FIFO node, opened without
// waiting; make it an end of the pipe standing in for the node, waiting for
// the other side as the open flags say. On failure fd is left as it was.
int fifo_adopt(struct fd *fd, int flags);
// realfs_close of such a descriptor (its host end is closed by the caller)
void fifo_release(struct fd *fd);
#endif
