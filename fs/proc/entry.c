#include <stdatomic.h>
#include <sys/stat.h>
#include <string.h>
#include "fs/stat.h"
#include "fs/proc.h"
#include "kernel/ns.h"
#include "kernel/task.h"

mode_t_ proc_entry_mode(struct proc_entry *entry) {
    mode_t_ mode = entry->meta->mode;
    if ((mode & S_IFMT) == 0)
        mode |= S_IFREG;
    if ((mode & 0777) == 0) {
        if (S_ISREG(mode))
            mode |= 0444;
        else if (S_ISDIR(mode))
            mode |= 0555;
        else if (S_ISLNK(mode))
            mode |= 0777;
    }
    return mode;
}

// Every entry has a number of its own, for its file in every task's directory.
// Never 0: glibc's readdir() leaves such names out.
uint64_t proc_entry_inode(struct proc_entry *entry) {
    static atomic_int last;
    int inode = atomic_load(&entry->meta->inode);
    if (inode == 0) {
        int next = atomic_fetch_add(&last, 1) + 1;
        if (atomic_compare_exchange_strong(&entry->meta->inode, &inode, next))
            inode = next;
    }
    return inode | (uint64_t) entry->pid << 16 | (uint64_t) entry->fd << 48;
}

int proc_entry_stat(struct proc_entry *entry, struct statbuf *stat) {
    memset(stat, 0, sizeof(*stat));
    stat->mode = proc_entry_mode(entry);

    lock(&pids_lock);
    struct task *task = pid_get_task(entry->pid);

    if (task != NULL) {
        stat->uid = task->uid;
        stat->gid = task->gid;
    } // else the memset above will have initialized memory to zero, which is the root uid/gid
    // as procfs: 1 for a file or link, 2 for a directory (its . and ..),
    // more where Linux counts subdirectories that programs rely on. It was
    // 0, and Chromium's zygote, which checks that /proc/self/task has 3
    // (2 + one thread) before it forks, crashed on its CHECK.
    stat->nlink = 1;
    if (S_ISDIR(stat->mode))
        stat->nlink = entry->meta->nlink ? entry->meta->nlink(task) : 2;

    unlock(&pids_lock);

    stat->inode = proc_entry_inode(entry);
    return 0;
}

void proc_entry_getname(struct proc_entry *entry, char *buf) {
    if (entry->meta->getname)
        entry->meta->getname(entry, buf);
    else if (entry->meta->name)
        strcpy(buf, entry->meta->name);
    else
        assert(!"missing name in proc entry");
}

bool proc_dir_read(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    if (entry->meta->readdir)
        return entry->meta->readdir(entry, index, next_entry);

    if (entry->meta->children) {
        struct proc_children *children = entry->meta->children;
        while (*index < children->count && children->entries[*index].host && ns_current(NS_MNT) != mnt_ns_type.first)
            (*index)++;
        if (*index >= children->count)
            return false;
        next_entry->meta = &children->entries[*index];
        next_entry->pid = entry->pid;
        next_entry->fd = entry->fd;
        (*index)++;
        return true;
    }
    assert(!"read from invalid proc directory");
}

void free_string_array(char **array) {
    for (int i = 0; array[i] != NULL; i++)
        free(array[i]);
    free(array);
}

void proc_entry_cleanup(struct proc_entry *entry) {
    if (entry->name != NULL)
        free(entry->name);
    if (entry->child_names != NULL)
        free_string_array(entry->child_names);
    *entry = (struct proc_entry) {0};
}
