#ifndef FS_PIPENODE_H
#define FS_PIPENODE_H

struct fd;
struct fd_ops;

// A pipe with a name (mkfifo) in a file system that only keeps the name and its S_IFIFO. What is written is in the kernel's
// memory, with the inode, from the first descriptor that opens it until the last one is closed. The host needs no such files,
// so it works on every host. A named pipe of the host's own is fs/fifo.h's.
struct pipe_node;

// Makes `fd`, which has its inode, an end of the pipe, with the guest's flags. Waits for somebody to open the other end,
// unless O_NONBLOCK: then one that writes gets _ENXIO without a reader.
int pipe_node_open(struct fd *fd, int flags);
// Once nobody has it open.
void pipe_node_free(struct pipe_node *node);

#endif
