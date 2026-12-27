#ifndef FS_FIFO_H
#define FS_FIFO_H
struct fd;
// What a FIFO of Darwin takes at once, whatever it has in it already: its two
// ends are local sockets with 8 KB (net.local.stream.recvspace) between them.
#define FIFO_WRITE_MAX 4096
// generic_openat: fd is a realfs descriptor of a FIFO node, opened without
// waiting. Counts it in and waits for the other side as the open flags say.
// On failure the caller closes fd, which undoes the rest.
int fifo_open(struct fd *fd, int flags);
// realfs_close of such a descriptor: closes the host's and counts it out.
int fifo_close(struct fd *fd);
// POLL_HUP for a reader whose writers have all gone, POLL_ERR for a writer
// without a reader, 0 otherwise.
int fifo_poll(struct fd *fd);
#endif
