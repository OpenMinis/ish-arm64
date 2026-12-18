// Minis for Windows: the file deletion guard's production hook. See
// minis_guard.h for the protocol.
#ifdef _WIN32
#include <windows.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/fake.h"
#include "kernel/minis_guard.h"

#define MG_MAX_ROOTS 64
#define MG_MAX_CACHE 32
#define MG_LINE 16384
// Longer than the app's own limits (120 s to answer, 300 s queued): the app
// always answers first; this only ends a wait on an app that hung.
#define MG_ANSWER_LIMIT_MS (400 * 1000)

struct mg_root {
    char *path;
    size_t len;
    bool watch_only;
};

struct mg_cache {
    char prefix[1024];
    size_t len;
    uint64_t expires_ms; // 0: while this process lives
};

static char mg_pipe[512];
static char mg_run[128];
static struct mg_root mg_roots[MG_MAX_ROOTS];
static int mg_root_count;
static struct mg_cache mg_cache[MG_MAX_CACHE];
static int mg_cache_next;
static pthread_mutex_t mg_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t mg_now_ms(void) {
    return GetTickCount64();
}

// `prefix` covers `path`: equal, or path continues with '/'.
static bool mg_under(const char *path, const char *prefix, size_t len) {
    if (len == 1 && prefix[0] == '/')
        return true;
    return strncmp(path, prefix, len) == 0 && (path[len] == '\0' || path[len] == '/');
}

// The longest root `path` lies in, or NULL.
static const struct mg_root *mg_match_root(const char *path) {
    const struct mg_root *best = NULL;
    for (int i = 0; i < mg_root_count; i++) {
        if (mg_under(path, mg_roots[i].path, mg_roots[i].len) && (best == NULL || mg_roots[i].len > best->len))
            best = &mg_roots[i];
    }
    return best;
}

static bool mg_cache_covers(const char *path) {
    uint64_t now = mg_now_ms();
    bool hit = false;
    pthread_mutex_lock(&mg_lock);
    for (int i = 0; i < MG_MAX_CACHE && !hit; i++) {
        const struct mg_cache *c = &mg_cache[i];
        if (c->len == 0 || (c->expires_ms != 0 && c->expires_ms <= now))
            continue;
        hit = mg_under(path, c->prefix, c->len);
    }
    pthread_mutex_unlock(&mg_lock);
    return hit;
}

static void mg_cache_put(const char *prefix, uint64_t ttl_ms) {
    size_t len = strlen(prefix);
    if (len == 0 || len >= sizeof(mg_cache[0].prefix))
        return;
    pthread_mutex_lock(&mg_lock);
    struct mg_cache *c = &mg_cache[mg_cache_next];
    mg_cache_next = (mg_cache_next + 1) % MG_MAX_CACHE;
    memcpy(c->prefix, prefix, len + 1);
    c->len = len;
    c->expires_ms = ttl_ms == 0 ? 0 : mg_now_ms() + ttl_ms;
    pthread_mutex_unlock(&mg_lock);
}

// Appends `s` as a JSON string (with quotes). Returns false when it did not fit.
static bool mg_put_str(char *buf, size_t cap, size_t *at, const char *s) {
    if (s == NULL)
        s = "";
    if (*at + 1 >= cap)
        return false;
    buf[(*at)++] = '"';
    for (const unsigned char *p = (const unsigned char *) s; *p; p++) {
        char esc[8];
        const char *out = esc;
        size_t n;
        if (*p == '"' || *p == '\\') {
            esc[0] = '\\', esc[1] = (char) *p, n = 2;
        } else if (*p < 0x20) {
            n = (size_t) snprintf(esc, sizeof(esc), "\\u%04x", *p);
        } else {
            esc[0] = (char) *p, n = 1;
        }
        if (*at + n + 2 >= cap)
            return false;
        memcpy(buf + *at, out, n);
        *at += n;
    }
    buf[(*at)++] = '"';
    buf[*at] = '\0';
    return true;
}

static bool mg_put_raw(char *buf, size_t cap, size_t *at, const char *s) {
    size_t n = strlen(s);
    if (*at + n + 1 >= cap)
        return false;
    memcpy(buf + *at, s, n + 1);
    *at += n;
    return true;
}

static bool mg_request_line(char *buf, size_t cap, const char *kind, const struct fakefs_guard_request *r) {
    size_t at = 0;
    char num[256];
    bool ok = mg_put_raw(buf, cap, &at, "{\"v\":1,\"kind\":");
    ok = ok && mg_put_str(buf, cap, &at, kind);
    snprintf(num, sizeof(num), ",\"op\":%d,\"dir\":%d,\"routed\":%d,\"pid\":%d,\"tgid\":%d,\"guest\":", r->op,
             r->is_dir ? 1 : 0, r->routed ? 1 : 0, r->pid, r->tgid);
    ok = ok && mg_put_raw(buf, cap, &at, num);
    ok = ok && mg_put_str(buf, cap, &at, r->guest_path);
    ok = ok && mg_put_raw(buf, cap, &at, ",\"host\":");
    ok = ok && mg_put_str(buf, cap, &at, r->host_path);
    if (r->host_src != NULL) {
        ok = ok && mg_put_raw(buf, cap, &at, ",\"src\":");
        ok = ok && mg_put_str(buf, cap, &at, r->host_src);
    }
    ok = ok && mg_put_raw(buf, cap, &at, ",\"run\":");
    ok = ok && mg_put_str(buf, cap, &at, mg_run);
    // The caller's process and its ancestors, so the app can tell which of
    // its commands asked (a resident ish.exe runs several).
    int tgids[16];
    int n = fakefs_guard_ancestry(tgids, 16);
    ok = ok && mg_put_raw(buf, cap, &at, ",\"ancestry\":[");
    for (int i = 0; i < n && ok; i++) {
        snprintf(num, sizeof(num), i == 0 ? "%d" : ",%d", tgids[i]);
        ok = mg_put_raw(buf, cap, &at, num);
    }
    ok = ok && mg_put_raw(buf, cap, &at, "]");
    snprintf(num, sizeof(num), ",\"stat\":%d,\"mode\":%u,\"uid\":%u,\"gid\":%u}\n", r->has_guest_stat ? 1 : 0,
             (unsigned) r->guest_mode, (unsigned) r->guest_uid, (unsigned) r->guest_gid);
    ok = ok && mg_put_raw(buf, cap, &at, num);
    return ok;
}

// Waits for an overlapped operation, polling the guest task's abort state.
// 1 done, 0 failed, -2 aborted, -3 timed out.
static int mg_wait(HANDLE pipe, OVERLAPPED *ov, DWORD *got, uint64_t deadline) {
    for (;;) {
        DWORD w = WaitForSingleObject(ov->hEvent, 250);
        if (w == WAIT_OBJECT_0)
            return GetOverlappedResult(pipe, ov, got, FALSE) ? 1 : 0;
        if (w != WAIT_TIMEOUT)
            return 0;
        if (fakefs_guard_should_abort()) {
            CancelIoEx(pipe, ov);
            GetOverlappedResult(pipe, ov, got, TRUE);
            return -2;
        }
        if (mg_now_ms() >= deadline) {
            CancelIoEx(pipe, ov);
            GetOverlappedResult(pipe, ov, got, TRUE);
            return -3;
        }
    }
}

// One question. 0 with `answer` filled, -2 aborted, -1 the app was not reached
// or did not answer.
static int mg_ask(const char *line, char *answer, size_t cap) {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 20; tries++) {
        pipe = CreateFileA(mg_pipe, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (pipe != INVALID_HANDLE_VALUE)
            break;
        if (GetLastError() != ERROR_PIPE_BUSY)
            return -1;
        if (fakefs_guard_should_abort())
            return -2;
        WaitNamedPipeA(mg_pipe, 250);
    }
    if (pipe == INVALID_HANDLE_VALUE)
        return -1;
    OVERLAPPED ov = {0};
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    uint64_t deadline = mg_now_ms() + MG_ANSWER_LIMIT_MS;
    int result = -1;
    DWORD got = 0, len = (DWORD) strlen(line);
    if (!WriteFile(pipe, line, len, NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
        goto out;
    int w = mg_wait(pipe, &ov, &got, deadline);
    if (w != 1 || got != len) {
        result = w == -2 ? -2 : -1;
        goto out;
    }
    size_t at = 0;
    while (at + 1 < cap) {
        ResetEvent(ov.hEvent);
        got = 0;
        if (!ReadFile(pipe, answer + at, (DWORD) (cap - 1 - at), NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
            break;
        w = mg_wait(pipe, &ov, &got, deadline);
        if (w == -2) {
            result = -2;
            goto out;
        }
        if (w != 1)
            break;
        at += got;
        answer[at] = '\0';
        if (memchr(answer, '\n', at) != NULL) {
            result = 0;
            break;
        }
        if (got == 0)
            break;
    }
out:
    CloseHandle(ov.hEvent);
    CloseHandle(pipe);
    return result;
}

// The integer after `"key":` in `json`, or `fallback`.
static long mg_int(const char *json, const char *key, long fallback) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (p == NULL)
        return fallback;
    char *end;
    long v = strtol(p + strlen(pat), &end, 10);
    return end == p + strlen(pat) ? fallback : v;
}

// The string after `"key":` in `json` (\" and \\ unescaped), or false.
static bool mg_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (p == NULL)
        return false;
    p += strlen(pat);
    size_t n = 0;
    for (; *p && *p != '"'; p++) {
        if (*p == '\\' && p[1] != '\0')
            p++;
        if (n + 1 >= cap)
            return false;
        out[n++] = *p;
    }
    out[n] = '\0';
    return *p == '"';
}

static int mg_guard_hook(const struct fakefs_guard_request *r) {
    const struct mg_root *root = mg_match_root(r->guest_path);
    if (root == NULL || mg_cache_covers(r->guest_path))
        return FAKEFS_GUARD_PROCEED;
    char *line = malloc(MG_LINE), *answer = malloc(MG_LINE);
    int verdict = root->watch_only ? FAKEFS_GUARD_PROCEED : FAKEFS_GUARD_DENY;
    if (line == NULL || answer == NULL || !mg_request_line(line, MG_LINE, "ask", r)) {
        free(line), free(answer);
        return verdict;
    }
    int asked = mg_ask(line, answer, MG_LINE);
    if (asked == -2) {
        verdict = FAKEFS_GUARD_INTERRUPTED;
    } else if (asked == 0) {
        verdict = (int) mg_int(answer, "verdict", FAKEFS_GUARD_DENY);
        char prefix[1024];
        if (mg_str(answer, "cache", prefix, sizeof(prefix)))
            mg_cache_put(prefix, (uint64_t) mg_int(answer, "ttl", 0));
    }
    // Not reached: nothing is printed (stderr is the command's output); the
    // app's log shows the missing question.
    free(line), free(answer);
    return verdict;
}

static int mg_commit_hook(const struct fakefs_guard_request *r) {
    char *line = malloc(MG_LINE), *answer = malloc(MG_LINE);
    int verdict = FAKEFS_COMMIT_DELETE;
    if (line != NULL && answer != NULL && mg_request_line(line, MG_LINE, "commit", r)) {
        int asked = mg_ask(line, answer, MG_LINE);
        if (asked == -2)
            verdict = FAKEFS_GUARD_INTERRUPTED;
        else if (asked == 0)
            verdict = (int) mg_int(answer, "verdict", FAKEFS_COMMIT_DELETE);
    }
    free(line), free(answer);
    return verdict;
}

// "/a:?/b" into mg_roots (the copy is kept).
static void mg_parse_roots(const char *spec) {
    char *copy = strdup(spec);
    for (char *tok = strtok(copy, ":"); tok != NULL && mg_root_count < MG_MAX_ROOTS; tok = strtok(NULL, ":")) {
        bool watch = tok[0] == '?';
        if (watch)
            tok++;
        size_t len = strlen(tok);
        while (len > 1 && tok[len - 1] == '/')
            tok[--len] = '\0';
        if (len == 0 || tok[0] != '/')
            continue;
        mg_roots[mg_root_count++] = (struct mg_root){tok, len, watch};
    }
}

int minis_guard_install(void) {
    const char *pipe = getenv("MINIS_GUARD_PIPE");
    if (pipe == NULL || pipe[0] == '\0')
        return 0;
    snprintf(mg_pipe, sizeof(mg_pipe), "%s", pipe);
    const char *v;
    if ((v = getenv("MINIS_GUARD_RUN")) != NULL)
        snprintf(mg_run, sizeof(mg_run), "%s", v);
    if ((v = getenv("MINIS_GUARD_ROOTS")) != NULL)
        mg_parse_roots(v);
    if ((v = getenv("MINIS_GUARD_PLAIN")) != NULL && v[0] != '\0') {
        static const char *plain[4];
        int count = 0;
        char *copy = strdup(v);
        for (char *tok = strtok(copy, ":"); tok != NULL && count < 4; tok = strtok(NULL, ":"))
            plain[count++] = tok;
        fakefs_set_guard_plain_prefixes(plain, count);
    }
    unsigned scope = FAKEFS_GUARD_SCOPE_BIND | FAKEFS_GUARD_SCOPE_ROUTED;
    if ((v = getenv("MINIS_GUARD_SCOPE")) != NULL)
        scope = (unsigned) strtoul(v, NULL, 10);
    if ((v = getenv("MINIS_GUARD_TRASH")) != NULL && strcmp(v, "1") == 0)
        fakefs_set_guard_commit_hook(mg_commit_hook);
    fakefs_set_guard_hook(mg_guard_hook);
    fakefs_set_guard_scope(scope);
    return 1;
}
#endif
