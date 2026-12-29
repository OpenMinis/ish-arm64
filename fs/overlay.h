#ifndef FS_OVERLAY_H
#define FS_OVERLAY_H

struct fs_ops;

// Folders over one another, seen as one (`mount -t overlay`), as in Linux:
//
//   lowerdir=A:B    from the top one down; never changed. A colon, a comma or a backslash in a path has a backslash before it
//   upperdir=C      what is written goes here
//   workdir=D       an empty folder of the same file system, for what is on its way there
//
// Without the last two it is read-only. While it is mounted nobody else may change any of them. (A host mounts it with
// mount_make and mount_add: the paths are looked up as the task's.)
//
// The upper folder is as Linux makes it: a file that was changed is copied up as a whole, and one of a lower folder that is
// gone is a character device 0:0. What else is to be remembered is in one extended attribute of the file (MARKS in
// overlay.c), with which it does what Linux does with index=on, metacopy=on, redirect_dir=on and xino=on:
//
// - A new owner or mode does not copy what is in the file.
// - A folder of a lower one can be renamed.
// - A file keeps its inode number when it is copied up, and all its names (hard links) go on being one file.
// - Whoever has a file open sees what others write to it later, also if it was copied for that.
//
// An upper file system without extended attributes (fs_ops.setxattr) does without: then the content is copied, a folder's
// rename says EXDEV, and a copied file is another one, as with Linux's defaults.
extern const struct fs_ops overlay;

#endif
