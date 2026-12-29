#ifndef FS_FAKE_LINKS_H
#define FS_FAKE_LINKS_H
#include "kernel/fs.h"
#include "fs/fake-db.h"

// Hard links for a fakefs on a host folder that has none: Android refuses them
// in an app's data folder.
//
// Only a file that gets a second name is stored another way. Its content moves
// to "links/<inode>", next to "data" and "meta.db", and each of its names in
// "data" becomes a symbolic link of the host's to it. Opening, reading and
// renaming go through that by themselves; a symbolic link the guest makes is a
// plain file, so there is no other kind in "data".

// Called when the root is mounted, before meta.db is opened. Says in
// fs->no_hardlinks whether the host refuses them. ISH_NO_HARDLINKS=1 in the
// environment pretends it does.
void fake_links_probe(struct mount *mount);
// After meta.db was opened: repairs what a crash or a move of the folder left.
int fake_links_init(struct mount *mount);
void fake_links_deinit(struct mount *mount);

// Whether the file is stored in "links".
bool fake_links_has(struct fakefs_db *fs, inode_t inode);
// Gives the file at src the second name dst. Inside a write transaction, before path_link().
int fake_links_link(struct mount *mount, const char *src, const char *dst);
// The host's part of stat() for such a file, link count included. Inside a transaction.
int fake_links_stat(struct mount *mount, inode_t inode, struct statbuf *stat);
unsigned fake_links_count(struct fakefs_db *fs, inode_t inode);
// The last name is gone, and the last descriptor.
void fake_links_remove(struct fakefs_db *fs, inode_t inode);
// If the host path of a descriptor is in "links", the guest path of one of the file's names.
bool fake_links_getpath(struct mount *mount, struct fd *fd, char *buf);

#endif
