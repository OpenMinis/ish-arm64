// Folders of Android that the user picked (content://, the Storage Access
// Framework), as a file system. An app has no path there that it may use: it asks
// another program, by ids that this one gives and that mean nothing to anybody else.
// The app that links the kernel does the asking (DocumentsContract, by JNI) in the
// calls below; this is all that is needed for a file system on top of it.
//
// A file that is open is a real descriptor, so reading, writing and mapping are
// realfs's. The rest is by name, and is what Android can do, no more:
// - no links, no modes, no owners; times as far as the descriptor lets them be set;
// - the system makes "name (1)" of a name that is taken, and says nothing: this
//   takes that back and answers EEXIST;
// - renaming over a file is several steps, in an order that loses neither of the two
//   when one fails;
// - removing a folder would remove what is in it: that is looked at first.
//
// Every question goes to another process, so folders are remembered as they were
// listed, for a while (option "cache=<ms>", 1000 by default). What the guest does
// itself is known at once; androidfs_changed() is for what others do.
#ifndef FS_ANDROIDFS_H
#define FS_ANDROIDFS_H
#include <stdbool.h>
#include <stdint.h>
#include "kernel/fs.h"

struct androidfs_entry {
    const char *id;         // to be given back as it is
    const char *name;
    bool folder, writable;
    int64_t size;
    int64_t mtime;          // ms since 1970
};
typedef void (*androidfs_each_t)(void *arg, const struct androidfs_entry *entry);

// All of these answer 0 or a negative error number of Linux's (_ENOENT: no such
// document), run on the thread of the guest that asks, several at a time, and may
// take long. `host` is what androidfs_mount() was given; `tree` the address that the
// user's choice has. Strings are UTF-8 and only there during the call. `each` is to be
// called before returning, with strings that only have to last until it returns.
struct androidfs_host {
    // What is in a folder.
    int (*list)(void *host, const char *tree, const char *id, androidfs_each_t each, void *arg);
    // One document.
    int (*stat)(void *host, const char *tree, const char *id, androidfs_each_t each, void *arg);
    // A descriptor, which is the caller's then. mode is "r" or "rw", without emptying it.
    int (*open)(void *host, const char *tree, const char *id, const char *mode);
    // These three tell with `each` what it has become: another name than asked for is
    // noticed here.
    int (*create)(void *host, const char *tree, const char *folder, const char *name, bool is_folder, androidfs_each_t each, void *arg);
    int (*rename)(void *host, const char *tree, const char *id, const char *name, androidfs_each_t each, void *arg);
    int (*move)(void *host, const char *tree, const char *id, const char *from, const char *to, androidfs_each_t each, void *arg);
    // With all that is in it.
    int (*remove)(void *host, const char *tree, const char *id);
    // In bytes. May be NULL.
    int (*space)(void *host, const char *tree, uint64_t *total, uint64_t *available);
};

// Mounts the folder `id` of `tree`. Options as of vfat, but for the first: cache=<ms>,
// uid=, gid=, fmask=, dmask= (octal), quiet (changing a mode or an owner is no error).
// The host's calls have to stay until it is umounted.
int androidfs_mount(const struct androidfs_host *calls, void *host, const char *tree, const char *id, const char *point, const char *options, int flags);
// Somebody else has changed what is in this folder (a ContentObserver says so), or in
// any of the tree, if id is NULL. From any thread.
void androidfs_changed(const char *tree, const char *id);

extern const struct fs_ops androidfs;

#endif
