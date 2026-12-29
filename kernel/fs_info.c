#include <string.h>
#include "kernel/fs.h"
#include "fs/fd.h"

struct fs_info *fs_info_new() {
    struct fs_info *fs = malloc(sizeof(struct fs_info));
    if (fs == NULL)
        return NULL;
    fs->refcount = 1;
    fs->umask = 0;
    fs->pwd = fs->root = NULL;
    fs->chrooted = false;
    lock_init(&fs->lock);
    return fs;
}

struct fd *fs_pwd(struct fs_info *fs) {
    lock(&fs->lock);
    struct fd *pwd = fd_retain(fs->pwd);
    unlock(&fs->lock);
    return pwd;
}

struct fs_info *fs_info_copy(struct fs_info *fs) {
    struct fs_info *new_fs = fs_info_new();
    lock(&fs->lock);
    new_fs->umask = fs->umask;
    new_fs->chrooted = fs->chrooted;
    new_fs->pwd = fd_retain(fs->pwd);
    new_fs->root = fd_retain(fs->root);
    unlock(&fs->lock);
    return new_fs;
}

int fs_root_path(struct fs_info *fs, char *buf) {
    lock(&fs->lock);
    struct fd *root = fs->chrooted ? fd_retain(fs->root) : NULL;
    unlock(&fs->lock);
    if (root == NULL) {
        strcpy(buf, "/");
        return 0;
    }
    int err = generic_getpath(root, buf);
    fd_close(root);
    return err;
}

void fs_info_release(struct fs_info *fs) {
    if (--fs->refcount == 0) {
        fd_close(fs->pwd);
        fd_close(fs->root);
        free(fs);
    }
}
