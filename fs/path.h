#ifndef PATH_H
#define PATH_H
#include <stdbool.h>
#include <stdint.h>
struct fd;

#define AT_PWD (struct fd *) -2

#define N_SYMLINK_FOLLOW 1
#define N_SYMLINK_NOFOLLOW 2
#define N_PARENT_DIR_WRITE 4

// Normalizes the path specified and writes the result into the out buffer.
//
// Normalization means:
//  - prepending the current or root directory
//  - converting multiple slashes into one
//  - resolving . and ..
//  - resolving symlinks, skipping the last path component if the follow_links
//    argument is true
// The result will always begin with a slash or be empty.
//
// If the normalized path plus the null terminator would be longer than
// MAX_PATH, _ENAMETOOLONG is returned. The out buffer is expected to be at
// least MAX_PATH in size.
//
// at is the file descriptor to use as a base to interpret relative paths. If
// at is AT_PWD, uses current->pwd (with appropriate locking).
// What a path from the real root is for who is in a chroot; one that is not in
// it stays as it is.
void path_from_root(char *path);
int path_normalize(struct fd *at, const char *path, char *out, int flags);
bool path_is_normalized(const char *path);

// [T-ish-pathcache-global] Drop every cached normalization. Call after any
// namespace mutation that can change what a path resolves to; cheap (one
// atomic increment), entries are rejected lazily.
void path_cache_invalidate(void);
// [T-ish-cpu-top] Cumulative counters: {hits, miss_slot, miss_gen, miss_ttl, miss_flags, invalidations}.
void path_cache_stats(uint64_t out[6]);
void dentry_cache_stats(uint64_t out[2]);

// Helper function for iterating through a normalized path.
//
// The *path pointer is advanced to point to the next /, and the next path
// component is copied to component. component must point to a buffer large
// enough to hold a string of MAX_NAME characters.
//
// If the next path component was successfully copied, returns true; otherwise
// returns false. If an error occurred, *err is set to the error code.
// Otherwise, the end of the path has been reached.
bool path_next_component(const char **path, char *component, int *err);

#endif
