// The rule engine behind fs/netpolicy.h. It knows no addresses or ports of
// its own: everything it enforces comes from ish_netpolicy_set_rules.
//
// Kept free of the kernel's headers (only printk) so a test can compile it
// on its own: build with -DNETPOL_STANDALONE to log to stderr instead.
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "fs/netpolicy.h"

#ifdef NETPOL_STANDALONE
#define netpol_log(...) fprintf(stderr, __VA_ARGS__)
#else
#include "debug.h"
#define netpol_log(...) printk(__VA_ARGS__)
#endif

#define VERDICT_ALLOW 0
#define VERDICT_DENY 1
#define VERDICT_LIMIT 2
#define VERDICT_REDIRECT 3

#define TAG_MAX 24

struct rule {
    uint8_t verdict;
    uint8_t ops;
    uint8_t protos;
    uint8_t family;         // 4 or 6
    uint8_t prefix_len;
    uint8_t addr[16];
    uint16_t port_lo, port_hi;
    bool any_port;
    uint16_t limit_ports;
    uint32_t limit_window_ms;
    uint32_t limit_block_ms;
    char tag[TAG_MAX];
    // redirect: where to; port 0: the same
    uint8_t to_addr[16];
    uint16_t to_port;
    // For whom: cgroup NULL: any.
    char *cgroup;
    bool for_uid, for_mark;
    uint32_t uid, mark, mark_mask;
    uint64_t hits;          // updated atomically
};

struct table {
    uint64_t generation;
    size_t count;
    struct rule rules[];
};

volatile int ish_netpolicy_active;
static bool enabled;
static struct table *table;                 // under table_lock
static pthread_rwlock_t table_lock = PTHREAD_RWLOCK_INITIALIZER;
static ish_netpolicy_hook_t hook;           // under table_lock
static void *hook_ctx;
static ish_netpolicy_decider_t decider;     // under table_lock
static void *decider_ctx;

static uint64_t stat_checked, stat_denied, stat_limited, stat_redirected, stat_logged;

static void update_active(void) {
    // table_lock is held for writing
    bool on = enabled && ((table != NULL && table->count > 0) || hook != NULL || decider != NULL);
    __atomic_store_n(&ish_netpolicy_active, on ? 1 : 0, __ATOMIC_RELEASE);
}

// --- parsing ---------------------------------------------------------------

static const char *word(const char **cursor, char *out, size_t size) {
    const char *s = *cursor;
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s == '\0')
        return NULL;
    size_t n = 0;
    while (s[n] != '\0' && s[n] != ' ' && s[n] != '\t')
        n++;
    if (n >= size)
        return NULL;
    memcpy(out, s, n);
    out[n] = '\0';
    *cursor = s + n;
    return out;
}

static bool parse_list(const char *text, const char *const *names, const uint8_t *bits,
        size_t count, const char *all, uint8_t all_bits, uint8_t *out) {
    if (strcmp(text, all) == 0) {
        *out = all_bits;
        return true;
    }
    uint8_t mask = 0;
    char buf[64];
    if (strlen(text) >= sizeof(buf))
        return false;
    strcpy(buf, text);
    char *save = NULL;
    for (char *item = strtok_r(buf, ",", &save); item != NULL; item = strtok_r(NULL, ",", &save)) {
        size_t i;
        for (i = 0; i < count; i++)
            if (strcmp(item, names[i]) == 0)
                break;
        if (i == count)
            return false;
        mask |= bits[i];
    }
    *out = mask;
    return mask != 0;
}

static bool parse_uint(const char *s, unsigned long max, unsigned long *out) {
    if (*s < '0' || *s > '9')
        return false;
    char *end;
    unsigned long v = strtoul(s, &end, 10);
    if (*end != '\0' || v > max)
        return false;
    *out = v;
    return true;
}

// ::ffff:a.b.c.d is IPv4.
static void unmap(uint8_t *family, uint8_t *addr, uint8_t *prefix_len) {
    static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (*family != 6 || memcmp(addr, mapped, 12) != 0)
        return;
    if (prefix_len != NULL) {
        if (*prefix_len < 96)
            return;     // wider than the mapped range: stays an IPv6 rule
        *prefix_len -= 96;
    }
    memmove(addr, addr + 12, 4);
    memset(addr + 4, 0, 12);
    *family = 4;
}

static bool parse_prefix(const char *text, struct rule *r) {
    char buf[64];
    if (strlen(text) >= sizeof(buf))
        return false;
    strcpy(buf, text);
    char *slash = strchr(buf, '/');
    if (slash != NULL)
        *slash = '\0';
    memset(r->addr, 0, sizeof(r->addr));
    unsigned long max;
    if (inet_pton(AF_INET, buf, r->addr) == 1) {
        r->family = 4;
        max = 32;
    } else if (inet_pton(AF_INET6, buf, r->addr) == 1) {
        r->family = 6;
        max = 128;
    } else {
        return false;
    }
    unsigned long len = max;
    if (slash != NULL && !parse_uint(slash + 1, max, &len))
        return false;
    r->prefix_len = (uint8_t) len;
    unmap(&r->family, r->addr, &r->prefix_len);
    return true;
}

// "address", "address:port" or "[address]:port", of the family of the rule.
static bool parse_to(const char *text, struct rule *r) {
    struct rule to = {0};
    char buf[64];
    if (strlen(text) >= sizeof(buf) || strchr(text, '/') != NULL)
        return false;
    strcpy(buf, text);
    char *addr = buf, *port = NULL, *end;
    if (buf[0] == '[') {
        addr++;
        if ((end = strchr(buf, ']')) == NULL || (end[1] != '\0' && end[1] != ':'))
            return false;
        port = end[1] == ':' ? end + 2 : NULL;
        *end = '\0';
    } else if ((end = strchr(buf, ':')) != NULL && strchr(end + 1, ':') == NULL) {
        port = end + 1;
        *end = '\0';
    }
    unsigned long number = 0;
    if (port != NULL && (!parse_uint(port, 65535, &number) || number == 0))
        return false;
    if (!parse_prefix(addr, &to) || to.family != r->family)
        return false;
    memcpy(r->to_addr, to.addr, sizeof(r->to_addr));
    r->to_port = (uint16_t) number;
    return true;
}

static bool parse_ports(const char *text, struct rule *r) {
    if (strcmp(text, "*") == 0) {
        r->any_port = true;
        r->port_lo = 0;
        r->port_hi = 65535;
        return true;
    }
    char buf[16];
    if (strlen(text) >= sizeof(buf))
        return false;
    strcpy(buf, text);
    char *dash = strchr(buf, '-');
    if (dash != NULL)
        *dash = '\0';
    unsigned long lo, hi;
    if (!parse_uint(buf, 65535, &lo))
        return false;
    hi = lo;
    if (dash != NULL && !parse_uint(dash + 1, 65535, &hi))
        return false;
    if (lo == 0 || hi < lo)
        return false;
    r->any_port = false;
    r->port_lo = (uint16_t) lo;
    r->port_hi = (uint16_t) hi;
    return true;
}

static bool parse_tag(const char *text, struct rule *r) {
    size_t n = strlen(text);
    if (n == 0 || n >= TAG_MAX)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = text[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-'))
            return false;
    }
    memcpy(r->tag, text, n + 1);
    return true;
}

static bool parse_rule(const char *line, struct rule *r) {
    static const char *const verdicts[] = {"allow", "deny", "limit", "redirect"};
    static const char *const op_names[] = {"connect", "send", "bind", "join", "accept", "receive", "in"};
    static const uint8_t op_bits[] = {ISH_NETPOL_OP_CONNECT, ISH_NETPOL_OP_SEND,
            ISH_NETPOL_OP_BIND, ISH_NETPOL_OP_JOIN, ISH_NETPOL_OP_ACCEPT, ISH_NETPOL_OP_RECEIVE,
            ISH_NETPOL_OP_ACCEPT | ISH_NETPOL_OP_RECEIVE};
    static const char *const proto_names[] = {"tcp", "udp", "other"};
    static const uint8_t proto_bits[] = {ISH_NETPOL_PROTO_TCP, ISH_NETPOL_PROTO_UDP,
            ISH_NETPOL_PROTO_OTHER};

    memset(r, 0, sizeof(*r));
    const char *cursor = line;
    char w[256];
    if (word(&cursor, w, sizeof(w)) == NULL)
        return false;
    size_t v;
    for (v = 0; v < 4; v++)
        if (strcmp(w, verdicts[v]) == 0)
            break;
    if (v == 4)
        return false;
    r->verdict = (uint8_t) v;
    if (word(&cursor, w, sizeof(w)) == NULL ||
            !parse_list(w, op_names, op_bits, 7, "all", 0xf, &r->ops))
        return false;
    if (word(&cursor, w, sizeof(w)) == NULL ||
            !parse_list(w, proto_names, proto_bits, 3, "any", 0x7, &r->protos))
        return false;
    if (word(&cursor, w, sizeof(w)) == NULL || !parse_prefix(w, r))
        return false;
    if (word(&cursor, w, sizeof(w)) == NULL || !parse_ports(w, r))
        return false;
    if (word(&cursor, w, sizeof(w)) == NULL || !parse_tag(w, r))
        return false;
    bool have_ports = false, have_window = false, have_block = false, have_to = false;
    while (word(&cursor, w, sizeof(w)) != NULL) {
        char *eq = strchr(w, '=');
        if (eq == NULL)
            return false;
        *eq = '\0';
        const char *value = eq + 1;
        unsigned long n;
        if (strcmp(w, "cgroup") == 0) {
            size_t len = strlen(value);
            if (*value != '/' || r->cgroup != NULL)
                return false;
            while (len > 0 && value[len - 1] == '/')
                len--;
            r->cgroup = strndup(value, len);    // "" is all of them
            if (r->cgroup == NULL)
                return false;
            continue;
        }
        if (strcmp(w, "to") == 0) {
            if (r->verdict != VERDICT_REDIRECT || !parse_to(value, r))
                return false;
            have_to = true;
            continue;
        }
        if (strcmp(w, "mark") == 0) {
            char *mask = strchr(eq + 1, '/');
            unsigned long m = UINT32_MAX;
            if (mask != NULL)
                *mask++ = '\0';
            if (!parse_uint(value, UINT32_MAX, &n) || (mask != NULL && !parse_uint(mask, UINT32_MAX, &m)))
                return false;
            r->for_mark = true;
            r->mark_mask = (uint32_t) m;
            r->mark = (uint32_t) (n & m);
            continue;
        }
        if (strcmp(w, "uid") == 0) {
            if (!parse_uint(value, UINT32_MAX, &n))
                return false;
            r->for_uid = true;
            r->uid = (uint32_t) n;
            continue;
        }
        if (r->verdict != VERDICT_LIMIT || !parse_uint(value, 86400, &n) || n == 0)
            return false;
        if (strcmp(w, "ports") == 0 && n <= 1024) {
            r->limit_ports = (uint16_t) n;
            have_ports = true;
        } else if (strcmp(w, "window") == 0) {
            r->limit_window_ms = (uint32_t) n * 1000;
            have_window = true;
        } else if (strcmp(w, "block") == 0) {
            r->limit_block_ms = (uint32_t) n * 1000;
            have_block = true;
        } else {
            return false;
        }
    }
    if (r->verdict == VERDICT_LIMIT && !(have_ports && have_window && have_block))
        return false;
    if (r->verdict == VERDICT_REDIRECT && (!have_to || r->ops & ~(ISH_NETPOL_OP_CONNECT | ISH_NETPOL_OP_SEND)))
        return false;
    return true;
}

static void table_free(struct table *t) {
    if (t == NULL)
        return;
    for (size_t i = 0; i < t->count; i++)
        free(t->rules[i].cgroup);
    free(t);
}

// --- the control API -------------------------------------------------------

int ish_netpolicy_set_rules(uint64_t generation, const char *const *rules, size_t count) {
    if (count > 0 && rules == NULL)
        return -EINVAL;
    struct table *t = calloc(1, sizeof(*t) + count * sizeof(struct rule));
    if (t == NULL)
        return -ENOMEM;
    t->generation = generation;
    t->count = count;
    for (size_t i = 0; i < count; i++) {
        if (rules[i] == NULL || !parse_rule(rules[i], &t->rules[i])) {
            netpol_log("[Net][Policy] rules gen=%llu rejected: line %zu does not parse: %s\n",
                    (unsigned long long) generation, i, rules[i] ? rules[i] : "(null)");
            table_free(t);
            return -EINVAL;
        }
    }
    pthread_rwlock_wrlock(&table_lock);
    struct table *old = table;
    table = t;
    update_active();
    pthread_rwlock_unlock(&table_lock);
    // Readers hold the read lock for the whole check, so nobody still uses it.
    table_free(old);
    netpol_log("[Net][Policy] rules gen=%llu count=%zu\n", (unsigned long long) generation, count);
    return 0;
}

void ish_netpolicy_set_enabled(bool on) {
    pthread_rwlock_wrlock(&table_lock);
    bool changed = enabled != on;
    enabled = on;
    update_active();
    pthread_rwlock_unlock(&table_lock);
    if (changed)
        netpol_log("[Net][Policy] %s\n", on ? "on" : "off");
}

bool ish_netpolicy_enabled(void) {
    pthread_rwlock_rdlock(&table_lock);
    bool on = enabled;
    pthread_rwlock_unlock(&table_lock);
    return on;
}

void ish_netpolicy_set_hook(ish_netpolicy_hook_t fn, void *ctx) {
    pthread_rwlock_wrlock(&table_lock);
    hook = fn;
    hook_ctx = ctx;
    update_active();
    pthread_rwlock_unlock(&table_lock);
}

void ish_netpolicy_set_decider(ish_netpolicy_decider_t fn, void *ctx) {
    pthread_rwlock_wrlock(&table_lock);
    decider = fn;
    decider_ctx = ctx;
    update_active();
    pthread_rwlock_unlock(&table_lock);
}

// --- matching --------------------------------------------------------------

static bool prefix_covers(const struct rule *r, int family, const uint8_t *addr) {
    if (r->family != family)
        return false;
    unsigned bits = r->prefix_len;
    unsigned whole = bits / 8;
    if (memcmp(r->addr, addr, whole) != 0)
        return false;
    unsigned rest = bits % 8;
    if (rest == 0)
        return true;
    uint8_t mask = (uint8_t) (0xff << (8 - rest));
    return (r->addr[whole] & mask) == (addr[whole] & mask);
}

static bool is_for(const struct rule *r, const struct ish_netpolicy_query *q) {
    if (r->for_uid && r->uid != q->uid)
        return false;
    if (r->for_mark && r->mark != (q->mark & r->mark_mask))
        return false;
    if (r->cgroup == NULL)
        return true;
    const char *path = q->cgroup != NULL ? q->cgroup : "/";
    size_t len = strlen(r->cgroup);
    return strncmp(path, r->cgroup, len) == 0 && (path[len] == '\0' || path[len] == '/');
}

static bool rule_matches(const struct rule *r, const struct ish_netpolicy_query *q,
        int family, const uint8_t *addr) {
    if (!(r->ops & q->op) || !(r->protos & q->proto) || !is_for(r, q))
        return false;
    if (q->op == ISH_NETPOL_OP_JOIN) {
        if (!r->any_port)
            return false;
    } else if (!r->any_port && (q->port < r->port_lo || q->port > r->port_hi)) {
        return false;
    }
    return prefix_covers(r, family, addr);
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;
}

// Per-process state of the limit rules: a small table, oldest slot reused.
#define LIMIT_SLOTS 32
#define LIMIT_PORTS_MAX 1024
struct limit_slot {
    bool used;
    uint64_t process;
    const struct rule *rule;
    uint64_t generation;
    uint64_t window_start;
    uint64_t blocked_until;
    uint64_t last_use;
    uint16_t nports;
    uint16_t ports[LIMIT_PORTS_MAX];
};
static struct limit_slot limit_slots[LIMIT_SLOTS];
static pthread_mutex_t limit_lock = PTHREAD_MUTEX_INITIALIZER;

static bool limit_denies(const struct rule *r, uint64_t generation,
        const struct ish_netpolicy_query *q) {
    uint64_t now = now_ms();
    pthread_mutex_lock(&limit_lock);
    struct limit_slot *slot = NULL, *oldest = &limit_slots[0];
    for (int i = 0; i < LIMIT_SLOTS; i++) {
        struct limit_slot *s = &limit_slots[i];
        if (s->used && s->process == q->process && s->rule == r && s->generation == generation) {
            slot = s;
            break;
        }
        if (!s->used || (oldest->used && s->last_use < oldest->last_use))
            oldest = s;
    }
    if (slot == NULL) {
        slot = oldest;
        memset(slot, 0, sizeof(*slot));
        slot->used = true;
        slot->process = q->process;
        slot->rule = r;
        slot->generation = generation;
        slot->window_start = now;
    }
    slot->last_use = now;
    bool deny = false;
    bool known = false;
    if (now - slot->window_start >= r->limit_window_ms && now >= slot->blocked_until) {
        slot->window_start = now;
        slot->nports = 0;
    }
    for (uint16_t i = 0; i < slot->nports; i++) {
        if (slot->ports[i] == q->port) {
            known = true;
            break;
        }
    }
    if (now < slot->blocked_until) {
        deny = !known;
    } else if (!known) {
        if (slot->nports >= r->limit_ports) {
            slot->blocked_until = now + r->limit_block_ms;
            deny = true;
        } else {
            slot->ports[slot->nports++] = q->port;
        }
    }
    pthread_mutex_unlock(&limit_lock);
    return deny;
}

// One log line per process: the first denial.
#define LOGGED_SLOTS 256
static uint64_t logged[LOGGED_SLOTS];
static unsigned logged_next;
static pthread_mutex_t logged_lock = PTHREAD_MUTEX_INITIALIZER;

static bool first_denial(uint64_t process) {
    bool first = true;
    pthread_mutex_lock(&logged_lock);
    for (unsigned i = 0; i < LOGGED_SLOTS; i++) {
        if (logged[i] == process) {
            first = false;
            break;
        }
    }
    if (first) {
        logged[logged_next] = process;
        logged_next = (logged_next + 1) % LOGGED_SLOTS;
    }
    pthread_mutex_unlock(&logged_lock);
    return first;
}

static const char *op_name(int op) {
    switch (op) {
        case ISH_NETPOL_OP_CONNECT: return "connect";
        case ISH_NETPOL_OP_SEND: return "send";
        case ISH_NETPOL_OP_BIND: return "bind";
        case ISH_NETPOL_OP_JOIN: return "join";
        case ISH_NETPOL_OP_ACCEPT: return "accept";
        case ISH_NETPOL_OP_RECEIVE: return "receive";
    }
    return "?";
}

static const char *proto_name(int proto) {
    switch (proto) {
        case ISH_NETPOL_PROTO_TCP: return "tcp";
        case ISH_NETPOL_PROTO_UDP: return "udp";
    }
    return "other";
}

bool ish_netpolicy_check(const struct ish_netpolicy_query *q) {
    struct ish_netpolicy_query copy = *q;
    return ish_netpolicy_decide(&copy) < 0;
}

int ish_netpolicy_decide(struct ish_netpolicy_query *q) {
    q->redirect = false;
    if (!ish_netpolicy_on())
        return 0;
    uint8_t family = (uint8_t) q->family;
    uint8_t addr[16];
    memcpy(addr, q->addr, sizeof(addr));
    unmap(&family, addr, NULL);

    __atomic_add_fetch(&stat_checked, 1, __ATOMIC_RELAXED);
    bool deny = false, limited = false;
    const char *tag = NULL;
    pthread_rwlock_rdlock(&table_lock);
    bool matched = false;
    if (table != NULL) {
        for (size_t i = 0; i < table->count; i++) {
            struct rule *r = &table->rules[i];
            if (!rule_matches(r, q, family, addr))
                continue;
            matched = true;
            if (r->verdict == VERDICT_DENY) {
                deny = true;
            } else if (r->verdict == VERDICT_LIMIT) {
                deny = limited = limit_denies(r, table->generation, q);
            } else if (r->verdict == VERDICT_REDIRECT) {
                q->redirect = true;
                q->to_port = r->to_port != 0 ? r->to_port : q->port;
                memset(q->to_addr, 0, sizeof(q->to_addr));
                if (r->family == 4 && q->family == 6) {     // an IPv4-mapped one
                    memset(q->to_addr + 10, 0xff, 2);
                    memcpy(q->to_addr + 12, r->to_addr, 4);
                } else {
                    memcpy(q->to_addr, r->to_addr, sizeof(q->to_addr));
                }
            }
            if (deny || q->redirect) {
                __atomic_add_fetch(&r->hits, 1, __ATOMIC_RELAXED);
                tag = r->tag;
            }
            break;
        }
    }
    ish_netpolicy_hook_t fn = hook;
    void *ctx = hook_ctx;
    ish_netpolicy_decider_t decide = decider;
    void *decide_ctx = decider_ctx;
    int err = -1;       // EPERM
    char tag_copy[TAG_MAX] = "hook";
    if (tag != NULL)
        memcpy(tag_copy, tag, TAG_MAX);
    pthread_rwlock_unlock(&table_lock);
    if (!matched && fn != NULL)
        deny = fn(q, ctx);
    if (!matched && !deny && decide != NULL) {
        int answer = decide(q, decide_ctx);
        deny = answer < 0;
        if (deny)
            err = answer;
        else if (!(q->op & (ISH_NETPOL_OP_CONNECT | ISH_NETPOL_OP_SEND)))
            q->redirect = false;
    }
    if (!deny) {
        if (q->redirect)
            __atomic_add_fetch(&stat_redirected, 1, __ATOMIC_RELAXED);
        return 0;
    }
    q->redirect = false;

    __atomic_add_fetch(&stat_denied, 1, __ATOMIC_RELAXED);
    if (limited)
        __atomic_add_fetch(&stat_limited, 1, __ATOMIC_RELAXED);
    if (first_denial(q->process)) {
        __atomic_add_fetch(&stat_logged, 1, __ATOMIC_RELAXED);
        char text[INET6_ADDRSTRLEN] = "?";
        inet_ntop(family == 4 ? AF_INET : AF_INET6, addr, text, sizeof(text));
        char comm[17];
        memcpy(comm, q->comm, 16);
        comm[16] = '\0';
        netpol_log("[Net][Policy] denied pid=%d comm=%s %s %s %s port=%u rule=%s%s -> %s"
                " (later denials of this process are counted, not logged)\n",
                q->tgid, comm, op_name(q->op), proto_name(q->proto), text, q->port, tag_copy,
                limited ? " (port-scan limit)" : "", err == -1 ? "EPERM" : "another error");
    }
    return err;
}

void ish_netpolicy_stats(struct ish_netpolicy_stats *out) {
    memset(out, 0, sizeof(*out));
    pthread_rwlock_rdlock(&table_lock);
    out->enabled = enabled;
    if (table != NULL) {
        out->generation = table->generation;
        out->rules = (uint32_t) table->count;
    }
    pthread_rwlock_unlock(&table_lock);
    out->checked = __atomic_load_n(&stat_checked, __ATOMIC_RELAXED);
    out->denied = __atomic_load_n(&stat_denied, __ATOMIC_RELAXED);
    out->limited = __atomic_load_n(&stat_limited, __ATOMIC_RELAXED);
    out->redirected = __atomic_load_n(&stat_redirected, __ATOMIC_RELAXED);
    out->logged = __atomic_load_n(&stat_logged, __ATOMIC_RELAXED);
}

size_t ish_netpolicy_describe(char *buf, size_t size) {
    struct ish_netpolicy_stats st;
    ish_netpolicy_stats(&st);
    size_t len = 0;
#define APPEND(...) do { \
        int n = snprintf(size > len ? buf + len : NULL, size > len ? size - len : 0, __VA_ARGS__); \
        if (n > 0) len += (size_t) n; \
    } while (0)
    if (size > 0)
        buf[0] = '\0';
    APPEND("enabled %d\ngeneration %llu\nrules %u\nchecked %llu\ndenied %llu\nlimited %llu\nredirected %llu\nlogged %llu\n",
            st.enabled ? 1 : 0, (unsigned long long) st.generation, st.rules,
            (unsigned long long) st.checked, (unsigned long long) st.denied,
            (unsigned long long) st.limited, (unsigned long long) st.redirected, (unsigned long long) st.logged);
    pthread_rwlock_rdlock(&table_lock);
    if (table != NULL)
        for (size_t i = 0; i < table->count; i++)
            APPEND("rule %s hits=%llu\n", table->rules[i].tag,
                    (unsigned long long) __atomic_load_n(&table->rules[i].hits, __ATOMIC_RELAXED));
    pthread_rwlock_unlock(&table_lock);
#undef APPEND
    return len;
}

int ish_netpolicy_load_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return -errno;
    char **lines = NULL;
    size_t count = 0, cap = 0;
    char buf[512];
    int err = 0;
    while (fgets(buf, sizeof(buf), f) != NULL) {
        buf[strcspn(buf, "\r\n")] = '\0';
        const char *s = buf;
        while (*s == ' ' || *s == '\t')
            s++;
        if (*s == '\0' || *s == '#')
            continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 16;
            char **grown = realloc(lines, cap * sizeof(*lines));
            if (grown == NULL) {
                err = -ENOMEM;
                break;
            }
            lines = grown;
        }
        lines[count] = strdup(s);
        if (lines[count] == NULL) {
            err = -ENOMEM;
            break;
        }
        count++;
    }
    fclose(f);
    if (err == 0)
        err = ish_netpolicy_set_rules(1, (const char *const *) lines, count);
    for (size_t i = 0; i < count; i++)
        free(lines[i]);
    free(lines);
    if (err == 0)
        ish_netpolicy_set_enabled(true);
    return err;
}
