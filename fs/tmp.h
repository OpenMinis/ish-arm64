#ifndef FS_TMP_H
#define FS_TMP_H

// The folder of the host's in which tmpfs keeps what is in its files. NULL: the
// host's temporary one. iOS empties that while an app is running, if it needs the
// room, so an app there names one of its own, before anything is mounted.
extern const char *tmpfs_folder;

#endif
