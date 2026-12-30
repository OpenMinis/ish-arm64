// Host code shared by every POSIX host (XNU, Linux).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include "platform/platform.h"

bool platform_dir_supports_hardlinks(int dirfd) {
    static unsigned probe_seq;
    char name[64], link_name[64];
    int fd = -1;
    for (int attempt = 0; attempt < 16 && fd < 0; attempt++) {
        unsigned seq = __atomic_add_fetch(&probe_seq, 1, __ATOMIC_RELAXED);
        snprintf(name, sizeof(name), ".ish-link-probe-%ld-%u", (long) getpid(), seq);
        snprintf(link_name, sizeof(link_name), "%s-link", name);
        fd = openat(dirfd, name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST)
            return false;
    }
    if (fd < 0)
        return false;
    close(fd);
    bool ok = linkat(dirfd, name, dirfd, link_name, 0) == 0;
    int saved_errno = errno;
    if (ok)
        unlinkat(dirfd, link_name, 0);
    unlinkat(dirfd, name, 0);
    errno = ok ? 0 : saved_errno;
    return ok;
}
