#include "fs/proc.h"
#include "fs/path.h"
#include "fs/proc/ish.h"
#include "kernel/errno.h"
#include "kernel/diag.h"
#include "fs/poll.h"
#include "fs/xnet.h"
#include "kernel/hvf.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

const char *proc_ish_version = "";
char **(*get_all_defaults_keys)(void);
char *(*get_friendly_name)(const char *name);
char *(*get_underlying_name)(const char *name);
bool (*get_user_default)(const char *name, char **buffer, size_t *size);
bool (*set_user_default)(const char *name, char *buffer, size_t size);
bool (*remove_user_default)(const char *name);
char *(*get_documents_directory)(void);

static int proc_ish_show_colors(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf,
                "\x1B[30m" "iSH" "\x1B[39m "
                "\x1B[31m" "iSH" "\x1B[39m "
                "\x1B[32m" "iSH" "\x1B[39m "
                "\x1B[33m" "iSH" "\x1B[39m "
                "\x1B[34m" "iSH" "\x1B[39m "
                "\x1B[35m" "iSH" "\x1B[39m "
                "\x1B[36m" "iSH" "\x1B[39m "
                "\x1B[37m" "iSH" "\x1B[39m" "\n\x1B[7m"
                "\x1B[40m" "iSH" "\x1B[39m "
                "\x1B[41m" "iSH" "\x1B[39m "
                "\x1B[42m" "iSH" "\x1B[39m "
                "\x1B[43m" "iSH" "\x1B[39m "
                "\x1B[44m" "iSH" "\x1B[39m "
                "\x1B[45m" "iSH" "\x1B[39m "
                "\x1B[46m" "iSH" "\x1B[39m "
                "\x1B[47m" "iSH" "\x1B[39m" "\x1B[0m\x1B[1m\n"
                "\x1B[90m" "iSH" "\x1B[39m "
                "\x1B[91m" "iSH" "\x1B[39m "
                "\x1B[92m" "iSH" "\x1B[39m "
                "\x1B[93m" "iSH" "\x1B[39m "
                "\x1B[94m" "iSH" "\x1B[39m "
                "\x1B[95m" "iSH" "\x1B[39m "
                "\x1B[96m" "iSH" "\x1B[39m "
                "\x1B[97m" "iSH" "\x1B[39m" "\n\x1B[7m"
                "\x1B[100m" "iSH" "\x1B[39m "
                "\x1B[101m" "iSH" "\x1B[39m "
                "\x1B[102m" "iSH" "\x1B[39m "
                "\x1B[103m" "iSH" "\x1B[39m "
                "\x1B[104m" "iSH" "\x1B[39m "
                "\x1B[105m" "iSH" "\x1B[39m "
                "\x1B[106m" "iSH" "\x1B[39m "
                "\x1B[107m" "iSH" "\x1B[39m" "\x1B[0m\n"
                );
    return 0;
}

static int proc_ish_show_documents(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    if (get_documents_directory == NULL) {
        proc_printf(buf, "\n");
        return 0;
    }
    char *directory = get_documents_directory();
    proc_printf(buf, "%s\n", directory);
    free(directory);
    return 0;
}

static void proc_ish_defaults_getname(struct proc_entry *entry, char *buf) {
    strcpy(buf, entry->name);
}

static int proc_ish_defaults_readlink(struct proc_entry *entry, char *buf) {
    char *name = get_underlying_name(entry->name);
    sprintf(buf, "../.defaults/%s", name);
    free(name);
    return 0;
}

static int proc_ish_underlying_defaults_show(struct proc_entry *entry, struct proc_data *data) {
    size_t size;
    char *buffer;
    if (get_user_default == NULL || !get_user_default(entry->name, &buffer, &size))
        return _EIO;
    proc_buf_append(data, buffer, size);
    free(buffer);
    return 0;
}

static int proc_ish_underlying_defaults_update(struct proc_entry *entry, struct proc_data *data) {
    if (set_user_default == NULL || !set_user_default(entry->name, data->data, data->size))
        return _EIO;
    return 0;
}

static int proc_ish_underlying_defaults_unlink(struct proc_entry *entry) {
    return (remove_user_default != NULL && remove_user_default(entry->name)) ? 0 : _EIO;
}

static int proc_ish_defaults_unlink(struct proc_entry *entry) {
    char *name = get_underlying_name(entry->name);
    int err = remove_user_default(name) ? 0 : _EIO;
    free(name);
    return err;
}

struct proc_dir_entry proc_ish_underlying_defaults_fd = { NULL,
    .getname = proc_ish_defaults_getname,
    .show = proc_ish_underlying_defaults_show,
    .update = proc_ish_underlying_defaults_update,
    .unlink = proc_ish_underlying_defaults_unlink,
};
struct proc_dir_entry proc_ish_defaults_fd = { NULL, S_IFLNK,
    .getname = proc_ish_defaults_getname,
    .readlink = proc_ish_defaults_readlink,
    .unlink = proc_ish_defaults_unlink,
};

static void get_child_names(struct proc_entry *entry, unsigned long index) {
    if (index == 0 || entry->child_names == NULL) {
        if (entry->child_names != NULL)
            free_string_array(entry->child_names);
        if (get_all_defaults_keys == NULL) {
            entry->child_names = NULL;
        } else {
            entry->child_names = get_all_defaults_keys();
        }
    }
}

static bool proc_ish_underlying_defaults_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    get_child_names(entry, *index);
    if (entry->child_names == NULL || entry->child_names[*index] == NULL)
        return false;
    next_entry->meta = &proc_ish_underlying_defaults_fd;
    next_entry->name = strdup(entry->child_names[*index]);
    (*index)++;
    return true;
}

static bool proc_ish_defaults_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    get_child_names(entry, *index);
    char *friendly_name;
    do {
        const char *name = NULL;
        if (entry->child_names != NULL) {
            name = entry->child_names[*index];
        }
        if (name == NULL)
            return false;
        friendly_name = get_friendly_name(name);
        (*index)++;
    } while (friendly_name == NULL);
    next_entry->meta = &proc_ish_defaults_fd;
    next_entry->name = friendly_name;
    return true;
}

static int proc_ish_show_version(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "%s\n", proc_ish_version);
    return 0;
}

// What fakefs's lookups remembered (fs/fake-db.c): how often meta.db was
// spared, and how often another process sharing it made that memory stale.
static int proc_ish_show_fakefs(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    extern void meta_cache_stats(uint64_t out[5]);
    extern unsigned meta_cache_paths(void);
    uint64_t mc[5];
    meta_cache_stats(mc);
    proc_printf(buf, "meta cache: %llu hits, %llu misses; %llu writes; %llu data_version checks, made stale %llu times by others; %u path slots\n",
                (unsigned long long) mc[0], (unsigned long long) mc[1], (unsigned long long) mc[2],
                (unsigned long long) mc[4], (unsigned long long) mc[3], meta_cache_paths());
    // fs/path.c: the whole-path cache in front of the walk, and the component
    // (dentry) cache the walk itself uses
    uint64_t pc[6], dc[2];
    path_cache_stats(pc);
    dentry_cache_stats(dc);
    proc_printf(buf, "path cache: %llu hits, %llu misses (%llu slot, %llu stale, %llu expired, %llu flags), %llu invalidations\n",
                (unsigned long long) pc[0], (unsigned long long) (pc[1] + pc[2] + pc[3] + pc[4]),
                (unsigned long long) pc[1], (unsigned long long) pc[2], (unsigned long long) pc[3],
                (unsigned long long) pc[4], (unsigned long long) pc[5]);
    proc_printf(buf, "component cache: %llu hits, %llu misses\n", (unsigned long long) dc[0], (unsigned long long) dc[1]);
    return 0;
}

#ifdef ISH_JIT
#include "asbestos/guest-arm64/jit.h"
// Whether the JIT / AOT images are in use (asbestos/guest-arm64/jit.h).
static int proc_ish_show_jit(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    size_t size = 16384;
    char *text = malloc(size);
    if (text == NULL)
        return _ENOMEM;
    jit_describe(text, size);
    proc_printf(buf, "%s", text);
    free(text);
    return 0;
}
// pwrite, not update: an unknown command fails the write.
static ssize_t proc_ish_write_jit(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    return jit_control(data->data, data->size) == 0 ? (ssize_t) data->size : _EINVAL;
}
#endif

// [T-ish-poll-spin-guard] Poll wakeup counters and guard switches (fs/poll.c).
static int proc_ish_show_poll_spin(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    char text[512];
    poll_spin_describe(text, sizeof(text));
    proc_printf(buf, "%s", text);
    return 0;
}
static ssize_t proc_ish_write_poll_spin(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    return poll_spin_control(data->data, data->size) == 0 ? (ssize_t) data->size : _EINVAL;
}

#if ISH_HVF
// What runs guest code (kernel/hvf.h): the VM or the JIT, and why.
static int proc_ish_show_hvf(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    char text[1024];
    hvf_describe(text, sizeof(text));
    proc_printf(buf, "%s", text);
    return 0;
}
#endif

// Transparent forwarding counters (fs/xnet.h): numbers only, never the
// entry's port or password.
static int proc_ish_show_xnet(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    char text[1024];
    ish_xnet_describe(text, sizeof(text));
    proc_printf(buf, "%s", text);
    return 0;
}

// node runs with V8 flags the kernel adds to its command line (kernel/exec.c). V8
// takes them for the whole process, but node also keeps them in process.execArgv,
// which a Worker inherits and then refuses as it knows only node's own options
// (ERR_WORKER_INVALID_EXEC_ARGV: yarn, vitest, nx and every other worker_threads
// user that passes process.execArgv on died at the first Worker). exec.c preloads
// this file (--require) to take the V8 options out again; they stay in effect, as
// V8 flags are process-wide. The --require entries stay: a Worker accepts those,
// and loading the polyfills there is what inheriting execArgv did all along.
static int proc_ish_show_node_prelude(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    static const char text[] =
        "(function () {\n"
        "  var ours = ['--no-sparkplug', '--no-maglev', '--regexp-interpret-all', '--no-concurrent-marking',\n"
        "    '--no-concurrent-recompilation', '--no-lazy-compile-dispatcher', '--single-generation',\n"
        "    '--jitless', '--no-lazy', '--predictable', '--minimum-invocations-after-ic-update=',\n"
        "    '--max-old-space-size='];\n"
        "  var env = process.env.ISH_NODE_FLAGS;\n"
        "  if (env) env.split(' ').forEach(function (f) { if (f) ours.push(f); });\n"
        "  var a = process.execArgv;\n"
        "  for (var i = a.length - 1; i >= 0; i--) {\n"
        "    for (var j = 0; j < ours.length; j++) {\n"
        "      var o = ours[j];\n"
        "      if (a[i] === o || (o[o.length - 1] === '=' && a[i].indexOf(o) === 0)) { a.splice(i, 1); break; }\n"
        "    }\n"
        "  }\n"
        "})();\n";
    proc_printf(buf, "%s", text);
    return 0;
}

// [FEAT-261027-15] Diagnostic counters (kernel/diag.h): numbers only.
static int proc_ish_show_diag(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    char text[2048];
    ish_diag_describe(text, sizeof(text));
    proc_printf(buf, "%s", text);
    return 0;
}

struct proc_children proc_ish_children = PROC_CHILDREN({
    {"colors", .show = proc_ish_show_colors},
    {".defaults", S_IFDIR, .readdir = proc_ish_underlying_defaults_readdir, .host = true},
    {"defaults", S_IFDIR, .readdir = proc_ish_defaults_readdir, .host = true},
    {"diag", .show = proc_ish_show_diag, .host = true},
    {"documents", .show = proc_ish_show_documents, .host = true},
    {"fakefs", .show = proc_ish_show_fakefs, .host = true},
#if ISH_HVF
    {"hvf", .show = proc_ish_show_hvf, .host = true},
#endif
#ifdef ISH_JIT
    {"jit", .show = proc_ish_show_jit, .pwrite = proc_ish_write_jit, .host = true},
#endif
    {"node-prelude.js", .show = proc_ish_show_node_prelude},
    {"poll_spin", .show = proc_ish_show_poll_spin, .pwrite = proc_ish_write_poll_spin, .host = true},
    {"version", .show = proc_ish_show_version},
    {"xnet", .show = proc_ish_show_xnet, .host = true},
});
