#ifndef FS_PROC_H
#define FS_PROC_H

#include <stdatomic.h>
#include "fs/stat.h"
#include "misc.h"

// Named in proc_dir_entry.nlink below; without this the first mention would
// be inside a parameter list, a type of its own that no caller can pass.
struct task;

struct proc_entry {
    struct proc_dir_entry *meta;
    uint64_t index;
    char **child_names;
    char *name;
    pid_t_ pid;
    sdword_t fd; // typedef might not have been read yet
};

struct proc_data {
    char *data;
    size_t size;
    size_t capacity;
};

struct proc_dir_entry {
    const char *name;
    mode_t_ mode;
    
    // file with dynamic name
    void (*getname)(struct proc_entry *entry, char *buf);

    // file with custom show data function
    int (*show)(struct proc_entry *entry, struct proc_data *data);
    
    // file with a custom write function
    int (*update)(struct proc_entry *entry, struct proc_data *data);
    
    // file with custom pread functionality
    ssize_t (*pread)(struct proc_entry *entry, struct proc_data *data, off_t off);
    
    // file with custom pwrite functionality
    ssize_t (*pwrite)(struct proc_entry *entry, struct proc_data *data, off_t off);

    // symlink
    int (*readlink)(struct proc_entry *entry, char *buf);
    
    // remove
    int (*unlink)(struct proc_entry *entry);

    // directory with static list. A table belongs to one directory: its
    // entries have one parent, below. Two directories with the same files
    // need a table each, or the second one looked into is an assertion
    // failure in proc_lookup, which ends all of ish.
    struct proc_children *children;

    // directory with dynamic contents
    bool (*readdir)(struct proc_entry *entry, uint64_t *index, struct proc_entry *next_entry);

    // The entry called name, in a directory whose readdir does not list all
    // there are. Tried before readdir.
    bool (*lookup)(const char *name, struct proc_entry *next_entry);

    // st_nlink of a directory, if not 2; called with pids_lock held and the
    // entry's task (NULL if it is gone)
    unsigned (*nlink)(struct task *task);

    // It shows what is inside of a process: only for who may_look_into() that.
    bool inside;
    // Only who has opened it writes to it: a program with more rights may be
    // given it, for something else.
    bool by_opener;
    // A switch or a path of the host's: nothing for a container, that is, for who
    // has a mount namespace of its own.
    bool host;

    struct proc_dir_entry *parent;
    atomic_int inode;   // given out by proc_entry_inode
};

struct proc_children {
    size_t count;
    struct proc_dir_entry entries[];
};

#define PROC_CHILDREN(...) { .count = sizeof((struct proc_dir_entry[])__VA_ARGS__) / sizeof(struct proc_dir_entry), .entries = __VA_ARGS__ }

extern struct proc_dir_entry proc_root;

// The pid namespace of the /proc that this thread looks at: the one it was
// mounted in. An entry has the number in the first namespace, its name and what
// it says that in this one.
struct pid_ns;
extern __thread struct pid_ns *proc_ns;
dword_t proc_nr(dword_t id);
extern struct proc_dir_entry sys_root;
// fs/proc/video.c
bool sys_video_devices_readdir(struct proc_entry *entry, uint64_t *index, struct proc_entry *next);
bool sys_video_class_readdir(struct proc_entry *entry, uint64_t *index, struct proc_entry *next);
bool sys_video_numbers_readdir(struct proc_entry *entry, uint64_t *index, struct proc_entry *next);
extern struct proc_dir_entry proc_pid;
extern struct proc_children proc_ish_children;

mode_t_ proc_entry_mode(struct proc_entry *entry);
void proc_entry_getname(struct proc_entry *entry, char *buf);
uint64_t proc_entry_inode(struct proc_entry *entry);
int proc_entry_stat(struct proc_entry *entry, struct statbuf *stat);
void proc_entry_cleanup(struct proc_entry *entry);

void free_string_array(char **array);

// /proc/<pid>/mountinfo (fs/proc/root.c)
int proc_show_mountinfo(struct proc_entry *entry, struct proc_data *buf);
int proc_show_mounts(struct proc_entry *entry, struct proc_data *buf);

bool proc_dir_read(struct proc_entry *entry, uint64_t *index, struct proc_entry *next_entry);

void proc_buf_append(struct proc_data *buf, const void *data, size_t size);
void proc_printf(struct proc_data *buf, const char *format, ...);

#endif
