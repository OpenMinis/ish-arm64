#ifndef FS_NETPOLICY_H
#define FS_NETPOLICY_H
// Destination policy for guest sockets: a rule table the app pushes, checked
// when a guest connects, sends to an address, binds, or joins a multicast
// group, and when somebody connects or sends to it. iSH ships no rules: with no
// table, or while switched off, every call goes through exactly as before at the
// cost of one atomic load.
//
// Rules are text, one per line, first match wins:
//
//     <verdict> <ops> <protos> <prefix> <ports> <tag> [<name>=<value> ...]
//
//   verdict  allow | deny | limit | redirect
//   ops      comma list of connect, send, bind, join, or "all" for these four;
//            and accept, receive, or "in" for these two: what comes in
//   protos   comma list of tcp, udp, other, or "any"
//            (other = a datagram socket that is not UDP: ICMP)
//   prefix   "a.b.c.d/n", "x::y/n" or a bare address. IPv4-mapped IPv6
//            addresses (::ffff:a.b.c.d) are matched as IPv4, in rules and
//            in queries alike, so an IPv4 rule also covers a dual-stack
//            socket.
//   ports    "*", "N" or "N-M". A join has no port and only matches "*".
//   tag      1-23 characters of [A-Za-z0-9._-], named in the log and stats.
//   limit    only for verdict limit: a process may reach at most ports=N
//            distinct ports under this rule within window=S seconds; past
//            that, every call the rule matches is denied for block=S
//            seconds. Ports it already reached in the window stay allowed.
//            Meant for port scans of ranges where an exact port list is not
//            possible (services on dynamic ports).
//   redirect only for connect and send: it goes to to=<address>[:<port>]
//            instead ([<address>]:<port> for IPv6), of the same family. The guest
//            does not notice: what comes from there has the address it gave, and
//            so does getpeername(). (Linux has the same for the programs of a
//            cgroup: connect4, sendmsg4, recvmsg4, getpeername4.)
//
// With any verdict, what a rule is for may be narrowed:
//   cgroup=/a/b    who is in that control group or below it
//   uid=N          whose effective user id that is
//   mark=N[/M]     what has that SO_MARK (of the bits in M)
//
// "accept" is about who a new TCP connection is from. A refused one is reset, and
// accept() goes on waiting. "receive" is about who a datagram is from, for a socket
// bound to a port that the guest chose: a refused one is dropped. (Any other socket
// hears only from who it has sent to.)
//
// A call no rule matches is allowed, unless a hook is set (below), which
// then decides.
//
// A denied call fails with EPERM, whatever the operation. The first denial
// of each process is logged, one line ("[Net][Policy] ..."); later ones are
// only counted. Nothing is logged for allowed calls.
//
// Threading: every function may be called from any thread at any time.
// The table is replaced as a whole; checks already running finish against
// the table they started with.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ISH_NETPOL_OP_CONNECT 0x1
#define ISH_NETPOL_OP_SEND    0x2
#define ISH_NETPOL_OP_BIND    0x4
#define ISH_NETPOL_OP_JOIN    0x8
#define ISH_NETPOL_OP_ACCEPT  0x10
#define ISH_NETPOL_OP_RECEIVE 0x20

#define ISH_NETPOL_PROTO_TCP   0x1
#define ISH_NETPOL_PROTO_UDP   0x2
#define ISH_NETPOL_PROTO_OTHER 0x4

// One guest call, as the policy sees it.
struct ish_netpolicy_query {
    int op;             // one ISH_NETPOL_OP_*
    int proto;          // one ISH_NETPOL_PROTO_*
    int family;         // 4 or 6
    uint8_t addr[16];   // network byte order; IPv4 in the first 4 bytes
    uint16_t port;      // host byte order; 0 for a join
    int tgid;           // the calling process
    uint64_t process;   // any value unique to that process while it lives
    char comm[16];      // its name, for the log
    uint32_t uid;       // effective
    uint32_t mark;      // SO_MARK
    const char *cgroup; // the path of its control group from the root of all; "/" if NULL
    uint32_t netns;     // the number of its network namespace (/proc/<pid>/ns/net)
    int host_fd;        // the socket on the host, a listener's for accept; -1: none

    // Of a call that goes elsewhere, which only connect and send can: set by a
    // redirect rule or by the decider. As family, addr and port.
    bool redirect;
    uint8_t to_addr[16];
    uint16_t to_port;
};

// Replaces the table. NULL with count 0 empties it. Returns 0, or -EINVAL if
// a line does not parse (the previous table is kept and the line is logged).
int ish_netpolicy_set_rules(uint64_t generation, const char *const *rules, size_t count);

// The master switch, off at start.
void ish_netpolicy_set_enabled(bool enabled);
bool ish_netpolicy_enabled(void);

// Optional: decides the calls no rule matches. Returns true to deny. Called
// on the guest task's thread with no lock held; must not block for long.
typedef bool (*ish_netpolicy_hook_t)(const struct ish_netpolicy_query *query, void *ctx);
void ish_netpolicy_set_hook(ish_netpolicy_hook_t hook, void *ctx);

// The same with more to say, asked after the hook: 0 to allow, or a negative error
// number of Linux's for the call to fail with; and it may redirect.
typedef int (*ish_netpolicy_decider_t)(struct ish_netpolicy_query *query, void *ctx);
void ish_netpolicy_set_decider(ish_netpolicy_decider_t decider, void *ctx);

// The decision for one query: 0, or a negative error number of Linux's. Logs and
// counts as described above. sock.c calls this; exposed for tests and for other
// callers.
int ish_netpolicy_decide(struct ish_netpolicy_query *query);
// The same for who does not redirect: true = deny.
bool ish_netpolicy_check(const struct ish_netpolicy_query *query);

struct ish_netpolicy_stats {
    bool enabled;
    uint64_t generation;
    uint32_t rules;
    uint64_t checked;   // queries looked at (switch on)
    uint64_t denied;    // by a deny rule, a limit or the hook
    uint64_t limited;   // of which by a limit rule
    uint64_t redirected;
    uint64_t logged;    // processes that got their one log line
};
void ish_netpolicy_stats(struct ish_netpolicy_stats *out);

// "key value" lines: the stats, then one "rule <tag> hits=<n>" per rule.
// Writes at most size bytes including the NUL; returns the length it needed.
size_t ish_netpolicy_describe(char *buf, size_t size);

// For the command-line build only (main.c, ISH_NETPOLICY_RULES=<file>):
// the rules of a host file, one per line ('#' starts a comment line, blank
// lines are skipped), as generation 1, and the switch on. Returns 0 or
// -errno.
int ish_netpolicy_load_file(const char *path);

// For sock.c: true while the switch is on and a table or a hook is set.
extern volatile int ish_netpolicy_active;
static inline bool ish_netpolicy_on(void) {
    return __atomic_load_n(&ish_netpolicy_active, __ATOMIC_RELAXED) != 0;
}

#endif
