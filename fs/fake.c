#include <stdarg.h>
#include "util/verbosetrace.h"
#include <stdio.h>
#include <limits.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sqlite3.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#if defined(__APPLE__)
#  include <os/lock.h>
#  include <dispatch/dispatch.h>
#  include <mach/mach_time.h>
#  include <Block.h>
#endif
#include "util/signpost.h"

#include "debug.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "kernel/signal.h"
#include <assert.h>
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/inode.h"
#include "fs/real.h"
#include "platform/platform.h"
#define ISH_INTERNAL
#include "fs/fake.h"
#include "util/strl.h"

// Linux names the stat times st_atim/st_mtim/st_ctim and has no F_GETPATH.
#if defined(__linux__)
#define st_atimespec st_atim
#define st_mtimespec st_mtim
#define st_ctimespec st_ctim
#endif
static int fd_host_path(int fd, char *buf) {
#if defined(__linux__)
    char proc_fd[32];
    snprintf(proc_fd, sizeof proc_fd, "/proc/self/fd/%d", fd);
    ssize_t size = readlink(proc_fd, buf, PATH_MAX - 1);
    if (size < 0)
        return -1;
    buf[size] = '\0';
    return 0;
#else
    return fcntl(fd, F_GETPATH, buf);
#endif
}
#include "fs/fake-links.h"

// TODO document database

/* ===== Bind Mount Support =====
 * Allows redirecting fakefs paths to external host directories via symlinks.
 * Files under bind-mounted paths get auto-created meta.db entries on access.
 * This avoids the need to copy files into the fakefs data/ directory. */

#define FAKEFS_MAX_BIND_MOUNTS 32

/* Compute a relative symlink target from link_dir to abs_target.
 * link_dir is the absolute path of the directory containing the symlink.
 * abs_target is the absolute path the symlink should point to.
 * Result is written to out (must be PATH_MAX). Returns 0 on success, -1 when
 * the result does not fit. */
static int compute_relative_path(const char *link_dir, const char *abs_target,
                                  char *out, size_t out_size) {
    /* Find common prefix (up to the last shared '/') */
    size_t common = 0;
    size_t last_slash = 0;
    for (size_t i = 0; link_dir[i] && abs_target[i]; i++) {
        if (link_dir[i] != abs_target[i])
            break;
        common = i + 1;
        if (link_dir[i] == '/')
            last_slash = common;
    }
    /* If both ended at common, check for trailing slash boundary */
    if (link_dir[common] == '\0' && abs_target[common] == '/') {
        last_slash = common;
    } else if (abs_target[common] == '\0' && link_dir[common] == '/') {
        last_slash = common;
    } else {
        common = last_slash;
    }

    /* Count remaining '/' in link_dir after common prefix => number of "../" */
    int ups = 0;
    for (const char *p = link_dir + common; *p; p++) {
        if (*p == '/')
            ups++;
    }
    /* If link_dir doesn't end with '/', the last component is the dir name */
    size_t ld_len = strlen(link_dir);
    if (ld_len > 0 && link_dir[ld_len - 1] != '/')
        ups++;

    out[0] = '\0';
    // [T-ish-bind-path-overflow] strlcat reports the length it wanted; a
    // result that did not fit is an error, not a shorter target.
    size_t want = 0;
    for (int i = 0; i < ups; i++) {
        if (i == 0)
            want = strlcpy(out, "..", out_size);
        else
            want = strlcat(out, "/..", out_size);
        if (want >= out_size)
            return -1;
    }

    /* Append the remainder of abs_target after common prefix */
    const char *suffix = abs_target + common;
    if (*suffix == '/') suffix++; /* skip leading slash */
    if (*suffix) {
        if (ups > 0 && strlcat(out, "/", out_size) >= out_size)
            return -1;
        if (strlcat(out, suffix, out_size) >= out_size)
            return -1;
    }

    if (out[0] == '\0') {
        strlcpy(out, ".", out_size);
    }

    return 0;
}

struct fakefs_bind_mount {
    char path[PATH_MAX];      /* Linux path prefix, e.g. "/var/minis/offloads" */
    char host_path[PATH_MAX]; /* Resolved host path the symlink points to */
    int  path_len;
    int  host_path_len;
    bool active;
    bool read_only;           /* Reject write syscalls with EROFS at fakefs layer. */
};

static struct fakefs_bind_mount g_bind_mounts[FAKEFS_MAX_BIND_MOUNTS];

/* fakefs_bind_mount's step-by-step trace, for debugging binds: off unless
 * ISH_BIND_DEBUG is set. Failures are always reported. */
static bool bind_debug(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("ISH_BIND_DEBUG") != NULL;
    return on;
}
#define BIND_LOG(...) do { if (bind_debug()) fprintf(stderr, __VA_ARGS__); } while (0)

/* [FIX-261119-LP-W] Every host path here is built in char[PATH_MAX]; on
 * Windows that was 260 (see compat.h) and paths were cut. Elsewhere the
 * system's own PATH_MAX (1024 on Darwin) is the host's limit anyway; there
 * and here, a path that does not fit is refused (fits_snprintf). */
#ifdef _WIN32
_Static_assert(PATH_MAX >= 4096, "fakefs host path buffers need PATH_MAX >= 4096");
#endif

/* [FIX-261119-LP-W] snprintf that says whether it fit. A path that does not
 * fit is never used cut: a cut host path names another file. */
static bool fits_snprintf(char *out, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static bool fits_snprintf(char *out, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, size, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t) n >= size) {
        if (size > 0)
            out[0] = '\0';
        return false;
    }
    return true;
}
struct mount *g_fakefs_mount = NULL;

/* Optional host-provided override hooks for guest↔host path translation.
 * NULL unless host registers via fakefs_set_path_*_hook(). Defined here
 * (before resolve_path() / bind_mount_translate_path() so both directions
 * can consult them). */
static _Atomic(fakefs_path_translate_hook_t) g_path_translate_hook;   // NULL (static zero; glibc's NULL is no constant for an _Atomic initializer)
static _Atomic(fakefs_path_reverse_hook_t) g_path_reverse_hook;   // NULL (static zero; glibc's NULL is no constant for an _Atomic initializer)

void fakefs_set_path_translate_hook(fakefs_path_translate_hook_t hook) {
    atomic_store_explicit(&g_path_translate_hook, hook, memory_order_release);
}

void fakefs_set_path_reverse_hook(fakefs_path_reverse_hook_t hook) {
    atomic_store_explicit(&g_path_reverse_hook, hook, memory_order_release);
}

/* [FIX-261119-W2] Host paths compare as the host's file system does: on
 * Windows NTFS names are case-insensitive (the paths here all come from
 * px_realpath / F_GETPATH, so they already use '/' and the same drive and
 * UNC forms). One helper for every host-path comparison in this file - the
 * rootfs guard, the reverse mapping and bind_link_matches - so they can
 * never disagree. ASCII case only: px_realpath returns the on-disk case,
 * which is what makes the two sides the same string in practice. */
static int host_path_ncmp(const char *a, const char *b, size_t n) {
#ifdef _WIN32
    return _strnicmp(a, b, n);
#else
    return strncmp(a, b, n);
#endif
}

static bool host_path_eq(const char *a, const char *b) {
    size_t n = strlen(a);
    return n == strlen(b) && host_path_ncmp(a, b, n) == 0;
}

/* Absolute host path of the fakefs `data/` directory, registered by the
 * host via fakefs_set_rootfs_data_path() at boot. Used to detect
 * "self-containing" bind mounts in fakefs_bind_mount_resolve_path() —
 * a mount whose host_path is an ancestor of g_rootfs_data_path would
 * cause every rootfs-internal fd to be reverse-mapped under that mount,
 * which is never what the caller wants. Empty string means "no rootfs
 * path registered" (suppression is disabled). */
static char g_rootfs_data_path[PATH_MAX] = {0};
static int g_rootfs_data_path_len = 0;

void fakefs_set_rootfs_data_path(const char *abs_host_path) {
    if (abs_host_path == NULL || abs_host_path[0] == '\0') {
        g_rootfs_data_path[0] = '\0';
        g_rootfs_data_path_len = 0;
        fprintf(stderr, "fakefs: rootfs_data_path cleared\n");
        return;
    }
    /* Strip any trailing slash so prefix arithmetic below works uniformly:
     * the ancestor check compares host_path[hlen] against '/' to enforce
     * a path-component boundary, which fails if g_rootfs_data_path itself
     * ends in '/' (it generally won't, but be defensive). */
    size_t n = strlen(abs_host_path);
    while (n > 1 && abs_host_path[n - 1] == '/') n--;
    if (n + 1 > sizeof(g_rootfs_data_path)) {
        fprintf(stderr,
                "fakefs: rootfs_data_path too long (%zu chars, max %zu) — ignored\n",
                n, sizeof(g_rootfs_data_path) - 1);
        return;
    }
    memcpy(g_rootfs_data_path, abs_host_path, n);
    g_rootfs_data_path[n] = '\0';
#ifdef _WIN32
    /* [FIX-261119-W2] A caller may pass C:\... ; the paths compared with
     * it use '/'. */
    for (char *p = g_rootfs_data_path; *p; p++)
        if (*p == '\\')
            *p = '/';
#endif
    g_rootfs_data_path_len = (int)n;
    /* [FIX-261119-W2] ish.exe registers it on every start now (xX_main_Xx.h);
     * an unconditional line would open every terminal and command output. */
    BIND_LOG("fakefs: rootfs_data_path registered \"%s\" (len=%d)\n",
             g_rootfs_data_path, g_rootfs_data_path_len);
}

/* True if `host_path` is an ancestor of (or equal to) the registered
 * fakefs data directory. Returns false when no rootfs path is
 * registered, so the guard is a no-op until the host opts in. */
static bool fakefs_host_path_contains_rootfs(const char *host_path, int host_path_len) {
    if (g_rootfs_data_path_len == 0)
        return false;
    if (host_path_len > g_rootfs_data_path_len)
        return false;
    if (host_path_ncmp(host_path, g_rootfs_data_path, host_path_len) != 0)
        return false;
    /* Either exact match, or g_rootfs_data_path has a '/' immediately
     * after the host_path prefix (proper ancestor). Anything else is a
     * sibling-prefix false positive (e.g. /Users/x vs /Users/xyz). */
    char next = g_rootfs_data_path[host_path_len];
    return next == '/' || next == '\0';
}

/* [T-ish-bind-path-overflow] A guest path under a bind mount becomes
 * "<mount's host folder><rest of the guest path>" in a PATH_MAX buffer. The
 * guest may use paths up to MAX_PATH (4096); a host path stops at PATH_MAX
 * (1024 on Darwin). The join used to be a bare snprintf: a result that did
 * not fit was cut off and used anyway, so a write to .../dir/victimEXTRA
 * whose host path was five characters too long went to .../dir/victim -
 * reported as a success, over whatever file had that name.
 *
 * A join that does not fit now yields this path instead. Its one component
 * is longer than NAME_MAX, so every host call made with it - open, stat,
 * mkdir, unlink, rename, chmod, truncate, opendir - fails in the host
 * kernel with ENAMETOOLONG before it can touch anything, which errno_map
 * hands to the guest as is. The translate functions keep returning true for
 * such a path: "false" means "not under a mount" to their callers, which
 * would send the operation on to the rootfs. No call site changes, and no
 * work is added where a path fits: one comparison of snprintf's result. */
#define BIND_PATH_TOO_LONG_HEAD "/ish-path-too-long-"
#define BIND_PATH_TOO_LONG_LEN (NAME_MAX + 2 + sizeof(BIND_PATH_TOO_LONG_HEAD))

static void bind_mount_path_too_long(char *out, size_t out_size) {
    if (out_size == 0)
        return;
    if (out_size <= BIND_PATH_TOO_LONG_LEN) {
        // No room for the marker either. An empty path fails every host
        // call too (ENOENT); no caller passes a buffer this small.
        out[0] = '\0';
        return;
    }
    size_t head = sizeof(BIND_PATH_TOO_LONG_HEAD) - 1;
    memcpy(out, BIND_PATH_TOO_LONG_HEAD, head);
    memset(out + head, 'x', BIND_PATH_TOO_LONG_LEN - 1 - head);
    out[BIND_PATH_TOO_LONG_LEN - 1] = '\0';
}

/* True for the marker above, and for the one a translate hook hands back
 * for a routed path that does not fit (the app's hook and the CLI's test
 * hook write "/" and a name longer than NAME_MAX): any absolute path whose
 * first component no file system accepts. */
static bool bind_mount_is_path_too_long(const char *host_path) {
    if (host_path == NULL || host_path[0] != '/')
        return false;
    size_t n = 0;
    while (host_path[1 + n] != '\0' && host_path[1 + n] != '/') {
        if (++n > NAME_MAX)
            return true;
    }
    return false;
}

/* out = a + b, or the too-long marker when that does not fit. */
static void bind_mount_join(char *out, size_t out_size, const char *a, const char *b) {
    int n = snprintf(out, out_size, "%s%s", a, b);
    if (n < 0 || (size_t) n >= out_size)
        bind_mount_path_too_long(out, out_size);
}

/* Translate a resolved host path back to a Linux path for bind mounts.
 * e.g. "/Users/.../MinisChat/minis/<sid>/attachments/file.mp4"
 *   -> "/var/minis/attachments/file.mp4"
 * Returns true and writes to out_path if a match was found.
 *
 * Mounts whose host_path is an ancestor of the registered fakefs
 * `data/` directory are skipped — a "self-containing" mount would
 * otherwise reverse-map every rootfs-internal fd to a guest path under
 * itself, which corrupts execve / fakefs metadata lookups. The
 * suppression is no-op until fakefs_set_rootfs_data_path() is called by
 * the host. */
bool fakefs_bind_mount_resolve_path(const char *resolved, char *out_path, size_t out_size) {
    return fakefs_bind_mount_resolve_path_via(-1, resolved, out_path, out_size);
}

bool fakefs_bind_mount_resolve_path_via(int slot, const char *resolved,
                                        char *out_path, size_t out_size) {
    /* The fd's own mount first (pass -1), then every mount in order. */
    for (int pass = -1; pass < FAKEFS_MAX_BIND_MOUNTS; pass++) {
        int i = pass < 0 ? slot : pass;
        if (i < 0 || i >= FAKEFS_MAX_BIND_MOUNTS || !g_bind_mounts[i].active)
            continue;
        int hlen = g_bind_mounts[i].host_path_len;
        /* Skip mounts that contain the rootfs — reverse-mapping a
         * host path inside the fakefs `data/` directory through a
         * mount whose host_path encloses it yields a bogus guest
         * path that breaks execve / metadata lookups. */
        if (fakefs_host_path_contains_rootfs(g_bind_mounts[i].host_path, hlen)) {
            /* Only log once per process per mount slot — otherwise the hot
             * path floods the log on every execve. */
            static bool warned[FAKEFS_MAX_BIND_MOUNTS] = {false};
            if (!warned[i]) {
                warned[i] = true;
                fprintf(stderr,
                        "fakefs_bind_mount_resolve_path: skipping self-containing mount slot[%d] "
                        "host=\"%s\" (ancestor of rootfs data \"%s\") — "
                        "every rootfs fd would otherwise reverse-map into this mount\n",
                        i, g_bind_mounts[i].host_path, g_rootfs_data_path);
            }
            continue;
        }
        /* Try matching as-is first */
        if (host_path_ncmp(resolved, g_bind_mounts[i].host_path, hlen) == 0 &&
            (resolved[hlen] == '/' || resolved[hlen] == '\0')) {
            /* [FIX-261119-LP-W] No guest path that fits: not mapped. */
            return fits_snprintf(out_path, out_size, "%s%s",
                                 g_bind_mounts[i].path, resolved + hlen);
        }
        /* F_GETPATH resolves /var -> /private/var on iOS.
         * If host_path starts with /var/ but resolved starts with /private/var/,
         * try matching with the /private prefix stripped from resolved. */
        if (strncmp(g_bind_mounts[i].host_path, "/var/", 5) == 0 &&
            strncmp(resolved, "/private/var/", 13) == 0) {
            const char *resolved_no_private = resolved + 8; /* skip "/private" */
            if (strncmp(resolved_no_private, g_bind_mounts[i].host_path, hlen) == 0 &&
                (resolved_no_private[hlen] == '/' || resolved_no_private[hlen] == '\0')) {
                return fits_snprintf(out_path, out_size, "%s%s",
                                     g_bind_mounts[i].path, resolved_no_private + hlen);
            }
        }
    }
    /* Static table miss — fall through to the host-provided reverse hook
     * if one is registered. The hook knows about per-context routes that
     * are not in g_bind_mounts[]. */
    fakefs_path_reverse_hook_t reverse =
        atomic_load_explicit(&g_path_reverse_hook, memory_order_acquire);
    if (reverse != NULL && reverse(resolved, out_path, out_size))
        return true;
    return false;
}

/* Translate a Linux path to a host absolute path if under a bind mount.
 * Handles both leading-slash and no-leading-slash forms.
 * Returns true and writes to out_path if the path is under a bind mount. */
/* Public wrapper for native offload handlers. See fake.h. */
bool fakefs_bind_mount_translate_path(const char *path, char *out_path, size_t out_size);

/* Internal variant exposes whether the match came from the per-context
 * translate hook vs. the static g_bind_mounts[] table. Callers that mutate
 * meta.db need to know — hook-routed paths must NOT be stored in meta.db,
 * since the `paths` table is keyed by guest path globally, while the hook
 * can map the same guest path to different host files per fs_context. */
/* [FIX-261119-LP-W] 1: under a bind, `out_path` is the host path; 0: not
 * under a bind; _ENAMETOOLONG: under a bind, but the host path does not
 * fit `out_size` - callers fail the call with it, never use a cut path.
 * `out_slot` (or NULL): which bind mount it is, -1 for the hook's. */
static int bind_translate(const char *path, char *out_path,
                          size_t out_size, bool *out_via_hook, int *out_slot) {
    if (out_via_hook != NULL) *out_via_hook = false;
    if (out_slot != NULL) *out_slot = -1;
    /* Normalize: if path lacks leading /, prepend it for comparison.
     * Bind mount table always stores paths with leading /. */
    char normalized[MAX_PATH];
    const char *cmp_path = path;
    if (path[0] != '/') {
        if (!fits_snprintf(normalized, sizeof(normalized), "/%s", path))
            return _ENAMETOOLONG;
        cmp_path = normalized;
    }
    /* Host-provided hook wins over the static table. The hook sees the
     * normalized (leading-slash) path and the calling task's fs_context. */
    fakefs_path_translate_hook_t hook =
        atomic_load_explicit(&g_path_translate_hook, memory_order_acquire);
    if (hook != NULL) {
        uint64_t ctx = 0;
        if (current != NULL && current->group != NULL)
            ctx = current->group->fs_context;
        if (hook(cmp_path, ctx, out_path, out_size)) {
            if (out_via_hook != NULL) *out_via_hook = true;
            return 1;
        }
    }
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (!g_bind_mounts[i].active)
            continue;
        int len = g_bind_mounts[i].path_len;
        if (strncmp(g_bind_mounts[i].path, cmp_path, len) == 0 &&
            (cmp_path[len] == '/' || cmp_path[len] == '\0')) {
            if (!fits_snprintf(out_path, out_size, "%s%s",
                               g_bind_mounts[i].host_path, cmp_path + len)) {
                BIND_LOG("fakefs: \"%s\" under bind slot[%d] is longer than %zu bytes on the host\n",
                         cmp_path, i, out_size - 1);
                return _ENAMETOOLONG;
            }
            if (out_slot != NULL) *out_slot = i;
            return 1;
        }
    }
    return 0;
}

/* The bool form the delete guard and the stat paths use: true when the path
 * is under a bind. A host path that does not fit comes back as the too-long
 * marker (bind_mount_path_too_long), which bind_mount_is_path_too_long()
 * finds and no host call accepts - never as a cut path. */
static bool bind_mount_translate_path_ex(const char *path, char *out_path,
                                         size_t out_size, bool *out_via_hook) {
    int r = bind_translate(path, out_path, out_size, out_via_hook, NULL);
    if (r < 0) {
        bind_mount_path_too_long(out_path, out_size);
        return true;
    }
    return r > 0;
}
static bool bind_mount_translate_path(const char *path, char *out_path, size_t out_size) {
    return bind_mount_translate_path_ex(path, out_path, out_size, NULL);
}

/* Check if a path is at or under a bind mount prefix.
 * Handles both "/var/minis/..." and "var/minis/..." (without leading /). */
static bool is_under_bind_mount(const char *path) {
    char normalized[MAX_PATH];
    const char *cmp_path = path;
    if (path[0] != '/') {
        /* [FIX-261119-LP-W] A cut copy could match another prefix. */
        if (!fits_snprintf(normalized, sizeof(normalized), "/%s", path))
            return false;
        cmp_path = normalized;
    }
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (!g_bind_mounts[i].active)
            continue;
        int len = g_bind_mounts[i].path_len;
        if (strncmp(g_bind_mounts[i].path, cmp_path, len) == 0 &&
            (cmp_path[len] == '/' || cmp_path[len] == '\0'))
            return true;
    }
    return false;
}

/* Return true if `path` is at or under a bind mount that was registered
 * with read_only=true. Used by the fakefs write entry points to reject
 * modifications with EROFS. Root bypasses the DAC access_check path, so
 * relying on the meta.db 0555 mode bits alone is insufficient — we enforce
 * it here instead. */
static _Atomic(fakefs_path_readonly_hook_t) g_path_readonly_hook;   // NULL (static zero)
void fakefs_set_path_readonly_hook(fakefs_path_readonly_hook_t hook) {
    atomic_store_explicit(&g_path_readonly_hook, hook, memory_order_release);
}

static bool is_under_readonly_bind_mount(const char *path) {
    char normalized[MAX_PATH];
    const char *cmp_path = path;
    if (path[0] != '/') {
        /* [FIX-261119-LP-W] Too long to compare: treated as read-only, so a
         * write is refused rather than let through. */
        if (!fits_snprintf(normalized, sizeof(normalized), "/%s", path))
            return true;
        cmp_path = normalized;
    }
    fakefs_path_readonly_hook_t hook = atomic_load_explicit(&g_path_readonly_hook, memory_order_acquire);
    if (hook != NULL && current != NULL && current->group != NULL &&
            hook(cmp_path, current->group->fs_context))
        return true;
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (!g_bind_mounts[i].active || !g_bind_mounts[i].read_only)
            continue;
        int len = g_bind_mounts[i].path_len;
        if (strncmp(g_bind_mounts[i].path, cmp_path, len) == 0 &&
            (cmp_path[len] == '/' || cmp_path[len] == '\0'))
            return true;
    }
    return false;
}

/* [T-ish-bind-host-mode] What a regular file or directory under a static
 * bind mount reports as its mode.
 *
 * Its meta.db row is created the first time the path is seen, with a fixed
 * 0644 (file) / 0755 (directory) - the host file's own bits were thrown
 * away, so a 0600 private key in a mounted folder read as 0644 and ssh
 * refused it ("UNPROTECTED PRIVATE KEY FILE"), and a 0755 script was not
 * executable. Now:
 *
 *   - the guest set the mode itself (chmod, or created the file with other
 *     bits): the row's mode, as before. Such a row either carries
 *     FAKEFS_BIND_MODE_SET in rdev (written by chmod from here on) or holds
 *     bits other than the fixed default (a chmod made before this existed);
 *   - otherwise: the host file's permission bits, from the host stat the
 *     caller has already done. No extra host call, no meta.db write, and a
 *     host-side chmod shows at the next stat.
 *
 * chmod is still not written through to the host. The owner stays what the
 * row says (root unless the guest chowned it): a host uid has no account in
 * the guest. rdev is unused for regular files and directories, so it can
 * hold the mark; it is reported as 0. Other file types are left alone. */
#define FAKEFS_BIND_MODE_SET 0x65646f6du /* "mode" */

static bool bind_mount_mode_rule_applies(uint32_t row_mode) {
    return S_ISREG(row_mode) || S_ISDIR(row_mode);
}

static void bind_mount_report_mode(struct statbuf *out, uint32_t row_mode, uint32_t row_rdev,
                                   uint32_t host_mode) {
    if (!bind_mount_mode_rule_applies(row_mode)) {
        out->mode = row_mode;
        out->rdev = row_rdev;
        return;
    }
    uint32_t legacy_default = S_ISDIR(row_mode) ? 0755 : 0644;
    bool guest_set = row_rdev == FAKEFS_BIND_MODE_SET || (row_mode & 07777) != legacy_default;
    out->mode = guest_set ? row_mode : ((row_mode & S_IFMT) | (host_mode & 07777));
    out->rdev = 0;
}

/* Auto-create a meta.db entry for a path under a bind mount.
 * Probes the host filesystem to determine if it's a file or directory. */
static inode_t bind_mount_ensure_inode_mode(struct fakefs_db *fs, struct mount *mount,
                                            const char *path, uint32_t *host_mode_out);

static inode_t bind_mount_ensure_inode(struct fakefs_db *fs, struct mount *mount,
                                       const char *path) {
    return bind_mount_ensure_inode_mode(fs, mount, path, NULL);
}

/* [T-ish-bind-host-mode] `host_mode_out`, when given, receives the st_mode of
 * the host stat done here (0 when the row already existed and nothing was
 * stat'ed), so a first stat of a path needs no second host call. */
static inode_t bind_mount_ensure_inode_mode(struct fakefs_db *fs, struct mount *mount,
                                            const char *path, uint32_t *host_mode_out) {
    if (host_mode_out != NULL)
        *host_mode_out = 0;
    db_begin_read(fs);
    inode_t ino = path_get_inode(fs, path);
    db_commit(fs);
    if (ino != 0)
        return ino;

    /* Check if it exists on host — use direct path for bind mounts */
    struct stat host_stat;
    char host_abs[PATH_MAX];
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int tr = bind_translate(path, host_abs, sizeof(host_abs), NULL, NULL);
    if (tr < 0)
        return 0;
    if (tr > 0) {
        if (stat(host_abs, &host_stat) < 0)
            return 0;
    } else if (fstatat(mount->root_fd, fix_path(path), &host_stat, AT_SYMLINK_NOFOLLOW) < 0) {
        if (fstatat(mount->root_fd, fix_path(path), &host_stat, 0) < 0)
            return 0;
    }

    if (host_mode_out != NULL)
        *host_mode_out = host_stat.st_mode;
    uint32_t mode;
    if (S_ISDIR(host_stat.st_mode))
        mode = S_IFDIR | 0755;
    else if (S_ISLNK(host_stat.st_mode))
        mode = S_IFLNK | 0777;
    else
        mode = S_IFREG | 0644;

    struct ish_stat ishstat = {.mode = mode, .uid = 0, .gid = 0, .rdev = 0};
    db_begin_write(fs);
    ino = path_create(fs, path, &ishstat);
    db_commit(fs);
    return ino;
}

// this exists only to override readdir to fix the returned inode numbers
static struct fd_ops fakefs_fdops;

// [T-ish-fakefs-path-locks] Creating or removing a file takes the host a
// while (0.1-0.4 ms on Windows, more on a slow disk). It used to be done in
// the meta.db transaction, holding fs->lock, and every path lookup of every
// process waited. Now the host call and the meta.db change that goes with it
// are done under a lock of that path's, one of PATH_LOCKS by hash, and
// fs->lock is only taken for the change: other paths go on meanwhile, and a
// create and a remove of the same path still come one after the other, as
// host file and row. The rename of a directory moves the rows of everything
// below it, so it keeps all of these out (paths_moving). Order: paths_moving,
// path locks, fs->lock.
//
// Not for paths under a bind mount: their host calls can take minutes.
#define PATH_LOCKS 64
static lock_t path_locks[PATH_LOCKS];
static pthread_rwlock_t paths_moving = PTHREAD_RWLOCK_INITIALIZER;
static pthread_once_t path_locks_once = PTHREAD_ONCE_INIT;
static void path_locks_init(void) {
    for (int i = 0; i < PATH_LOCKS; i++)
        lock_init(&path_locks[i]);
}
static lock_t *path_lock_of(const char *path) {
    pthread_once(&path_locks_once, path_locks_init);
    uint32_t h = 2166136261u;
    for (const char *p = path; *p; p++)
        h = (h ^ (uint8_t) *p) * 16777619u;
    return &path_locks[h % PATH_LOCKS];
}
struct path_lock {
    lock_t *a, *b;   // NULL: not taken
};
static struct path_lock path_lock2(const char *a, const char *b) {
    struct path_lock pl = {path_lock_of(a), path_lock_of(b)};
    if (pl.a > pl.b) {
        lock_t *t = pl.a; pl.a = pl.b; pl.b = t;
    }
    if (pl.a == pl.b)
        pl.b = NULL;
    db_checkpoint_hold();
    pthread_rwlock_rdlock(&paths_moving);
    lock(pl.a);
    if (pl.b != NULL)
        lock(pl.b);
    return pl;
}
static struct path_lock path_lock(const char *path) {
    return path_lock2(path, path);
}
// keeps everybody out
static struct path_lock path_lock_all(void) {
    db_checkpoint_hold();
    pthread_rwlock_wrlock(&paths_moving);
    return (struct path_lock) {0};
}
static void path_unlock(struct fakefs_db *fs, struct path_lock pl) {
    if (pl.b != NULL)
        unlock(pl.b);
    if (pl.a != NULL)
        unlock(pl.a);
    pthread_rwlock_unlock(&paths_moving);
    db_checkpoint_release(fs);
}

static struct fd *fakefs_open_(struct mount *mount, const char *path, int flags, int mode);
static struct fd *fakefs_open(struct mount *mount, const char *path, int flags, int mode) {
    if (!(flags & O_CREAT_) || is_under_bind_mount(path))
        return fakefs_open_(mount, path, flags, mode);
    struct path_lock pl = path_lock(path);
    // opening a FIFO waits for the other end: not with the lock (mknod takes
    // it too, so what is no FIFO now does not become one)
    struct fakefs_db *fs = &mount->fakefs;
    struct ish_stat ishstat;
    db_begin_read(fs);
    bool fifo = path_read_stat(fs, path, &ishstat, NULL) && S_ISFIFO(ishstat.mode);
    db_commit(fs);
    if (fifo) {
        path_unlock(fs, pl);
        return fakefs_open_(mount, path, flags, mode);
    }
    struct fd *fd = fakefs_open_(mount, path, flags, mode);
    path_unlock(fs, pl);
    return fd;
}

static struct fd *fakefs_open_(struct mount *mount, const char *path, int flags, int mode) {
    struct fakefs_db *fs = &mount->fakefs;

    /* Reject any write-intent open under a read-only bind mount.
     * iSH processes run as root and bypass the meta.db mode DAC check,
     * so the 0555 bits on the mount dir don't actually block anything. */
    if ((flags & (O_WRONLY_ | O_RDWR_ | O_CREAT_ | O_TRUNC_ | O_APPEND_)) &&
        is_under_readonly_bind_mount(path)) {
        return ERR_PTR(_EROFS);
    }

    /* For bind-mounted paths, open directly via host absolute path
     * instead of relying on symlink traversal (which iOS sandbox may block). */
    char host_abs[PATH_MAX];
    struct fd *fd;
    bool via_hook = false;
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int bind_slot = -1;
    int tr = bind_translate(path, host_abs, sizeof(host_abs), &via_hook, &bind_slot);
    if (tr < 0)
        return ERR_PTR(tr);
    bool via_bind = tr > 0;
    if (via_bind) {
        int real_flags = 0;
        if (flags & O_RDONLY_) real_flags |= O_RDONLY;
        if (flags & O_WRONLY_) real_flags |= O_WRONLY;
        if (flags & O_RDWR_) real_flags |= O_RDWR;
        if (flags & O_CREAT_) real_flags |= O_CREAT;
        if (flags & O_EXCL_) real_flags |= O_EXCL;
        if (flags & O_TRUNC_) real_flags |= O_TRUNC;
        if (flags & O_APPEND_) real_flags |= O_APPEND;
        if (flags & O_NONBLOCK_) real_flags |= O_NONBLOCK;
        if (flags & O_NOFOLLOW_) real_flags |= O_NOFOLLOW;
        if (flags & O_DIRECTORY_) real_flags |= O_DIRECTORY;   // as realfs_open
        /* [T-ish-hook-mode] A hook-routed file has no meta.db row to hold
         * the guest's mode, so the host file's own bits are the mode: create
         * it with what the guest asked for (already umasked). Static bind
         * mounts keep 0666, their mode lives in meta.db. */
        int fd_no = open(host_abs, real_flags | O_CLOEXEC, via_hook ? (mode & 07777) : 0666);
        if (fd_no < 0) {
            return ERR_PTR(errno_map());
        }
        /* Bind-mount fast path opens the host file directly, bypassing
         * realfs_open. Emit the change event here so consumers (e.g. the
         * iCloud SessionFile sync tracker) see writes/creates/truncates
         * landing in bind-mounted dirs. We pass the *guest* path so the
         * Swift consumer can resolve the bind mount → session mapping
         * without needing to know about host APFS layout. */
        if (flags & (O_CREAT_ | O_TRUNC_ | O_WRONLY_ | O_RDWR_ | O_APPEND_)) {
            fakefs_record_change(path, FAKEFS_CHANGE_OP_WRITE);
        }
        fd = fd_create(&realfs_fdops);
        fd->real_fd = fd_no;
        fd->dir = NULL;
        fd->fake_via_bind = !via_hook;
        fd->bind_mount = bind_slot + 1;
    } else {
        // A path meta.db doesn't have can only be created: no host open to
        // find out it isn't there (searches for modules, libraries and
        // configuration try many). The lookup is remembered either way,
        // for the one below.
        if (!(flags & O_CREAT_) && !is_under_bind_mount(path)) {
            db_begin_read(fs);
            inode_t inode = path_get_inode(fs, path);
            db_commit(fs);
            if (inode == 0)
                return ERR_PTR(_ENOENT);
        }
        // A name in "links" is a symbolic link to the host. Whether it is one to
        // the guest was looked at already.
        fd = realfs.open(mount, path, fs->links != NULL ? flags & ~O_NOFOLLOW_ : flags, 0666);
        if (IS_ERR(fd))
            return fd;
    }
    /* Hook-routed paths intentionally bypass meta.db: the `paths` table is
     * keyed globally by guest path, but the hook can map the same guest
     * path to different host files per fs_context. Storing them would
     * collide across contexts (one row, N host files). For these paths we
     * synthesize the fake inode from the host inode so operations within a
     * single fd still behave consistently. */
    if (via_hook) {
        fd->fake_via_hook = true;
        struct stat host_stat;
        if (fstat(fd->real_fd, &host_stat) == 0)
            fd->fake_inode = (ino_t)host_stat.st_ino;
        else
            fd->fake_inode = 1;  /* non-zero so the ENOENT branch below is skipped */
        return fd;
    }
    // [T-ish-open-read-txn] A deferred (read) transaction does not take the
    // WAL writer lock, so plain opens stop serializing against every other
    // meta.db write.
    // [T-ish-exec-fewer-meta-txns] Two things happen in that one transaction:
    //  - O_CREAT opens look the path up here too. Shell redirections
    //    (`>/dev/null`, `>>log`) overwhelmingly hit existing files, and
    //    BEGIN IMMEDIATE for them took the writer lock for nothing (14% of
    //    fs->lock waiters in the 40-way storm). Only an actual create
    //    upgrades to a write transaction below, re-checking under it.
    //  - the stat row is read while the lock is held anyway, so the fstat
    //    generic_openat issues next does not need a transaction of its own.
    db_begin_read(fs);
    fd->fake_inode = path_get_inode(fs, path);
    if (fd->fake_inode != 0) {
        struct ish_stat ishstat;
        if (inode_read_stat_if_exist(fs, fd->fake_inode, &ishstat)) {
            fd->fake_open_stat.mode = ishstat.mode;
            fd->fake_open_stat.uid = ishstat.uid;
            fd->fake_open_stat.gid = ishstat.gid;
            fd->fake_open_stat.rdev = ishstat.rdev;
            fd->fake_open_stat.valid = true;
        }
    }
    db_commit(fs);
    if (fd->fake_inode == 0 && (flags & O_CREAT_)) {
        struct ish_stat ishstat;
        ishstat.mode = mode | S_IFREG;
        ishstat.uid = current->euid;
        ishstat.gid = current->egid;
        ishstat.rdev = 0;
        db_begin_write(fs);
        // Another task may have created the row between the two transactions.
        fd->fake_inode = path_get_inode(fs, path);
        if (fd->fake_inode == 0) {
            path_create(fs, path, &ishstat);
            fd->fake_inode = path_get_inode(fs, path);
        }
        db_commit(fs);
    }
    if (fd->fake_inode == 0) {
        /* Auto-create for bind-mounted paths */
        if (is_under_bind_mount(path)) {
            fd->fake_inode = bind_mount_ensure_inode(fs, mount, path);
        }
        if (fd->fake_inode == 0) {
            fd_close(fd);
            return ERR_PTR(_ENOENT);
        }
    }
    fd->ops = &fakefs_fdops;
    // [T-ish-openat-inode-early-ref] Take the inode reference NOW, before
    // generic_openat's fstat. With it held, an unlink racing this open finds
    // the inode live in inode_check_orphaned and defers the metadata
    // cleanup to our last close instead of deleting the row from under us —
    // the invariant that inodes_lock-around-fstat in generic_openat
    // (d57b6d26) exists for, established without holding that lock across
    // a SQLite read. generic_openat sees fd->inode set and runs fstat
    // unlocked. inode_get takes its own mount reference; fd->mount is set
    // by the caller afterwards, as before.
    fd->inode = inode_get(mount, fd->fake_inode);
    if (fd->inode == NULL) {
        fd_close(fd);
        return ERR_PTR(_ENOMEM);
    }
    return fd;
}

// WARNING: giant hack, just for file providerws
struct fd *fakefs_open_inode(struct mount *mount, ino_t inode) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_read(fs);
    sqlite3_stmt *stmt = fs->stmt.path_from_inode;
    sqlite3_bind_int64(stmt, 1, inode);
step:
    if (!db_exec(fs, stmt)) {
        db_reset(fs, stmt);
        db_rollback(fs);
        return ERR_PTR(_ENOENT);
    }
    const char *path = (const char *) sqlite3_column_text(stmt, 0);
    struct fd *fd = realfs.open(mount, path, O_RDWR_, 0);
    if (PTR_ERR(fd) == _EISDIR)
        fd = realfs.open(mount, path, O_RDONLY_, 0);
    if (PTR_ERR(fd) == _ENOENT)
        goto step;
    db_reset(fs, stmt);
    db_commit(fs);
    fd->fake_inode = inode;
    fd->ops = &fakefs_fdops;
    return fd;
}

static int fakefs_link(struct mount *mount, const char *src, const char *dst) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(dst))
        return _EROFS;
    /* Hook-routed paths can't share meta.db rows, so hard-linking them is
     * not supported. Perform a host link() directly between translated host
     * paths when both endpoints are hook-routed. Mixing hook + non-hook
     * sides returns EXDEV, matching cross-fs link semantics. */
    char host_src[PATH_MAX], host_dst[PATH_MAX];
    bool src_hook = false, dst_hook = false;
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int src_tr = bind_translate(src, host_src, sizeof(host_src), &src_hook, NULL);
    int dst_tr = bind_translate(dst, host_dst, sizeof(host_dst), &dst_hook, NULL);
    if (src_tr < 0)
        return src_tr;
    if (dst_tr < 0)
        return dst_tr;
    bool src_bind = src_tr > 0, dst_bind = dst_tr > 0;
    // [T-ish-bind-path-overflow] A hook-routed path that does not fit comes back
    // as the too-long marker: the same error.
    if ((src_bind && bind_mount_is_path_too_long(host_src)) ||
        (dst_bind && bind_mount_is_path_too_long(host_dst)))
        return _ENAMETOOLONG;
    if (src_hook != dst_hook)
        return _EXDEV;
    if (src_hook) {
        if (link(host_src, host_dst) < 0)
            return errno_map();
        fakefs_record_change(dst, FAKEFS_CHANGE_OP_WRITE);
        return 0;
    }
    (void)src_bind; (void)dst_bind;
    // outside fs->lock (git makes a hard link per object), under the locks of
    // both paths
    struct path_lock pl = path_lock2(src, dst);
    bool links = fs->links != NULL;    // see fs/fake-links.h
    int err = links ? 0 : realfs.link(mount, src, dst);
    if (err == 0) {
        db_begin_write(fs);
        if (links && (err = fake_links_link(mount, src, dst)) < 0) {
            db_rollback(fs);
            path_unlock(fs, pl);
            return err;
        }
        bool linked = path_link(fs, src, dst);
        db_commit(fs);
        if (!linked) {
            realfs.unlink(mount, dst);
            err = _ENOENT;
        }
    }
    path_unlock(fs, pl);
    return err;
}

/* ===== Delete guard (see fs/fake.h) ===== [FEAT-261116-11] */
static _Atomic(fakefs_guard_hook_t) g_guard_hook;   // NULL (static zero)
static _Atomic(fakefs_guard_hook_t) g_guard_commit_hook;   // NULL (static zero)
static _Atomic unsigned g_guard_scope = 0;
static _Atomic uint64_t g_guard_calls = 0;

void fakefs_set_guard_hook(fakefs_guard_hook_t hook) {
    atomic_store_explicit(&g_guard_hook, hook, memory_order_release);
}
void fakefs_set_guard_commit_hook(fakefs_guard_hook_t hook) {
    atomic_store_explicit(&g_guard_commit_hook, hook, memory_order_release);
}
void fakefs_set_guard_scope(unsigned scope) {
    atomic_store_explicit(&g_guard_scope, scope, memory_order_release);
}
unsigned fakefs_guard_scope(void) {
    return atomic_load_explicit(&g_guard_scope, memory_order_acquire);
}
uint64_t fakefs_guard_call_count(void) {
    return atomic_load_explicit(&g_guard_calls, memory_order_relaxed);
}

bool fakefs_guard_should_abort(void) {
    if (current == NULL)
        return false;
    // Orphaned first: a thread the exit valve gave up on must not touch its
    // sighand (task_fatal_signal_pending would).
    if (task_orphaned(current))
        return true;
    return task_fatal_signal_pending(current);
}

int fakefs_guard_ancestry(int *tgids, int max) {
    if (current == NULL || tgids == NULL || max <= 0)
        return 0;
    int n = 0;
    lock(&pids_lock);
    for (struct task *t = current; t != NULL && n < max; t = t->parent) {
        if (n == 0 || tgids[n - 1] != t->tgid)
            tgids[n++] = t->tgid;
    }
    unlock(&pids_lock);
    return n;
}

/* Plain-rootfs prefixes that are guarded too (see fs/fake.h). Written only
 * by fakefs_set_guard_plain_prefixes, which publishes the count last. */
#define FAKEFS_GUARD_PLAIN_MAX 4
static char g_guard_plain[FAKEFS_GUARD_PLAIN_MAX][256];
static int g_guard_plain_len[FAKEFS_GUARD_PLAIN_MAX];
static _Atomic int g_guard_plain_count = 0;

void fakefs_set_guard_plain_prefixes(const char *const *prefixes, int count) {
    atomic_store_explicit(&g_guard_plain_count, 0, memory_order_release);
    if (prefixes == NULL || count <= 0)
        return;
    int n = 0;
    for (int i = 0; i < count && n < FAKEFS_GUARD_PLAIN_MAX; i++) {
        const char *p = prefixes[i];
        size_t len = p != NULL ? strlen(p) : 0;
        while (len > 1 && p[len - 1] == '/') len--;
        if (len == 0 || len >= sizeof(g_guard_plain[0]) || p[0] != '/')
            continue;
        memcpy(g_guard_plain[n], p, len);
        g_guard_plain[n][len] = '\0';
        g_guard_plain_len[n] = (int) len;
        n++;
    }
    atomic_store_explicit(&g_guard_plain_count, n, memory_order_release);
}

/* For a path of the plain rootfs: is it strictly below a guarded prefix? If
 * so, writes the host path it has under the rootfs data directory (links
 * not resolved) and returns true. Costs one atomic load when no prefix is
 * registered or the ROUTED scope bit is clear. */
static bool guard_plain_path(struct mount *mount, const char *path, char *out, size_t out_size) {
    int count = atomic_load_explicit(&g_guard_plain_count, memory_order_acquire);
    if (count == 0)
        return false;
    if ((atomic_load_explicit(&g_guard_scope, memory_order_acquire) & FAKEFS_GUARD_SCOPE_ROUTED) == 0)
        return false;
    const char *rel = path[0] == '/' ? path + 1 : path;   /* without the leading slash */
    bool hit = false;
    for (int i = 0; i < count && !hit; i++) {
        int len = g_guard_plain_len[i] - 1;                /* prefix without its slash */
        if (strncmp(g_guard_plain[i] + 1, rel, len) == 0 && rel[len] == '/' && rel[len + 1] != '\0')
            hit = true;
    }
    if (!hit)
        return false;
    char root[PATH_MAX];
    if (fd_host_path(mount->root_fd, root) < 0)
        return false;
    return snprintf(out, out_size, "%s/%s", root, rel) < (int) out_size;
}

/* The directory a plain host path really leads to (every link resolved). */
static bool guard_plain_dir(const char *host_path, char *out) {
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", host_path);
    char *slash = strrchr(parent, '/');
    if (slash == NULL || slash == parent)
        return false;
    *slash = '\0';
    return realpath(parent, out) != NULL;
}

/* True when a delete under this kind of path has to be shown to the guard
 * hook. The whole cost of the guard while it is off: one atomic load. */
static inline bool guard_wanted(bool routed) {
    unsigned scope = atomic_load_explicit(&g_guard_scope, memory_order_acquire);
    if (scope == 0)
        return false;
    return (scope & (routed ? FAKEFS_GUARD_SCOPE_ROUTED : FAKEFS_GUARD_SCOPE_BIND)) != 0;
}

#define GUARD_WAITED 1   /* the hook blocked first: check the path(s) again */
#define GUARD_TRASH  2   /* the host wants to take it away itself: guard_commit */

/* Ask the guard hook about removing `host_path`. Returns a negative errno to
 * fail the call, or a set of GUARD_* flags (0 = just go ahead). With
 * GUARD_WAITED the caller must translate its path(s) again (guard_same_place)
 * before touching the host; with GUARD_TRASH it then calls guard_commit.
 *
 * Call it only where nothing has been changed yet and no lock is held. */
static int guard_ask(int op, const char *path, const char *host_path,
                     const char *host_src, bool is_dir, bool routed) {
    // [T-ish-bind-path-overflow] Nothing to ask about: the operation cannot
    // reach any host file.
    if (bind_mount_is_path_too_long(host_path) || bind_mount_is_path_too_long(host_src))
        return _ENAMETOOLONG;
    fakefs_guard_hook_t hook = atomic_load_explicit(&g_guard_hook, memory_order_acquire);
    if (hook == NULL)
        return 0;
    // The hook may wait for the user for minutes: holding the meta.db lock
    // across that would stop every other guest file operation. No call site
    // does; if one ever did, skip the question rather than freeze the kernel.
    assert(db_lock_depth_current() == 0);
    if (db_lock_depth_current() != 0)
        return 0;
    char guest[MAX_PATH];
    if (path[0] != '/')
        snprintf(guest, sizeof(guest), "/%s", path);
    else
        snprintf(guest, sizeof(guest), "%s", path);
    struct fakefs_guard_request req = {
        .op = op,
        .guest_path = guest,
        .host_path = host_path,
        .host_src = host_src,
        .is_dir = is_dir,
        .routed = routed,
        .fs_context = (current != NULL && current->group != NULL) ? current->group->fs_context : 0,
        .pid = current != NULL ? current->pid : 0,
        .tgid = current != NULL ? current->tgid : 0,
    };
    atomic_fetch_add_explicit(&g_guard_calls, 1, memory_order_relaxed);
    int verdict = hook(&req);
    // However the hook answered: a task that was killed, or given up on by
    // the exit valve, while it waited does nothing more.
    if (current != NULL && task_orphaned(current))
        return _EINTR;
    switch (verdict) {
        case FAKEFS_GUARD_PROCEED: return 0;
        case FAKEFS_GUARD_PROCEED_WAITED: return GUARD_WAITED;
        case FAKEFS_GUARD_PROCEED | FAKEFS_GUARD_TRASH: return GUARD_TRASH;
        case FAKEFS_GUARD_PROCEED_WAITED | FAKEFS_GUARD_TRASH: return GUARD_WAITED | GUARD_TRASH;
        case FAKEFS_GUARD_INTERRUPTED: return _EINTR;
        default: return _EPERM;
    }
}

/* The second half of a delete the host wants to take away itself: call the
 * commit hook. Returns 1 when the hook removed `host_path` (verified - a
 * path that is still there after "removed" fails the call with EIO rather
 * than being deleted without having been kept), 0 when fakefs is to delete as
 * usual, or a negative errno. `fs` and `path` give the guest's view of the
 * path from meta.db; NULL `fs` for hook-routed paths. */
static int guard_commit(struct fakefs_db *fs, int op, const char *path, const char *host_path,
                        const char *host_src, bool is_dir, bool routed) {
    if (bind_mount_is_path_too_long(host_path) || bind_mount_is_path_too_long(host_src))
        return _ENAMETOOLONG;
    fakefs_guard_hook_t hook = atomic_load_explicit(&g_guard_commit_hook, memory_order_acquire);
    if (hook == NULL)
        return 0;
    assert(db_lock_depth_current() == 0);
    if (db_lock_depth_current() != 0)
        return 0;
    char guest[MAX_PATH];
    if (path[0] != '/')
        snprintf(guest, sizeof(guest), "/%s", path);
    else
        snprintf(guest, sizeof(guest), "%s", path);
    struct fakefs_guard_request req = {
        .op = op,
        .guest_path = guest,
        .host_path = host_path,
        .host_src = host_src,
        .is_dir = is_dir,
        .routed = routed,
        .fs_context = (current != NULL && current->group != NULL) ? current->group->fs_context : 0,
        .pid = current != NULL ? current->pid : 0,
        .tgid = current != NULL ? current->tgid : 0,
    };
    if (fs != NULL) {
        struct ish_stat st;
        db_begin_read(fs);
        bool found = path_read_stat(fs, path, &st, NULL);
        db_commit(fs);
        if (found) {
            req.has_guest_stat = true;
            req.guest_mode = st.mode;
            req.guest_uid = st.uid;
            req.guest_gid = st.gid;
        }
    }
    int verdict = hook(&req);
    if (current != NULL && task_orphaned(current))
        return _EINTR;
    if (verdict == FAKEFS_COMMIT_DELETE)
        return 0;
    if (verdict == FAKEFS_GUARD_INTERRUPTED)
        return _EINTR;
    if (verdict != FAKEFS_COMMIT_REMOVED)
        return _EPERM;
    struct stat still;
    if (lstat(host_path, &still) == 0)
        return _EIO;
    return 1;
}

int fakefs_guest_stat_restore(const char *guest_path, uint32_t mode, uint32_t uid, uint32_t gid) {
    if (g_fakefs_mount == NULL)
        return _ENODEV;
    if (guest_path == NULL || guest_path[0] != '/')
        return _EINVAL;
    struct fakefs_db *fs = &g_fakefs_mount->fakefs;
    struct ish_stat st;
    uint64_t inode = 0;
    db_begin_write(fs);
    if (path_read_stat(fs, guest_path, &st, &inode)) {
        st.mode = mode;
        st.uid = uid;
        st.gid = gid;
        inode_write_stat(fs, inode, &st);
    } else {
        st = (struct ish_stat) {.mode = mode, .uid = uid, .gid = gid, .rdev = 0};
        path_create(fs, guest_path, &st);
    }
    db_commit(fs);
    return 0;
}

/* After a wait: does `path` still lead to the host path the guard was asked
 * about, the same way, and is it still writable? The user may have removed
 * the mount, or made it read-only, while the question was up. 0 when
 * unchanged; otherwise the errno to fail with - never act on the new place. */
static int guard_same_place(const char *path, const char *host_before, bool routed_before) {
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    char host_now[PATH_MAX];
    bool routed_now = false;
    if (!bind_mount_translate_path_ex(path, host_now, sizeof(host_now), &routed_now))
        return _EIO;
    if (routed_now != routed_before || strcmp(host_now, host_before) != 0)
        return _EIO;
    return 0;
}

/* guard_ask for a plain-rootfs path under a guarded prefix. Returns GUARD_*
 * flags or a negative errno (the re-check after a wait is done here). The path reaches its directory through a link
 * in the rootfs that the host may re-point at any time: where it leads is
 * resolved before the question and, if the hook waited, again after it, and
 * a different answer fails the call with EIO. */
static int guard_ask_plain(int op, const char *path, const char *host_path,
                           const char *host_src, bool is_dir) {
    char before[PATH_MAX], after[PATH_MAX];
    bool known = guard_plain_dir(host_path, before);
    int g = guard_ask(op, path, host_path, host_src, is_dir, false);
    if (g < 0 || !(g & GUARD_WAITED))
        return g;
    if (!known || !guard_plain_dir(host_path, after) || strcmp(before, after) != 0)
        return _EIO;
    return g;
}

static int fakefs_unlink(struct mount *mount, const char *path) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    char host_abs[PATH_MAX];
    bool via_hook = false;
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int tr = bind_translate(path, host_abs, sizeof(host_abs), &via_hook, NULL);
    if (tr < 0)
        return tr;
    bool via_bind = tr > 0;
    /* [FEAT-261116-11] Delete guard: before the host call, before meta.db
     * (bind_mount_ensure_inode below takes its lock), nothing changed yet. */
    /* True once the host has taken the file away itself (its trash): the host
     * removal below is skipped, everything else is the delete it always was. */
    bool removed = false;
    if (via_bind && guard_wanted(via_hook)) {
        int g = guard_ask(FAKEFS_GUARD_OP_UNLINK, path, host_abs, NULL, false, via_hook);
        if (g < 0)
            return g;
        int e;
        if ((g & GUARD_WAITED) && (e = guard_same_place(path, host_abs, via_hook)) < 0)
            return e;
        if (g & GUARD_TRASH) {
            int c = guard_commit(via_hook ? NULL : fs, FAKEFS_GUARD_OP_UNLINK, path, host_abs, NULL, false, via_hook);
            if (c < 0)
                return c;
            removed = c > 0;
        }
    } else if (!via_bind && guard_plain_path(mount, path, host_abs, sizeof(host_abs))) {
        int g = guard_ask_plain(FAKEFS_GUARD_OP_UNLINK, path, host_abs, NULL, false);
        if (g < 0)
            return g;
        if (g & GUARD_TRASH) {
            int c = guard_commit(fs, FAKEFS_GUARD_OP_UNLINK, path, host_abs, NULL, false, false);
            if (c < 0)
                return c;
            removed = c > 0;
        }
    }
    /* Hook-routed paths bypass meta.db entirely (see fakefs_open). */
    if (via_hook) {
        if (!removed && unlink(host_abs) < 0)
            return errno_map();
        fakefs_record_change(path, FAKEFS_CHANGE_OP_UNLINK);
        return 0;
    }
    /* Auto-create entry if under bind mount so path_unlink won't die */
    if (is_under_bind_mount(path))
        bind_mount_ensure_inode(fs, mount, path);
    /* [T-ish-bind-host-op-unlocked] On a bind mount the host call goes first,
     * OUTSIDE fs->lock. A bind mount can be an iCloud / File Provider folder,
     * where unlink / rename / mkdir can block for minutes (the provider waits
     * on a sync). Holding the global meta.db lock across that froze every
     * other guest file operation, so nothing could even exec `ps`, and the
     * blocked task could not be killed. The metadata update follows in its
     * own short transaction; bind-mount rows are re-created on demand
     * (bind_mount_ensure_inode), so the brief gap between the two is benign. */
    if (via_bind && !removed && unlink(host_abs) < 0)
        return errno_map();
    struct path_lock pl;
    if (!via_bind) {
        pl = path_lock(path);
        int err = removed ? 0 : realfs.unlink(mount, path);
        if (err < 0) {
            path_unlock(fs, pl);
            return err;
        }
    }
    db_begin_write(fs);
    ino_t ino = path_unlink(fs, path);
    db_commit(fs);
    if (!via_bind)
        path_unlock(fs, pl);
    if (via_bind)
        fakefs_record_change(path, FAKEFS_CHANGE_OP_UNLINK);
    inode_check_orphaned(mount, ino);
    return 0;
}

static int fakefs_rmdir(struct mount *mount, const char *path) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    char host_abs[PATH_MAX];
    bool via_hook = false;
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int tr = bind_translate(path, host_abs, sizeof(host_abs), &via_hook, NULL);
    if (tr < 0)
        return tr;
    bool via_bind = tr > 0;
    /* [FEAT-261116-11] Delete guard, as in fakefs_unlink. */
    if (via_bind && guard_wanted(via_hook)) {
        int g = guard_ask(FAKEFS_GUARD_OP_RMDIR, path, host_abs, NULL, true, via_hook);
        if (g < 0)
            return g;
        int e;
        if ((g & GUARD_WAITED) && (e = guard_same_place(path, host_abs, via_hook)) < 0)
            return e;
        /* A directory is not taken away (it is empty); the host only learns
         * of it, to rebuild it on a restore. */
        if ((g & GUARD_TRASH) &&
            (e = guard_commit(via_hook ? NULL : fs, FAKEFS_GUARD_OP_RMDIR, path, host_abs, NULL, true, via_hook)) < 0)
            return e;
    } else if (!via_bind && guard_plain_path(mount, path, host_abs, sizeof(host_abs))) {
        int g = guard_ask_plain(FAKEFS_GUARD_OP_RMDIR, path, host_abs, NULL, true);
        if (g < 0)
            return g;
        int e;
        if ((g & GUARD_TRASH) && (e = guard_commit(fs, FAKEFS_GUARD_OP_RMDIR, path, host_abs, NULL, true, false)) < 0)
            return e;
    }
    if (via_hook) {
        if (rmdir(host_abs) < 0)
            return errno_map();
        fakefs_record_change(path, FAKEFS_CHANGE_OP_UNLINK);
        return 0;
    }
    if (is_under_bind_mount(path))
        bind_mount_ensure_inode(fs, mount, path);
    /* [T-ish-bind-host-op-unlocked] Host call first, outside fs->lock. */
    if (via_bind && rmdir(host_abs) < 0)
        return errno_map();
    struct path_lock pl;
    if (!via_bind) {
        pl = path_lock(path);
        int err = realfs.rmdir(mount, path);
        if (err < 0) {
            path_unlock(fs, pl);
            return err;
        }
    }
    db_begin_write(fs);
    ino_t ino = path_unlink(fs, path);
    db_commit(fs);
    if (!via_bind)
        path_unlock(fs, pl);
    if (via_bind)
        fakefs_record_change(path, FAKEFS_CHANGE_OP_UNLINK);
    inode_check_orphaned(mount, ino);
    return 0;
}

// Counts renames (fd->dir_path, fakefs_readdir): a directory's path may
// have changed after any of them.
_Atomic uint64_t fakefs_rename_gen;

static int fakefs_rename(struct mount *mount, const char *src, const char *dst) {
    struct fakefs_db *fs = &mount->fakefs;
    atomic_fetch_add_explicit(&fakefs_rename_gen, 1, memory_order_release);
    if (is_under_readonly_bind_mount(src) || is_under_readonly_bind_mount(dst))
        return _EROFS;
    char host_src[PATH_MAX], host_dst[PATH_MAX];
    bool src_hook = false, dst_hook = false;
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int src_tr = bind_translate(src, host_src, sizeof(host_src), &src_hook, NULL);
    int dst_tr = bind_translate(dst, host_dst, sizeof(host_dst), &dst_hook, NULL);
    if (src_tr < 0)
        return src_tr;
    if (dst_tr < 0)
        return dst_tr;
    bool src_bind = src_tr > 0, dst_bind = dst_tr > 0;
    if (src_bind != dst_bind || src_hook != dst_hook)
        return _EXDEV;
    /* [FEAT-261116-11] Delete guard: a rename destroys something only when
     * its destination exists and is another file than the source (onto a
     * hard link of itself it is a no-op). Moving a file - destination free -
     * is never asked about. As in fakefs_unlink, nothing has changed yet. */
    if (src_bind && guard_wanted(src_hook)) {
        struct stat dst_st, src_st;
        if (lstat(host_dst, &dst_st) == 0 &&
            !(lstat(host_src, &src_st) == 0 && src_st.st_dev == dst_st.st_dev &&
              src_st.st_ino == dst_st.st_ino)) {
            int g = guard_ask(FAKEFS_GUARD_OP_REPLACE, dst, host_dst, host_src,
                              S_ISDIR(dst_st.st_mode), dst_hook);
            if (g < 0)
                return g;
            if (g & GUARD_WAITED) {
                int e;
                if ((e = guard_same_place(src, host_src, src_hook)) < 0)
                    return e;
                if ((e = guard_same_place(dst, host_dst, dst_hook)) < 0)
                    return e;
            }
            /* The file about to be replaced goes to the host first; the rename
             * below then lands on a free name (or replaces, if not taken). */
            if (g & GUARD_TRASH) {
                int c = guard_commit(dst_hook ? NULL : fs, FAKEFS_GUARD_OP_REPLACE, dst, host_dst, host_src,
                                     S_ISDIR(dst_st.st_mode), dst_hook);
                if (c < 0)
                    return c;
            }
        }
    }
    if (!src_bind && guard_plain_path(mount, dst, host_dst, sizeof(host_dst))) {
        /* The same question for a plain-rootfs destination under a guarded
         * prefix. The source's host path is the one under the rootfs too. */
        char root[PATH_MAX];
        struct stat dst_st, src_st;
        if (fd_host_path(mount->root_fd, root) == 0 &&
            snprintf(host_src, sizeof(host_src), "%s/%s", root, src[0] == '/' ? src + 1 : src) < (int) sizeof(host_src) &&
            lstat(host_dst, &dst_st) == 0 &&
            !(lstat(host_src, &src_st) == 0 && src_st.st_dev == dst_st.st_dev &&
              src_st.st_ino == dst_st.st_ino)) {
            int g = guard_ask_plain(FAKEFS_GUARD_OP_REPLACE, dst, host_dst, host_src, S_ISDIR(dst_st.st_mode));
            if (g < 0)
                return g;
            if (g & GUARD_TRASH) {
                int c = guard_commit(fs, FAKEFS_GUARD_OP_REPLACE, dst, host_dst, host_src, S_ISDIR(dst_st.st_mode), false);
                if (c < 0)
                    return c;
            }
        }
    }
    if (src_hook) {
        if (rename(host_src, host_dst) < 0)
            return errno_map();
        fakefs_record_change(dst, FAKEFS_CHANGE_OP_RENAME);
        return 0;
    }
    /* [T-ish-bind-host-op-unlocked] Host call first, outside fs->lock. */
    if (src_bind && rename(host_src, host_dst) < 0)
        return errno_map();
    struct path_lock pl;
    if (!src_bind) {
        pl = path_lock2(src, dst);
        struct ish_stat ishstat;
        db_begin_read(fs);
        bool is_file = path_read_stat(fs, src, &ishstat, NULL) && !S_ISDIR(ishstat.mode);
        db_commit(fs);
        if (!is_file) {
            path_unlock(fs, pl);
            pl = path_lock_all();
        }
    }
    db_begin_write(fs);
    // [T-ish-inode-orphan-pending] `update or replace` overwrites dst's
    // paths row, so the inode dst pointed at loses its last path. Give it
    // the treatment unlink gives — cleanup now if closed, at last close if
    // open — instead of relying on the (now removed) unconditional cleanup
    // at every close, which only ever caught the open case anyway.
    inode_t replaced_ino = path_get_inode(fs, dst);
    inode_t src_ino = path_get_inode(fs, src);
    if (src_ino != 0 && replaced_ino == src_ino) {
        // two names of one file: nothing happens, and both stay
        db_rollback(fs);
        if (!src_bind)
            path_unlock(fs, pl);
        return 0;
    }
    path_rename(fs, src, dst);
    if (replaced_ino != 0)
        inode_note_orphan(fs, replaced_ino);
    if (!src_bind) {
        int err = realfs.rename(mount, src, dst);
        if (err < 0) {
            db_rollback(fs);
            path_unlock(fs, pl);
            return err;
        }
    }
    db_commit(fs);
    if (!src_bind)
        path_unlock(fs, pl);
    if (src_bind)
        fakefs_record_change(dst, FAKEFS_CHANGE_OP_RENAME);
    if (replaced_ino != 0)
        inode_check_orphaned(mount, replaced_ino);
    return 0;
}

static int fakefs_symlink(struct mount *mount, const char *target, const char *link) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(link))
        return _EROFS;
    /* fakefs's symlink model stores the target in a regular file plus an
     * S_IFLNK mode bit in meta.db. Hook-routed paths bypass meta.db, so
     * that representation can't round-trip. Reject the request rather
     * than creating a regular file that future stat/readlink can't
     * recognize as a symlink. */
    char host_chk[PATH_MAX];
    bool _vh = false;
    bool link_bind = bind_mount_translate_path_ex(link, host_chk, sizeof(host_chk), &_vh);
    if (link_bind && _vh)
        return _EPERM;
    // [T-ish-bind-path-overflow] The file below is made through the rootfs
    // link to the mount, which has no such limit: it would get its full
    // name, one that no later open or stat of it could reach.
    if (link_bind && bind_mount_is_path_too_long(host_chk))
        return _ENAMETOOLONG;
    struct path_lock pl;
    if (!link_bind)
        pl = path_lock(link);
    // create a file containing the target
    int fd = openat(mount->root_fd, fix_path(link), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) {
        int err = errno_map();
        if (!link_bind)
            path_unlock(fs, pl);
        return err;
    }
    ssize_t res = write(fd, target, strlen(target));
    close(fd);
    if (res < 0) {
        int err = errno_map();
        unlinkat(mount->root_fd, fix_path(link), 0);
        if (!link_bind)
            path_unlock(fs, pl);
        return err;
    }

    // customize the stat info so it looks like a link
    struct ish_stat ishstat;
    ishstat.mode = S_IFLNK | 0777; // symlinks always have full permissions
    ishstat.uid = current->euid;
    ishstat.gid = current->egid;
    ishstat.rdev = 0;
    db_begin_write(fs);
    path_create(fs, link, &ishstat);
    db_commit(fs);
    if (!link_bind)
        path_unlock(fs, pl);
    return 0;
}

static int fakefs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    // [T-ish-bind-path-overflow] As for symlink.
    char host_chk[PATH_MAX];
    if (bind_mount_translate_path(path, host_chk, sizeof(host_chk)) && bind_mount_is_path_too_long(host_chk))
        return _ENAMETOOLONG;
    mode_t_ real_mode = 0666;
    // A named pipe is only a name, too: fs/fifo.h.
    if (S_ISBLK(mode) || S_ISCHR(mode) || S_ISSOCK(mode) || S_ISFIFO(mode))
        real_mode |= S_IFREG;
    else
        real_mode |= mode & S_IFMT;
    bool under_bind = is_under_bind_mount(path);
    struct path_lock pl;
    if (!under_bind)
        pl = path_lock(path);
    int err = realfs.mknod(mount, path, real_mode, 0);
    if (err < 0 && err != _EEXIST) {
        if (!under_bind)
            path_unlock(fs, pl);
        return err;
    }
    db_begin_write(fs);
    struct ish_stat stat;
    stat.mode = mode;
    stat.uid = current->euid;
    stat.gid = current->egid;
    stat.rdev = 0;
    if (S_ISBLK(mode) || S_ISCHR(mode))
        stat.rdev = dev;
    err = path_get_inode(fs, path) != 0 ? _EEXIST : 0;
    if (err == 0)
        path_create(fs, path, &stat);
    db_commit(fs);
    if (!under_bind)
        path_unlock(fs, pl);
    return err;
}

/* [FIX-261119-LP-W] A meta.db row that says "folder" where the host has a
 * file, or "file" where it has a folder, is wrong wherever it is: fakefs
 * keeps folders and regular files as the same kind on the host (only
 * symlinks, devices and fifos differ, and are left alone). Builds that cut
 * long bind host paths (INV-261119-LP) left such rows behind - a cut write
 * that hit a folder recorded the long name as a folder - and kept those
 * names unusable after the fix. The host's kind wins, and the row is
 * rewritten once. `host_mode` is the host's mode (0: not known). Called
 * where the host was asked anyway: no extra system call. */
static void heal_row_kind(struct fakefs_db *fs, inode_t inode, struct ish_stat *row, mode_t_ host_mode) {
    mode_t_ want;
    if (S_ISDIR(row->mode) && S_ISREG(host_mode))
        want = S_IFREG | 0644;
    else if (S_ISREG(row->mode) && S_ISDIR(host_mode))
        want = S_IFDIR | 0755;
    else
        return;
    BIND_LOG("fakefs: inode %llu was 0%o in meta.db and 0%o on the host - row repaired\n",
             (unsigned long long) inode, row->mode, want);
    row->mode = want;
    db_begin_write(fs);
    inode_write_stat(fs, inode, row);
    db_commit(fs);
}

static int fakefs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat) {
    ISH_SIGNPOST_SCOPE_BEGIN(fs, "fakefs_stat", _fs_spid);
    struct fakefs_db *fs = &mount->fakefs;
    /* Hook-routed paths bypass meta.db (see fakefs_open). Stat directly
     * against the host file; synthesize mode bits from host's. */
    char host_abs[PATH_MAX];
    bool via_hook = false;
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int tr = bind_translate(path, host_abs, sizeof(host_abs), &via_hook, NULL);
    if (tr < 0) {
        ISH_SIGNPOST_SCOPE_END(fs, "fakefs_stat", _fs_spid);
        return tr;
    }
    if (tr > 0 && via_hook) {
        struct stat host_stat;
        if (stat(host_abs, &host_stat) < 0) {
            ISH_SIGNPOST_SCOPE_END(fs, "fakefs_stat", _fs_spid);
            return errno_map();
        }
        memset(fake_stat, 0, sizeof(*fake_stat));
        /* Must match what fakefs_fstat gets via realfs.fstat/copy_stat, or
         * coreutils' psame_inode(stat, fstat) sees dev mismatch and reports
         * "file was replaced while being copied". */
        fake_stat->dev = dev_fake_from_real(host_stat.st_dev);
        fake_stat->inode = (ino_t)host_stat.st_ino;
        fake_stat->nlink = host_stat.st_nlink;
        fake_stat->blksize = host_stat.st_blksize;
        /* [T-ish-hook-mode] The host file's bits ARE the mode of a
         * hook-routed path (no meta.db row). Forcing 0644 here dropped every
         * chmod: `chmod +x` reached the host file, then exec read 0644 back
         * and failed with EACCES. */
        fake_stat->mode = host_stat.st_mode & (S_IFMT | 07777);
        fake_stat->uid = 0;
        fake_stat->gid = 0;
        fake_stat->size = host_stat.st_size;
        fake_stat->blocks = host_stat.st_blocks;
        fake_stat->mtime = host_stat.st_mtimespec.tv_sec;
        fake_stat->mtime_nsec = host_stat.st_mtimespec.tv_nsec;
        fake_stat->atime = host_stat.st_atimespec.tv_sec;
        fake_stat->atime_nsec = host_stat.st_atimespec.tv_nsec;
        fake_stat->ctime = host_stat.st_ctimespec.tv_sec;
        fake_stat->ctime_nsec = host_stat.st_ctimespec.tv_nsec;
        ISH_SIGNPOST_SCOPE_END(fs, "fakefs_stat", _fs_spid);
        return 0;
    }
    db_begin_read(fs);
    struct ish_stat ishstat;
    ino_t inode;
    if (!path_read_stat(fs, path, &ishstat, &inode)) {
        db_rollback(fs);
        /* Auto-create for bind-mounted paths */
        if (is_under_bind_mount(path)) {
            uint32_t seen_host_mode = 0;
            inode = bind_mount_ensure_inode_mode(fs, mount, path, &seen_host_mode);
            if (inode != 0) {
                db_begin_read(fs);
                path_read_stat(fs, path, &ishstat, &inode);
                db_commit(fs);
                int err = realfs.stat(mount, path, fake_stat);
                if (err < 0)
                    return err;
                fake_stat->inode = inode;
                // [T-ish-bind-host-mode] The mode ensure_inode just read from
                // the host: it follows a symbolic link, as every later stat of
                // this path does, where realfs.stat above reports the link
                // itself. (0: another task made the row first; realfs's will do.)
                bind_mount_report_mode(fake_stat, ishstat.mode, ishstat.rdev,
                                       seen_host_mode != 0 ? seen_host_mode : fake_stat->mode);
                fake_stat->uid = ishstat.uid;
                fake_stat->gid = ishstat.gid;
                return 0;
            }
            // [T-ish-bind-path-overflow] Not "no such file": a path whose
            // host form does not fit. Only on this failure path.
            char too_long_chk[PATH_MAX];
            if (bind_mount_translate_path(path, too_long_chk, sizeof(too_long_chk)) &&
                bind_mount_is_path_too_long(too_long_chk))
                return _ENAMETOOLONG;
        }
        return _ENOENT;
    }
    int err;
    char host_stat_path[PATH_MAX];
    bool under_bind = false;
    uint32_t host_mode = 0;
    if (bind_mount_translate_path(path, host_stat_path, sizeof(host_stat_path))) {
        /* For bind-mounted paths, stat the host path directly to avoid
         * AT_SYMLINK_NOFOLLOW returning symlink stats instead of dir stats.
         * [T-ish-bind-host-op-unlocked] The meta.db row is already read;
         * release fs->lock before touching the host (File Provider paths). */
        db_commit(fs);
        struct stat real_stat;
        if (stat(host_stat_path, &real_stat) < 0)
            return errno_map();
        host_mode = S_ISDIR(real_stat.st_mode) ? S_IFDIR : S_ISREG(real_stat.st_mode) ? S_IFREG : 0;
        /* Everything realfs.stat would fill in (inode, mode and owner come
         * from meta.db below). dev above all: it must be what fstat reports
         * for the same file, or coreutils' same-inode check on a file it
         * just opened says "file was replaced while being copied". */
        fake_stat->dev = dev_fake_from_real(real_stat.st_dev);
        fake_stat->size = real_stat.st_size;
        fake_stat->nlink = real_stat.st_nlink;
        fake_stat->blksize = real_stat.st_blksize;
        fake_stat->blocks = real_stat.st_blocks;
        fake_stat->atime = real_stat.st_atimespec.tv_sec;
        fake_stat->atime_nsec = real_stat.st_atimespec.tv_nsec;
        fake_stat->mtime = real_stat.st_mtimespec.tv_sec;
        fake_stat->mtime_nsec = real_stat.st_mtimespec.tv_nsec;
        fake_stat->ctime = real_stat.st_ctimespec.tv_sec;
        // [T-ish-bind-host-mode] The mode of the host file this stat just read.
        under_bind = true;
        host_mode = real_stat.st_mode;
        fake_stat->ctime_nsec = real_stat.st_ctimespec.tv_nsec;
        err = 0;
    } else {
        // Without fs->lock, which would keep every other lookup waiting for
        // a slow disk. The row and the file go together if the path still is
        // that inode afterwards; if it was replaced meanwhile, once more with
        // the lock.
        if (fake_links_has(fs, inode)) {
            err = fake_links_stat(mount, inode, fake_stat);
            goto have_stat;
        }
        db_commit(fs);
        err = realfs.stat(mount, path, fake_stat);
        db_begin_read(fs);
        inode_t now;
        if (path_get_inode(fs, path) != inode) {
            if (!path_read_stat(fs, path, &ishstat, &now)) {
                db_commit(fs);
                return _ENOENT;
            }
            inode = now;
            err = realfs.stat(mount, path, fake_stat);
        }
have_stat:;
        db_commit(fs);
        host_mode = fake_stat->mode;
    }
    if (err < 0)
        return err;
    heal_row_kind(fs, inode, &ishstat, host_mode);
    fake_stat->inode = inode;
    if (under_bind) {
        bind_mount_report_mode(fake_stat, ishstat.mode, ishstat.rdev, host_mode);
    } else {
        fake_stat->mode = ishstat.mode;
        fake_stat->rdev = ishstat.rdev;
    }
    fake_stat->uid = ishstat.uid;
    fake_stat->gid = ishstat.gid;
    ISH_SIGNPOST_SCOPE_END(fs, "fakefs_stat", _fs_spid);
    return 0;
}

static int fakefs_fstat(struct fd *fd, struct statbuf *fake_stat) {
    struct fakefs_db *fs = &fd->mount->fakefs;
    int err = realfs.fstat(fd, fake_stat);
    if (err < 0)
        return err;
    if (!fd->fake_via_hook && fake_links_has(fs, fd->fake_inode)) {
        db_begin_read(fs);
        fake_stat->nlink = fake_links_count(fs, fd->fake_inode);
        db_commit(fs);
    }
    // [T-ish-hook-fd-meta] fake_inode of a hook-routed fd is the host inode.
    // Looking it up in meta.db found whatever unrelated row happened to carry
    // that number: a file in /var/minis/workspace whose host inode matched
    // /dev/null's row fstat'ed as a character device and read back 0 bytes.
    // Same answer as fakefs_stat gives for the path.
    if (fd->fake_via_hook) {
        fake_stat->mode &= S_IFMT | 07777;
        fake_stat->uid = 0;
        fake_stat->gid = 0;
        fake_stat->rdev = 0;
        return 0;
    }
    // [T-ish-exec-fewer-meta-txns] The row fakefs_open read a moment ago,
    // consumed once (see struct fd).
    if (fd->fake_open_stat.valid) {
        fd->fake_open_stat.valid = false;
        if ((S_ISDIR(fd->fake_open_stat.mode) && S_ISREG(fake_stat->mode)) ||
            (S_ISREG(fd->fake_open_stat.mode) && S_ISDIR(fake_stat->mode))) {
            /* [FIX-261119-LP-W] A wrong kind: the full row, repaired. */
            struct ish_stat row = {.mode = fd->fake_open_stat.mode, .uid = fd->fake_open_stat.uid,
                                   .gid = fd->fake_open_stat.gid, .rdev = fd->fake_open_stat.rdev};
            heal_row_kind(fs, fd->fake_inode, &row, fake_stat->mode);
            fd->fake_open_stat.mode = row.mode;
        }
        fake_stat->inode = fd->fake_inode;
        // [T-ish-bind-host-mode] fake_stat->mode is the host's (realfs.fstat above).
        if (fd->fake_via_bind) {
            bind_mount_report_mode(fake_stat, fd->fake_open_stat.mode, fd->fake_open_stat.rdev, fake_stat->mode);
        } else {
            fake_stat->mode = fd->fake_open_stat.mode;
            fake_stat->rdev = fd->fake_open_stat.rdev;
        }
        fake_stat->uid = fd->fake_open_stat.uid;
        fake_stat->gid = fd->fake_open_stat.gid;
        return 0;
    }
    db_begin_read(fs);
    struct ish_stat ishstat;
    if (!inode_read_stat_if_exist(fs, fd->fake_inode, &ishstat)) {
        db_rollback(fs);
        /* meta.db row missing. If the fd's path resolves through the
         * path-translate hook, the missing row is by design (hook-routed
         * paths bypass meta.db, see fakefs_open). Trust the realfs.fstat
         * result and synthesize sensible mode bits. Otherwise propagate the
         * ENOENT so unrelated bugs aren't masked. */
        char fd_path[MAX_PATH];
        if (realfs_getpath(fd, fd_path) == 0) {
            char host_chk[PATH_MAX];
            bool via_hook = false;
            if (bind_mount_translate_path_ex(fd_path, host_chk, sizeof(host_chk), &via_hook) && via_hook) {
                fake_stat->mode &= S_IFMT | 07777;
                fake_stat->uid = 0;
                fake_stat->gid = 0;
                fake_stat->rdev = 0;
                return 0;
            }
        }
        // An unlinked file that is still open: another ish that started on
        // this rootfs took its row for one a dead process left behind
        // (fake_db_init). What is lost is only what chmod and chown set.
        if (fake_stat->nlink == 0) {
            fake_stat->mode = (fake_stat->mode & S_IFMT) | 0600;
            fake_stat->uid = current->euid;
            fake_stat->gid = current->egid;
            fake_stat->rdev = 0;
            fake_stat->inode = fd->fake_inode;
            return 0;
        }
        return _ENOENT;
    }
    db_commit(fs);
    heal_row_kind(fs, fd->fake_inode, &ishstat, fake_stat->mode);
    fake_stat->inode = fd->fake_inode;
    if (fd->fake_via_bind) {
        bind_mount_report_mode(fake_stat, ishstat.mode, ishstat.rdev, fake_stat->mode);
    } else {
        fake_stat->mode = ishstat.mode;
        fake_stat->rdev = ishstat.rdev;
    }
    fake_stat->uid = ishstat.uid;
    fake_stat->gid = ishstat.gid;
    return 0;
}

/* [T-ish-bind-host-mode] The guest chose this mode: from now on the row,
 * not the host file, says what it is (see bind_mount_report_mode). */
static void bind_mount_mark_mode_set(struct ish_stat *ishstat, struct attr attr) {
    if (attr.type == attr_mode && bind_mount_mode_rule_applies(ishstat->mode))
        ishstat->rdev = FAKEFS_BIND_MODE_SET;
}

static void fake_stat_setattr(struct ish_stat *ishstat, struct attr attr) {
    switch (attr.type) {
        case attr_uid:
            ishstat->uid = attr.uid;
            break;
        case attr_gid:
            ishstat->gid = attr.gid;
            break;
        case attr_mode:
            ishstat->mode = (ishstat->mode & S_IFMT) | (attr.mode & ~S_IFMT);
            break;
        case attr_size:
            die("attr_size should be handled by realfs");
    }
}

static int fakefs_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    /* Hook-routed paths bypass meta.db (see fakefs_open). Apply size and
     * mode/owner changes directly on the host abs path; ignore the meta.db
     * side. For non-size attrs we use host syscalls so callers get a real
     * effect (or a real EPERM) rather than silent no-op or a meta.db die. */
    char host_abs_chk[PATH_MAX];
    bool _via_hook = false;
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int tr = bind_translate(path, host_abs_chk, sizeof(host_abs_chk), &_via_hook, NULL);
    if (tr < 0)
        return tr;
    if (tr > 0 && _via_hook) {
        int err = 0;
        switch (attr.type) {
            case attr_size:
                if (truncate(host_abs_chk, attr.size) < 0)
                    return errno_map();
                return 0;
            case attr_mode:
                if (chmod(host_abs_chk, attr.mode) < 0)
                    return errno_map();
                return 0;
            case attr_uid:
            case attr_gid:
                /* iSH runs as a non-root iOS app; host chown will EPERM.
                 * Match realfs_setattr's silent-on-EPERM behaviour. */
                return 0;
            default:
                return 0;
        }
        (void)err;
    }
    if (attr.type == attr_size)
        return realfs.setattr(mount, path, attr);
    db_begin_read(fs);
    struct ish_stat ishstat;
    ino_t inode;
    if (!path_read_stat(fs, path, &ishstat, &inode)) {
        db_rollback(fs);
        /* Auto-create for bind-mounted paths */
        if (is_under_bind_mount(path)) {
            inode = bind_mount_ensure_inode(fs, mount, path);
            if (inode != 0) {
                db_begin_read(fs);
                path_read_stat(fs, path, &ishstat, &inode);
                fake_stat_setattr(&ishstat, attr);
                bind_mount_mark_mode_set(&ishstat, attr);
                inode_write_stat(fs, inode, &ishstat);
                db_commit(fs);
                return 0;
            }
        }
        return _ENOENT;
    }
    struct ish_stat before = ishstat;
    fake_stat_setattr(&ishstat, attr);
    if (is_under_bind_mount(path))
        bind_mount_mark_mode_set(&ishstat, attr);
    // (tar, npm and cp set the owner and mode a file already has)
    if (memcmp(&ishstat, &before, sizeof(before)) != 0)
        inode_write_stat(fs, inode, &ishstat);
    db_commit(fs);
    return 0;
}

static int fakefs_fsetattr(struct fd *fd, struct attr attr) {
    struct fakefs_db *fs = &fd->mount->fakefs;
    if (attr.type == attr_size)
        return realfs.fsetattr(fd, attr);
    /* If this fd was opened on a hook-routed path, its fake_inode is the
     * host inode and won't be in meta.db. Detect that by probing meta.db;
     * if absent, apply attr directly to the host fd. */
    // [T-ish-hook-fd-meta] Never probe meta.db with a host inode number: a
    // collision made fchmod rewrite an unrelated row's mode.
    struct ish_stat ishstat;
    bool in_meta = false;
    if (!fd->fake_via_hook) {
        db_begin_read(fs);
        in_meta = inode_read_stat_if_exist(fs, fd->fake_inode, &ishstat);
        db_commit(fs);
    }
    if (!in_meta) {
        switch (attr.type) {
            case attr_mode:
                if (fchmod(fd->real_fd, attr.mode) < 0)
                    return errno_map();
                return 0;
            case attr_uid:
            case attr_gid:
                return 0;  /* host EPERM expected; ignore (matches realfs) */
            default:
                return 0;
        }
    }
    // nothing to write if the file has that owner or mode already; if it has
    // not, what is there is read again with the write (another task may have
    // changed the rest)
    struct ish_stat before = ishstat;
    fake_stat_setattr(&ishstat, attr);
    if (fd->fake_via_bind)
        bind_mount_mark_mode_set(&ishstat, attr);
    if (memcmp(&ishstat, &before, sizeof(before)) == 0)
        return 0;
    db_begin_write(fs);
    if (inode_read_stat_if_exist(fs, fd->fake_inode, &ishstat)) {
        fake_stat_setattr(&ishstat, attr);
        if (fd->fake_via_bind)
            bind_mount_mark_mode_set(&ishstat, attr);
        inode_write_stat(fs, fd->fake_inode, &ishstat);
    }
    db_commit(fs);
    return 0;
}

static int fakefs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    struct fakefs_db *fs = &mount->fakefs;
    if (is_under_readonly_bind_mount(path))
        return _EROFS;
    char host_abs[PATH_MAX];
    bool via_hook = false;
    /* [FIX-261119-LP-W] A host path that does not fit is an error, never a cut path. */
    int tr = bind_translate(path, host_abs, sizeof(host_abs), &via_hook, NULL);
    if (tr < 0)
        return tr;
    bool via_bind = tr > 0;
    if (via_hook) {
        if (mkdir(host_abs, 0777) < 0)
            return errno_map();
        fakefs_record_change(path, FAKEFS_CHANGE_OP_WRITE);
        return 0;
    }
    /* [T-ish-bind-host-op-unlocked] Host call first, outside fs->lock. */
    if (via_bind && mkdir(host_abs, 0777) < 0)
        return errno_map();
    struct ish_stat ishstat;
    ishstat.mode = mode | S_IFDIR;
    ishstat.uid = current->euid;
    ishstat.gid = current->egid;
    ishstat.rdev = 0;
    struct path_lock pl;
    if (!via_bind) {
        pl = path_lock(path);
        int err = realfs.mkdir(mount, path, 0777);
        if (err < 0) {
            path_unlock(fs, pl);
            return err;
        }
    }
    db_begin_write(fs);
    path_create(fs, path, &ishstat);
    db_commit(fs);
    if (!via_bind)
        path_unlock(fs, pl);
    if (via_bind)
        fakefs_record_change(path, FAKEFS_CHANGE_OP_WRITE);
    return 0;
}

static ssize_t file_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    // broken symlinks can't be included in an iOS app or else Xcode craps out
    int fd = openat(mount->root_fd, fix_path(path), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return errno_map();
    int err = read(fd, buf, bufsize);
    close(fd);
    if (err < 0)
        return errno_map();
    return err;
}

static ssize_t fakefs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_read(fs);
    struct ish_stat ishstat;
    inode_t inode;
    if (!path_read_stat(fs, path, &ishstat, &inode)) {
        db_rollback(fs);
        return _ENOENT;
    }
    if (!S_ISLNK(ishstat.mode)) {
        db_rollback(fs);
        return _EINVAL;
    }
    // One with several names may be a symbolic link of the host's, into "links".
    ssize_t err = fake_links_has(fs, inode) ? _EINVAL : realfs.readlink(mount, path, buf, bufsize);
    if (err == _EINVAL)
        err = file_readlink(mount, path, buf, bufsize);
    db_commit(fs);
    return err;
}

/* [FIX-261119-W] The guest paths fakefs builds are kernel paths: MAX_PATH
 * is kernel/fs.h's 4096, which realfs_getpath fills up to. Windows' own
 * MAX_PATH is 260; should a header ever bring it in first, a path under a
 * mounted user folder (AppData\Local\Packages\...) would overrun the
 * buffer below - fail the build instead. */
_Static_assert(MAX_PATH >= 4096, "fakefs path buffers need the kernel's MAX_PATH (4096), not Windows' 260");

static int fakefs_readdir(struct fd *fd, struct dir_entry *entry) {
    assert(fd->ops == &fakefs_fdops);
    int res;
retry:
    res = realfs_fdops.readdir(fd, entry);
    if (res <= 0)
        return res;

    // this is annoying -- so the directory's own path is asked of the host
    // (F_GETPATH) once a listing, not once an entry: python's start-up lists
    // its path entries over and over
    char entry_path[MAX_PATH + 1];
    uint64_t gen = atomic_load_explicit(&fakefs_rename_gen, memory_order_acquire);
    char *cached = __atomic_load_n(&fd->dir_path, __ATOMIC_ACQUIRE);
    if (cached == NULL) {
        char *fresh = calloc(1, MAX_PATH + 1);
        if (fresh != NULL) {
            char *expect = NULL;
            if (__atomic_compare_exchange_n(&fd->dir_path, &expect, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                cached = fresh;
            else {
                free(fresh);
                cached = expect;
            }
        }
    }
    if (cached != NULL && (cached[0] == '\0' || fd->dir_path_gen != gen)) {
        if (realfs_getpath(fd, cached) < 0)
            cached[0] = '\0';
        cached[MAX_PATH] = '\0';
        fd->dir_path_gen = gen;
    }
    if (cached != NULL) {
        memcpy(entry_path, cached, MAX_PATH + 1);
    } else if (realfs_getpath(fd, entry_path) < 0) {
        entry_path[0] = '\0';
    }
    entry_path[MAX_PATH] = '\0';

    /* [T-ios-log-verbose-tier] Per-ENTRY trace, gated on the app's Verbose
     * level. Unconditional it produced 1.68 M lines / 183 MB in one day from
     * only 549 distinct paths — one line per directory entry, "." and ".."
     * included. Still valuable when chasing a bind-mount bug, so it is kept
     * behind the gate rather than deleted. */
    if (ish_verbose_trace_enabled &&
        (strstr(entry_path, "minis") != NULL || strstr(entry_path, "Library/MinisChat") != NULL))
        fprintf(stderr, "fakefs_readdir: getpath=\"%s\" entry=\"%s\"\n", entry_path, entry->name);

    if (strcmp(entry->name, "..") == 0) {
        char *slash = strrchr(entry_path, '/');
        if (slash != NULL)
            *slash = '\0';
    } else if (strcmp(entry->name, ".") != 0) {
        // [T-ish-bind-path-overflow] A name that does not fit behind its
        // directory's path has no path the guest could use: leave it out
        // rather than write past the buffer.
        if (strlen(entry_path) + 1 + strlen(entry->name) >= sizeof(entry_path))
            goto retry;
        strcat(entry_path, "/");
        strcat(entry_path, entry->name);
    }

    /* Hook-routed entries are not in meta.db by design (see fakefs_open).
     * Keep the inode that realfs_readdir gave us (it came straight from the
     * host directory, so it's stable for the duration of the open fd). */
    char host_check[PATH_MAX];
    bool entry_via_hook = false;
    /* [FIX-261119-LP-W] An entry whose host path does not fit cannot be
     * looked at: skipped, as an entry with no inode is below. */
    if (bind_translate(entry_path, host_check, sizeof(host_check), &entry_via_hook, NULL) < 0)
        goto retry;
    if (entry_via_hook) {
        return res;
    }

    struct fakefs_db *fs = &fd->mount->fakefs;
    db_begin_read(fs);
    entry->inode = path_get_inode(fs, entry_path);
    db_commit(fs);

    if (entry->inode == 0) {
        /* Auto-create for bind-mounted paths */
        if (is_under_bind_mount(entry_path)) {
            entry->inode = bind_mount_ensure_inode(fs, fd->mount, entry_path);
        }
        /* Still no inode? Skip this entry to avoid crashes */
        if (entry->inode == 0)
            goto retry;
    }
    return res;
}

/* [T-ish-hook-utime] realfs_utime resolves the guest path under the rootfs
 * root. For a hook-routed path that walks data/var/minis/<bucket>, the app's
 * file-browser symlink, which points at whichever session the UI showed last,
 * not at the calling task's session: the timestamps landed on another
 * session's file of the same name, or failed with ENOENT (shutil.copy2,
 * `cp -p`, `touch -d`, tar extract). Go to the host path the hook chose, as
 * open/stat/setattr already do. */
static int fakefs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    char host_abs[PATH_MAX];
    bool via_hook = false;
    if (bind_mount_translate_path_ex(path, host_abs, sizeof(host_abs), &via_hook) && via_hook) {
        struct timespec times[2] = {atime, mtime};
        if (utimensat(AT_FDCWD, host_abs, times, 0) < 0)
            return errno_map();
        return 0;
    }
    return realfs_utime(mount, path, atime, mtime);
}

static struct fd_ops fakefs_fdops;
static void __attribute__((constructor)) init_fake_fdops() {
    fakefs_fdops = realfs_fdops;
    fakefs_fdops.readdir = fakefs_readdir;
}

/* ===== Public Bind Mount API ===== */

/* Create a relative symlink at root_fd/host_link -> host_path.
 * Computes a relative target so openat() can follow the symlink
 * without escaping the sandbox (absolute symlinks fail on iOS). */
static int create_relative_symlink(int root_fd, const char *host_link,
                                    const char *host_path) {
    /* Get the absolute path of root_fd (F_GETPATH resolves symlinks,
     * e.g. /var -> /private/var on iOS) */
    char root_abs[PATH_MAX];
    if (fd_host_path(root_fd, root_abs) != 0) {
        fprintf(stderr, "create_relative_symlink: F_GETPATH failed\n");
        /* Fall back to absolute symlink */
        return symlinkat(host_path, root_fd, host_link);
    }

    /* Resolve host_path too, so both paths use the same prefix
     * (e.g. both /private/var/... instead of mixing /var/... and /private/var/...) */
    char host_real[PATH_MAX];
    if (realpath(host_path, host_real) == NULL) {
        fprintf(stderr, "create_relative_symlink: realpath(%s) failed, falling back\n", host_path);
        return symlinkat(host_path, root_fd, host_link);
    }

    /* Build the absolute path of the symlink's parent directory */
    char link_abs[PATH_MAX];
    // [T-ish-bind-path-overflow] A cut-off parent would give a link that
    // points somewhere else.
    if (snprintf(link_abs, sizeof(link_abs), "%s/%s", root_abs, host_link) >= (int) sizeof(link_abs)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    /* Strip the last component to get the parent dir */
    char *last_slash = strrchr(link_abs, '/');
    if (last_slash) *last_slash = '\0';

    /* Compute relative path from link parent dir to host_path */
    char rel_target[PATH_MAX];
    if (compute_relative_path(link_abs, host_real, rel_target, sizeof(rel_target)) < 0) {
        errno = ENAMETOOLONG;
        return -1;
    }

    BIND_LOG("create_relative_symlink: \"%s\" -> \"%s\" (relative: \"%s\")\n",
            host_link, host_path, rel_target);

    return symlinkat(rel_target, root_fd, host_link);
}

/* Recursively remove a directory tree relative to dir_fd.
 * Handles non-empty directories that unlinkat(AT_REMOVEDIR) can't delete. */
static void remove_tree_at(int dir_fd, const char *path) {
    int fd = openat(dir_fd, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        /* Not a directory or doesn't exist — try plain unlink */
        unlinkat(dir_fd, path, 0);
        return;
    }
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        unlinkat(dir_fd, path, 0);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        if (ent->d_type == DT_DIR) {
            remove_tree_at(dirfd(dir), ent->d_name);
        } else {
            unlinkat(dirfd(dir), ent->d_name, 0);
        }
    }
    closedir(dir); /* also closes fd */
    unlinkat(dir_fd, path, AT_REMOVEDIR);
}

/* Whether the link at root_fd/host_link already leads to host_path. */
static bool bind_link_matches(int root_fd, const char *host_link, const char *host_path) {
    char root_abs[PATH_MAX], link_abs[PATH_MAX], a[PATH_MAX], b[PATH_MAX];
    if (fd_host_path(root_fd, root_abs) != 0)
        return false;
    if (!fits_snprintf(link_abs, sizeof(link_abs), "%s/%s", root_abs, host_link))
        return false;
    if (realpath(link_abs, a) == NULL || realpath(host_path, b) == NULL)
        return false;
    /* [FIX-261119-W] NTFS names are case-insensitive, and the two ends of
     * a junction can come back cased differently (C:/Users/Name vs
     * c:/users/name); a case-only difference is the same folder. Treated
     * as different, ish replaces the junction with its own symlink, which
     * needs Developer Mode, and the mount fails. */
    return host_path_eq(a, b);
}

/* Replace whatever is at host_link with a link to host_path. Several ish
 * processes share one rootfs and may bind the same path at once. A link that
 * already leads there stays: removing it would pull the mount from under a
 * command another process is running on it. And one process can create the
 * link between another's remove and create (EEXIST): fine if it leads to the
 * same place, else try again. */
static int bind_replace_link(int root_fd, const char *host_link, const char *host_path) {
    if (bind_link_matches(root_fd, host_link, host_path))
        return 0;
    int err = -1;
    for (int attempt = 0; attempt < 8; attempt++) {
        remove_tree_at(root_fd, host_link);
        err = create_relative_symlink(root_fd, host_link, host_path);
        if (err == 0 || errno != EEXIST)
            break;
        if (bind_link_matches(root_fd, host_link, host_path))
            return 0;
    }
    return err;
}

int fakefs_bind_mount(const char *linux_path, const char *host_path, bool read_only) {
    BIND_LOG("fakefs_bind_mount: ENTER linux_path=\"%s\" (len=%zu) host_path=\"%s\" (len=%zu) read_only=%d\n",
            linux_path, strlen(linux_path), host_path, strlen(host_path), read_only ? 1 : 0);

    if (g_fakefs_mount == NULL) {
        fprintf(stderr, "fakefs_bind_mount: FAIL g_fakefs_mount is NULL\n");
        return _ENODEV;
    }

    const char *fixed = fix_path(linux_path);
    BIND_LOG("fakefs_bind_mount: fix_path(\"%s\") => \"%s\" (len=%zu)\n",
            linux_path, fixed, strlen(fixed));

    /* Log root_fd info for context */
    {
        char fd_path[PATH_MAX];
        if (fd_host_path(g_fakefs_mount->root_fd, fd_path) == 0) {
            BIND_LOG("fakefs_bind_mount: root_fd=%d path=\"%s\"\n",
                    g_fakefs_mount->root_fd, fd_path);
        } else {
            fprintf(stderr, "fakefs_bind_mount: root_fd=%d (F_GETPATH failed)\n",
                    g_fakefs_mount->root_fd);
        }
    }

    /* Verify host path exists (directory or regular file) */
    struct stat st;
    if (stat(host_path, &st) < 0) {
        fprintf(stderr, "fakefs_bind_mount: FAIL host_path does not exist\n");
        return _ENOENT;
    }
    bool is_file_mount = S_ISREG(st.st_mode);
    if (!S_ISDIR(st.st_mode) && !is_file_mount) {
        fprintf(stderr, "fakefs_bind_mount: FAIL host_path is neither a dir nor a regular file\n");
        return _ENOENT;
    }

    /* Resolve symlinks in host_path so it matches what F_GETPATH returns.
     * e.g. ~/Library/GroupContainersAlias/... -> ~/Library/Group Containers/... */
    char resolved_host[PATH_MAX];
    if (realpath(host_path, resolved_host) != NULL)
        host_path = resolved_host;

    // [T-ish-bind-path-overflow] The table holds both paths in PATH_MAX
    // buffers; one that does not fit was stored cut off, with the length of
    // the whole. Refuse the mount instead.
    if (strlen(host_path) >= sizeof(g_bind_mounts[0].host_path) ||
        strlen(linux_path) >= sizeof(g_bind_mounts[0].path)) {
        fprintf(stderr, "fakefs_bind_mount: FAIL path too long (host %zu, guest %zu, max %zu)\n",
                strlen(host_path), strlen(linux_path), sizeof(g_bind_mounts[0].host_path) - 1);
        return _ENAMETOOLONG;
    }

    /* Compute the meta.db mode for the top-level mount point based on whether
     * the mount is read-only and whether it's a file or directory. */
    uint32_t dir_mode = read_only ? 0555 : 0755;
    uint32_t file_mode = read_only ? 0444 : 0644;
    uint32_t top_mode = is_file_mount ? (S_IFREG | file_mode) : (S_IFDIR | dir_mode);

    /* Check if already mounted at this path — update if host_path or mode changed */
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (g_bind_mounts[i].active &&
            strcmp(g_bind_mounts[i].path, linux_path) == 0) {
            bool host_changed = strcmp(g_bind_mounts[i].host_path, host_path) != 0;
            /* Always refresh the read-only flag — the user may have flipped
             * writability in Settings without changing anything else. */
            g_bind_mounts[i].read_only = read_only;

            /* Always refresh the meta.db mode — the read-only flag may have
             * flipped even if host_path is unchanged (e.g. user toggled
             * writability in Settings). */
            {
                struct fakefs_db *fs = &g_fakefs_mount->fakefs;
                db_begin_write(fs);
                inode_t existing = path_get_inode(fs, linux_path);
                if (existing != 0) {
                    struct ish_stat prev;
                    if (inode_read_stat_if_exist(fs, existing, &prev)) {
                        prev.mode = top_mode;
                        inode_write_stat(fs, existing, &prev);
                        BIND_LOG("fakefs_bind_mount: slot[%d] updated meta.db mode to 0%o\n",
                                i, top_mode & 07777);
                    }
                } else {
                    struct ish_stat ishstat = {
                        .mode = top_mode, .uid = 0, .gid = 0, .rdev = 0
                    };
                    path_create(fs, linux_path, &ishstat);
                    BIND_LOG("fakefs_bind_mount: slot[%d] created meta.db entry with mode 0%o\n",
                            i, top_mode & 07777);
                }
                db_commit(fs);
            }

            if (!host_changed) {
                BIND_LOG("fakefs_bind_mount: slot[%d] already mounted with same host_path, mode refreshed\n", i);
                return 0;
            }
            /* host_path changed (e.g. session switch) — update slot and symlink */
            BIND_LOG("fakefs_bind_mount: slot[%d] host_path changed from \"%s\" to \"%s\"\n",
                    i, g_bind_mounts[i].host_path, host_path);
            strlcpy(g_bind_mounts[i].host_path, host_path,
                    sizeof(g_bind_mounts[i].host_path));
            g_bind_mounts[i].host_path_len = strlen(host_path);

            char host_link[PATH_MAX];
            snprintf(host_link, sizeof(host_link), "%s", fix_path(linux_path));
            BIND_LOG("fakefs_bind_mount: slot[%d] UPDATE symlink: host_link=\"%s\" -> host_path=\"%s\" (root_fd=%d)\n",
                    i, host_link, host_path, g_fakefs_mount->root_fd);
            int err = bind_replace_link(g_fakefs_mount->root_fd, host_link, host_path);
            if (err < 0) {
                fprintf(stderr, "fakefs_bind_mount: FAIL symlink \"%s\" -> \"%s\" (errno=%d)\n", host_link, host_path, errno);
                g_bind_mounts[i].active = false;
                return _EINVAL;
            }
            bind_link_record(&g_fakefs_mount->fakefs, host_link);
            return 0;
        }
    }

    /* Find a free slot */
    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (!g_bind_mounts[i].active) {
            BIND_LOG("fakefs_bind_mount: using free slot[%d]\n", i);
            strlcpy(g_bind_mounts[i].path, linux_path,
                    sizeof(g_bind_mounts[i].path));
            g_bind_mounts[i].path_len = strlen(linux_path);
            strlcpy(g_bind_mounts[i].host_path, host_path,
                    sizeof(g_bind_mounts[i].host_path));
            g_bind_mounts[i].host_path_len = strlen(host_path);
            g_bind_mounts[i].active = true;
            g_bind_mounts[i].read_only = read_only;

            /* Create symlink on host: data/<linux_path> -> <host_path>
             * First remove any existing file/dir at the path (may be non-empty) */
            char host_link[PATH_MAX];
            snprintf(host_link, sizeof(host_link), "%s", fix_path(linux_path));

            BIND_LOG("fakefs_bind_mount: slot[%d] NEW symlink: host_link=\"%s\" -> host_path=\"%s\" (root_fd=%d)\n",
                    i, host_link, host_path, g_fakefs_mount->root_fd);

            /* Replace whatever is at the path (file, symlink, or directory
             * tree) with the symlink (relative, to avoid iOS sandbox issues) */
            int err = bind_replace_link(g_fakefs_mount->root_fd, host_link, host_path);
            if (err < 0) {
                fprintf(stderr, "fakefs_bind_mount: FAIL symlink \"%s\" -> \"%s\" (errno=%d)\n", host_link, host_path, errno);
                g_bind_mounts[i].active = false;
                return _EINVAL;
            }
            bind_link_record(&g_fakefs_mount->fakefs, host_link);

            /* Verify the symlink was created correctly */
            char readbuf[PATH_MAX];
            ssize_t rlen = readlinkat(g_fakefs_mount->root_fd, host_link, readbuf, sizeof(readbuf) - 1);
            if (rlen > 0) {
                readbuf[rlen] = '\0';
                BIND_LOG("fakefs_bind_mount: slot[%d] VERIFY readlinkat(\"%s\") => \"%s\"\n", i, host_link, readbuf);
            } else {
                fprintf(stderr, "fakefs_bind_mount: slot[%d] VERIFY readlinkat(\"%s\") FAILED (errno=%d)\n", i, host_link, errno);
            }

            /* Ensure the mount point exists in meta.db (dir or file), with the
             * correct mode based on the read_only flag. If an entry already
             * exists from a previous run we rewrite the mode so the read-only
             * state always matches what Settings says. */
            struct fakefs_db *fs = &g_fakefs_mount->fakefs;
            db_begin_write(fs);
            inode_t ino = path_get_inode(fs, linux_path);
            if (ino == 0) {
                struct ish_stat ishstat = {
                    .mode = top_mode, .uid = 0, .gid = 0, .rdev = 0
                };
                path_create(fs, linux_path, &ishstat);
                BIND_LOG("fakefs_bind_mount: slot[%d] created meta.db entry for \"%s\" mode=0%o\n",
                        i, linux_path, top_mode & 07777);
            } else {
                struct ish_stat prev;
                if (inode_read_stat_if_exist(fs, ino, &prev)) {
                    prev.mode = top_mode;
                    inode_write_stat(fs, ino, &prev);
                }
                BIND_LOG("fakefs_bind_mount: slot[%d] meta.db entry refreshed for \"%s\" (inode=%lld) mode=0%o\n",
                        i, linux_path, (long long)ino, top_mode & 07777);
            }
            db_commit(fs);

            return 0;
        }
    }

    fprintf(stderr, "fakefs_bind_mount: FAIL no free slots (max=%d)\n", FAKEFS_MAX_BIND_MOUNTS);
    return _ENOMEM; /* no free slots */
}

int fakefs_bind_unmount(const char *linux_path) {
    if (g_fakefs_mount == NULL)
        return _ENODEV;

    for (int i = 0; i < FAKEFS_MAX_BIND_MOUNTS; i++) {
        if (g_bind_mounts[i].active &&
            strcmp(g_bind_mounts[i].path, linux_path) == 0) {
            g_bind_mounts[i].active = false;

            /* Remove the symlink */
            char host_link[PATH_MAX];
            snprintf(host_link, sizeof(host_link), "%s", fix_path(linux_path));
            unlinkat(g_fakefs_mount->root_fd, host_link, 0);
            bind_link_forget(&g_fakefs_mount->fakefs, host_link);

            return 0;
        }
    }

    return _ENOENT;
}

/* A bind mount's host link outlives the process that made it: with nothing
 * mounted there, it still shows the host folder at the old guest path. Its
 * target is relative, so once iOS moves the app's container (an update or
 * reinstall changes its path), the link of the old container's path reaches
 * the new container's folder, and deleting a file by an old path, as the
 * Flutter tool does with the outputs of earlier builds, deletes the live one.
 * So a mount removes the recorded links, and the host binds its folders again.
 *
 * Several ish processes may share a rootfs, and a link another one made may be
 * in use. Each holds a shared lock on bind.lock, next to meta.db, from its
 * mount until it umounts or exits; only one that finds nobody else there removes links,
 * and a process starting meanwhile waits for it. The lock is the host's, so a
 * crash releases it. On iOS the app is alone, and must not hold a file lock in
 * its shared container: it would be killed for it when suspended. */
static void remove_stale_bind_links(struct mount *mount, const char *db_path) {
    int lock_fd = -1;
    if (!FAKEFS_SOLE_PROCESS) {
        char lock_path[PATH_MAX];
        int dir_len = (int) (strrchr(db_path, '/') - db_path);
        if (snprintf(lock_path, sizeof(lock_path), "%.*s/bind.lock", dir_len, db_path) >= (int) sizeof(lock_path))
            return;
        mount->fakefs.bind_lock = lock_fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (lock_fd < 0)
            return;

        if (flock(lock_fd, LOCK_EX | LOCK_NB) < 0) {
            while (flock(lock_fd, LOCK_SH) < 0 && errno == EINTR)
                continue;
            return;
        }
    }

    if (bind_links_remove(&mount->fakefs, mount->root_fd) != SQLITE_OK)
        printk("fakefs: could not remove the links of earlier bind mounts\n");

    if (!FAKEFS_SOLE_PROCESS) {
        while (flock(lock_fd, LOCK_SH) < 0 && errno == EINTR)
            continue;
    }
}

static int fakefs_mount(struct mount *mount) {
    char db_path[PATH_MAX];
    /* [FIX-261119-LP-W] Bounded: "<root>/data" becomes "<root>/meta.db". */
    if (!fits_snprintf(db_path, sizeof(db_path), "%s", mount->source) ||
        strlen(mount->source) + strlen("meta.db") - strlen("data") >= sizeof(db_path))
        return _ENAMETOOLONG;
    char *basename = strrchr(db_path, '/') + 1;
    assert(strcmp(basename, "data") == 0);
    strcpy(basename, "meta.db");

    // do this now so rebuilding can use root_fd
    int err = realfs.mount(mount);
    if (err < 0)
        return err;

    fake_links_probe(mount);
    err = fake_db_init(&mount->fakefs, db_path, mount->root_fd);
    if (err < 0)
        return err;
    err = fake_links_init(mount);
    if (err < 0)
        return err;

    mount->fakefs.bind_lock = -1;
    remove_stale_bind_links(mount, db_path);

    /* Store global reference for bind mount API */
    g_fakefs_mount = mount;
    memset(g_bind_mounts, 0, sizeof(g_bind_mounts));

    return 0;
}

static int fakefs_umount(struct mount *mount) {
    fake_links_deinit(mount);
    int err = fake_db_deinit(&mount->fakefs);
    if (err != SQLITE_OK) {
        printk("sqlite failed to close: %d\n", err);
    }
    if (mount->fakefs.bind_lock >= 0)
        close(mount->fakefs.bind_lock);
    /* return realfs.umount(mount); */
    return 0;
}

static void fakefs_inode_orphaned(struct mount *mount, ino_t inode) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    inode_try_cleanup(fs, inode);
    inode_clear_orphan(fs, inode);
    bool gone = fake_links_has(fs, inode) && fake_links_count(fs, inode) == 0;
    db_commit(fs);
    if (gone)
        fake_links_remove(fs, inode);
}

static int fakefs_getpath(struct fd *fd, char *buf) {
    if (fd->mount->fakefs.links != NULL && !fd->fake_via_hook && fake_links_getpath(fd->mount, fd, buf))
        return 0;
    return realfs_getpath(fd, buf);
}

const struct fs_ops fakefs = {
    .name = "fake", .magic = 0x66616b65,
    .flags = FS_KEEPS_NAMES_,
    .mount = fakefs_mount,
    .umount = fakefs_umount,
    .statfs = realfs_statfs,
    .open = fakefs_open,
    .readlink = fakefs_readlink,
    .link = fakefs_link,
    .unlink = fakefs_unlink,
    .rename = fakefs_rename,
    .symlink = fakefs_symlink,
    .mknod = fakefs_mknod,

    .close = realfs_close,
    .stat = fakefs_stat,
    .fstat = fakefs_fstat,
    .flock = realfs_flock,
    .setattr = fakefs_setattr,
    .fsetattr = fakefs_fsetattr,
    .getpath = fakefs_getpath,
    .utime = fakefs_utime,
    .futime = realfs_futime,

    .mkdir = fakefs_mkdir,
    .rmdir = fakefs_rmdir,

    .inode_orphaned = fakefs_inode_orphaned,
};

bool fakefs_bind_mount_translate_path(const char *path, char *out_path, size_t out_size) {
    /* [FIX-261119-LP-W] Too long for `out_path`: no host path (out_path is
     * left empty), so a caller cannot use a cut one. */
    return bind_translate(path, out_path, out_size, NULL, NULL) > 0;
}

/* ===== Bind-mount file change notifications =====
 *
 * Lock-protected ring buffer collects (linux_path, op, timestamp) events
 * from realfs hot paths. A dispatch_source coalesces wakeups for a serial
 * consumer queue; the registered handler drains the ring in batches.
 *
 * Ring full → drop oldest event and bump g_dropped_count (observable via
 * fakefs_change_dropped_count()). The producer side is bounded:
 *   lock + memcpy(linux_path, ~64B avg) + atomic_store + merge_data
 * which on Apple Silicon measures around 150–250ns.
 *
 * Implementation is Apple-only: it relies on GCD (dispatch sources),
 * Clang blocks (Block_copy / Block_release), os_unfair_lock and mach
 * time. On non-Apple builds (Linux / x86 iSH), the public API still
 * resolves at link time but every entry point is a no-op so the host
 * never observes events. This matches the upstream iSH stance of
 * keeping fs/fake.c portable while letting Apple-side ports layer
 * platform features on top.
 */

#if defined(__APPLE__)

#define FAKEFS_CHANGE_RING_SIZE 1024  /* must be power of two */

static struct fakefs_change_event g_change_ring[FAKEFS_CHANGE_RING_SIZE];
static _Atomic uint64_t g_change_head = 0;  /* next write slot */
static _Atomic uint64_t g_change_tail = 0;  /* next read slot */
static os_unfair_lock g_change_ring_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic uint64_t g_change_dropped = 0;

static dispatch_queue_t g_change_consumer_queue = NULL;
static dispatch_source_t g_change_consumer_source = NULL;
static fakefs_change_handler_t g_change_handler = NULL;

/* Drain up to `max` events from the ring into `out`. Returns count drained.
 * Called only on the consumer queue. */
static int fakefs_change_drain(struct fakefs_change_event *out, int max) {
    int n = 0;
    os_unfair_lock_lock(&g_change_ring_lock);
    uint64_t head = atomic_load_explicit(&g_change_head, memory_order_acquire);
    uint64_t tail = atomic_load_explicit(&g_change_tail, memory_order_relaxed);
    while (tail < head && n < max) {
        out[n++] = g_change_ring[tail & (FAKEFS_CHANGE_RING_SIZE - 1)];
        tail++;
    }
    atomic_store_explicit(&g_change_tail, tail, memory_order_release);
    os_unfair_lock_unlock(&g_change_ring_lock);
    return n;
}

void fakefs_record_change(const char *linux_path, int op) {
    if (g_change_consumer_source == NULL || linux_path == NULL)
        return;

    os_unfair_lock_lock(&g_change_ring_lock);
    uint64_t head = atomic_load_explicit(&g_change_head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&g_change_tail, memory_order_acquire);
    if (head - tail >= FAKEFS_CHANGE_RING_SIZE) {
        /* Full — drop oldest. */
        atomic_store_explicit(&g_change_tail, tail + 1, memory_order_release);
        atomic_fetch_add_explicit(&g_change_dropped, 1, memory_order_relaxed);
    }
    struct fakefs_change_event *slot = &g_change_ring[head & (FAKEFS_CHANGE_RING_SIZE - 1)];
    strlcpy(slot->linux_path, linux_path, sizeof(slot->linux_path));
    slot->op = op;
    slot->timestamp_ns = (int64_t)mach_absolute_time();
    slot->fs_context = (current != NULL && current->group != NULL)
        ? current->group->fs_context : 0;
    atomic_store_explicit(&g_change_head, head + 1, memory_order_release);
    os_unfair_lock_unlock(&g_change_ring_lock);

    dispatch_source_merge_data(g_change_consumer_source, 1);
}

void fakefs_install_change_consumer(fakefs_change_handler_t handler) {
    if (handler == NULL)
        return;
    if (g_change_consumer_source != NULL) {
        /* Replace handler — supported but unusual. */
        if (g_change_handler) Block_release(g_change_handler);
        g_change_handler = Block_copy(handler);
        return;
    }

    g_change_handler = Block_copy(handler);
    g_change_consumer_queue = dispatch_queue_create(
        "com.openminis.ish.fakechange", DISPATCH_QUEUE_SERIAL);
    g_change_consumer_source = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_DATA_ADD, 0, 0, g_change_consumer_queue);

    dispatch_source_set_event_handler(g_change_consumer_source, ^{
        struct fakefs_change_event batch[64];
        int n;
        while ((n = fakefs_change_drain(batch, 64)) > 0) {
            if (g_change_handler) g_change_handler(batch, n);
            if (n < 64) break;  /* drained everything */
        }
    });
    dispatch_resume(g_change_consumer_source);
}

uint64_t fakefs_change_dropped_count(void) {
    return atomic_load_explicit(&g_change_dropped, memory_order_relaxed);
}

#else /* !__APPLE__: the same ring, drained by a pthread instead of GCD,
       * and handed to a plain function pointer instead of a block. */

#define FAKEFS_CHANGE_RING_SIZE 1024  /* must be power of two */

static struct fakefs_change_event g_change_ring[FAKEFS_CHANGE_RING_SIZE];
static uint64_t g_change_head, g_change_tail;  /* under g_change_lock */
static _Atomic uint64_t g_change_dropped = 0;
static pthread_mutex_t g_change_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_change_cond = PTHREAD_COND_INITIALIZER;
static _Atomic(fakefs_change_handler_t) g_change_handler;   // NULL (static zero)

static void *fakefs_change_consumer(void *arg) {
    (void) arg;
    struct fakefs_change_event batch[64];
    for (;;) {
        pthread_mutex_lock(&g_change_lock);
        while (g_change_tail == g_change_head)
            pthread_cond_wait(&g_change_cond, &g_change_lock);
        int n = 0;
        while (g_change_tail < g_change_head && n < 64)
            batch[n++] = g_change_ring[g_change_tail++ & (FAKEFS_CHANGE_RING_SIZE - 1)];
        pthread_mutex_unlock(&g_change_lock);
        fakefs_change_handler_t handler = atomic_load(&g_change_handler);
        if (handler)
            handler(batch, n);
    }
    return NULL;
}

void fakefs_record_change(const char *linux_path, int op) {
    if (atomic_load(&g_change_handler) == NULL || linux_path == NULL)
        return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    pthread_mutex_lock(&g_change_lock);
    if (g_change_head - g_change_tail >= FAKEFS_CHANGE_RING_SIZE) {
        /* Full — drop oldest. */
        g_change_tail++;
        atomic_fetch_add_explicit(&g_change_dropped, 1, memory_order_relaxed);
    }
    struct fakefs_change_event *slot = &g_change_ring[g_change_head & (FAKEFS_CHANGE_RING_SIZE - 1)];
    strlcpy(slot->linux_path, linux_path, sizeof(slot->linux_path));
    slot->op = op;
    slot->timestamp_ns = (int64_t) now.tv_sec * 1000000000 + now.tv_nsec;
    slot->fs_context = (current != NULL && current->group != NULL)
        ? current->group->fs_context : 0;
    g_change_head++;
    pthread_cond_signal(&g_change_cond);
    pthread_mutex_unlock(&g_change_lock);
}

void fakefs_install_change_consumer(fakefs_change_handler_t handler) {
    if (handler == NULL)
        return;
    /* Replacing the handler is supported; the thread is started once. */
    if (atomic_exchange(&g_change_handler, handler) != NULL)
        return;
    pthread_t thread;
    if (pthread_create(&thread, NULL, fakefs_change_consumer, NULL) == 0)
        pthread_detach(thread);
}

uint64_t fakefs_change_dropped_count(void) {
    return atomic_load_explicit(&g_change_dropped, memory_order_relaxed);
}

#endif /* __APPLE__ */
