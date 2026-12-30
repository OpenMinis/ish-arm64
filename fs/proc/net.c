#include <stddef.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "fs/proc.h"
#include "fs/netlink.h"
#include "fs/sock.h"
#include "fs/netns.h"
#include "kernel/task.h"

// /proc/net/dev - one line per interface the host has, with the host's own
// counters. The same snapshot answers RTM_GETLINK (fs/netlink.c), so `ip
// link`, getifaddrs() and this file name the same interfaces.
static int proc_show_net_dev(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Inter-|   Receive                                                |  Transmit\n");
    proc_printf(buf, " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");

    struct netlink_host_link *links;
    struct netlink_host_addr *addrs;
    size_t n_links, n_addrs;
    netlink_host_snapshot(&links, &n_links, &addrs, &n_addrs);
    for (size_t i = 0; i < n_links; i++) {
        const struct netlink_host_link *l = &links[i];
        proc_printf(buf, "%6s: %7llu %7llu %4llu %4llu    0     0          0 %9llu",
                    l->name, (unsigned long long) l->rx_bytes, (unsigned long long) l->rx_packets,
                    (unsigned long long) l->rx_errs, (unsigned long long) l->rx_drop,
                    (unsigned long long) l->rx_multicast);
        proc_printf(buf, " %8llu %7llu %4llu    0    0 %5llu       0          0\n",
                    (unsigned long long) l->tx_bytes, (unsigned long long) l->tx_packets,
                    (unsigned long long) l->tx_errs, (unsigned long long) l->collisions);
    }
    netlink_host_free(links, addrs);
    return 0;
}


// === /sys/class/net ===
// One directory per host interface, with what programs read of it: address,
// flags, mtu, operstate, carrier, type and the statistics (node_exporter,
// netdata, psutil, scripts that read an interface's address or counters).
// entry->fd is the host ifindex; each file takes a fresh snapshot, as the
// interfaces may change.
static bool sys_net_find(struct proc_entry *entry, struct netlink_host_link *out) {
    struct netlink_host_link *links;
    struct netlink_host_addr *addrs;
    size_t n_links, n_addrs;
    netlink_host_snapshot(&links, &n_links, &addrs, &n_addrs);
    bool found = false;
    for (size_t i = 0; i < n_links; i++) {
        if (links[i].index == (unsigned) entry->fd) {
            *out = links[i];
            found = true;
            break;
        }
    }
    netlink_host_free(links, addrs);
    return found;
}
#define SYS_NET_FILE(file, ...) \
    static int sys_net_##file##_show(struct proc_entry *entry, struct proc_data *buf) { \
        struct netlink_host_link l; \
        if (!sys_net_find(entry, &l)) \
            return _ENODEV; \
        proc_printf(buf, __VA_ARGS__); \
        return 0; \
    }
static const char *const sys_net_operstates[] = {"unknown", "notpresent", "down", "lowerlayerdown", "testing", "dormant", "up"};
SYS_NET_FILE(address, "%02x:%02x:%02x:%02x:%02x:%02x\n", l.lladdr[0], l.lladdr[1], l.lladdr[2], l.lladdr[3], l.lladdr[4], l.lladdr[5])
SYS_NET_FILE(addr_len, "%d\n", 6)
SYS_NET_FILE(carrier, "%d\n", (l.flags & 0x40 /* IFF_RUNNING */) != 0)
SYS_NET_FILE(dev_id, "%s\n", "0x0")
SYS_NET_FILE(flags, "0x%x\n", l.flags)
SYS_NET_FILE(ifindex, "%u\n", l.index)
SYS_NET_FILE(mtu, "%u\n", l.mtu)
SYS_NET_FILE(operstate, "%s\n", l.operstate < 7 ? sys_net_operstates[l.operstate] : "unknown")
SYS_NET_FILE(tx_queue_len, "%d\n", 1000)
SYS_NET_FILE(type, "%u\n", l.arphrd)
SYS_NET_FILE(rx_bytes, "%llu\n", (unsigned long long) l.rx_bytes)
SYS_NET_FILE(rx_packets, "%llu\n", (unsigned long long) l.rx_packets)
SYS_NET_FILE(rx_errors, "%llu\n", (unsigned long long) l.rx_errs)
SYS_NET_FILE(rx_dropped, "%llu\n", (unsigned long long) l.rx_drop)
SYS_NET_FILE(multicast, "%llu\n", (unsigned long long) l.rx_multicast)
SYS_NET_FILE(tx_bytes, "%llu\n", (unsigned long long) l.tx_bytes)
SYS_NET_FILE(tx_packets, "%llu\n", (unsigned long long) l.tx_packets)
SYS_NET_FILE(tx_errors, "%llu\n", (unsigned long long) l.tx_errs)
SYS_NET_FILE(tx_dropped, "%d\n", 0)
SYS_NET_FILE(collisions, "%llu\n", (unsigned long long) l.collisions)
static struct proc_children sys_net_statistics_children = PROC_CHILDREN({
    {"collisions", .show = sys_net_collisions_show},
    {"multicast", .show = sys_net_multicast_show},
    {"rx_bytes", .show = sys_net_rx_bytes_show},
    {"rx_dropped", .show = sys_net_rx_dropped_show},
    {"rx_errors", .show = sys_net_rx_errors_show},
    {"rx_packets", .show = sys_net_rx_packets_show},
    {"tx_bytes", .show = sys_net_tx_bytes_show},
    {"tx_dropped", .show = sys_net_tx_dropped_show},
    {"tx_errors", .show = sys_net_tx_errors_show},
    {"tx_packets", .show = sys_net_tx_packets_show},
});
static struct proc_children sys_net_if_children = PROC_CHILDREN({
    {"addr_len", .show = sys_net_addr_len_show},
    {"address", .show = sys_net_address_show},
    {"carrier", .show = sys_net_carrier_show},
    {"dev_id", .show = sys_net_dev_id_show},
    {"flags", .show = sys_net_flags_show},
    {"ifindex", .show = sys_net_ifindex_show},
    {"iflink", .show = sys_net_ifindex_show},
    {"mtu", .show = sys_net_mtu_show},
    {"operstate", .show = sys_net_operstate_show},
    {"statistics", S_IFDIR, .children = &sys_net_statistics_children},
    {"tx_queue_len", .show = sys_net_tx_queue_len_show},
    {"type", .show = sys_net_type_show},
});
static void sys_net_if_getname(struct proc_entry *entry, char *buf) {
    struct netlink_host_link l;
    strcpy(buf, sys_net_find(entry, &l) ? l.name : "?");
}
static struct proc_dir_entry sys_net_if = {NULL, S_IFDIR, .getname = sys_net_if_getname, .children = &sys_net_if_children};
static bool sys_net_readdir(struct proc_entry *UNUSED(entry), uint64_t *index, struct proc_entry *next_entry) {
    struct netlink_host_link *links;
    struct netlink_host_addr *addrs;
    size_t n_links, n_addrs;
    netlink_host_snapshot(&links, &n_links, &addrs, &n_addrs);
    bool more = *index < n_links;
    if (more) {
        *next_entry = (struct proc_entry) {&sys_net_if, .fd = (sdword_t) links[*index].index};
        (*index)++;
    }
    netlink_host_free(links, addrs);
    return more;
}
bool proc_readdir_none(struct proc_entry *entry, uint64_t *index, struct proc_entry *next_entry);
struct proc_children sys_class_children = PROC_CHILDREN({
    // Empty classes: no block devices, batteries, fans or thermal zones to
    // show, but the directories exist, as psutil's sensors_* and glances expect.
    {"block", S_IFDIR, .readdir = proc_readdir_none},
    {"hwmon", S_IFDIR, .readdir = proc_readdir_none},
    {"net", S_IFDIR, .readdir = sys_net_readdir},
    {"power_supply", S_IFDIR, .readdir = proc_readdir_none},
    {"thermal", S_IFDIR, .readdir = proc_readdir_none},
    {"video4linux", S_IFDIR, .readdir = sys_video_class_readdir},
});

// /proc/net/if_inet6 - the host's IPv6 addresses, in Linux's format:
// address ifindex prefixlen scope flags name
static int proc_show_net_if_inet6(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct netlink_host_link *links;
    struct netlink_host_addr *addrs;
    size_t n_links, n_addrs;
    netlink_host_snapshot(&links, &n_links, &addrs, &n_addrs);
    for (size_t i = 0; i < n_addrs; i++) {
        const struct netlink_host_addr *a = &addrs[i];
        if (a->family != 10)
            continue;
        for (int b = 0; b < 16; b++)
            proc_printf(buf, "%02x", a->local[b]);
        // Linux's scope byte here: 0x10 host, 0x20 link, 0x00 global.
        unsigned scope = a->scope == 254 ? 0x10 : a->scope == 253 ? 0x20 : 0x00;
        proc_printf(buf, " %02x %02x %02x 80 %8s\n", a->index & 0xff, a->prefixlen, scope, a->name);
    }
    netlink_host_free(links, addrs);
    return 0;
}

// /proc/net/route - the host's IPv4 routes in Linux's format (route -n,
// netstat -r, jc, the scripts that read the default gateway from here). A
// Linux host's own file is the same thing; elsewhere it is the table netlink
// RTM_GETROUTE answers from.
static int proc_show_net_route(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "%-127s\n", "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT");
#if defined(__linux__)
    FILE *f = fopen("/proc/net/route", "r");
    if (f != NULL) {
        char line[512];
        if (fgets(line, sizeof(line), f) != NULL)   // the header, printed above
            while (fgets(line, sizeof(line), f) != NULL)
                proc_printf(buf, "%s", line);
        fclose(f);
    }
#else
    struct netlink_host_route4 *routes;
    size_t n = netlink_host_routes4(&routes);
    struct netlink_host_link *links;
    struct netlink_host_addr *addrs;
    size_t n_links, n_addrs;
    netlink_host_snapshot(&links, &n_links, &addrs, &n_addrs);
    for (size_t i = 0; i < n; i++) {
        const struct netlink_host_route4 *r = &routes[i];
        const char *name = "*";
        for (size_t j = 0; j < n_links; j++)
            if (links[j].index == r->ifindex)
                name = links[j].name;
        unsigned flags = 1 /* RTF_UP */ | (r->gateway ? 2 /* RTF_GATEWAY */ : 0) | (r->mask == 0xffffffffu ? 4 /* RTF_HOST */ : 0);
        // Linux prints the address words as they sit in memory: on a
        // little-endian machine 10.1.1.2 reads 0201010A.
        char line[160];
        snprintf(line, sizeof(line), "%s\t%08X\t%08X\t%04X\t%d\t%u\t%d\t%08X\t%d\t%u\t%u",
                 name, r->dst, r->gw, flags, 0, 0, 0, r->mask, 0, 0, 0);
        proc_printf(buf, "%-127s\n", line);
    }
    netlink_host_free(links, addrs);
    free(routes);
#endif
    return 0;
}
// /proc/net/arp - the header alone: the host's neighbour table is not read.
static int proc_show_net_arp(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "IP address       HW type     Flags       HW address            Mask     Device\n");
    return 0;
}

// --- the sockets, for tcp, tcp6, udp, udp6, unix, sockstat and snmp ---
// Linux lists the kernel's sockets; ours come from the fd tables of every
// process (a socket shared by several, once), with the host's view of the
// addresses and the adhoc inode (fs/adhoc.c) that the /proc/<pid>/fd link
// shows too, so lsof -i, ss -p and fuser pair rows with processes. Counters
// Linux keeps per protocol (segments, errors) are not kept here: they read
// 0, and what is listed is what exists.
struct net_sock {
    struct fd *fd;
    int domain, type;
    unsigned long inode;
    uid_t_ uid;
    bool listening, connected;
    struct sockaddr_storage local, remote;
    socklen_t local_len, remote_len;
};
typedef void (*net_sock_fn)(const struct net_sock *s, void *arg);

static void net_sockets(net_sock_fn fn, void *arg) {
    struct fd **done = NULL;
    size_t n_done = 0, cap = 0;
    for (pid_t_ pid = 1; pid <= MAX_PID; pid++) {
        // the table with a reference of our own, then pids_lock dropped
        // before files->lock, in the order fs/proc/pid.c keeps
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        struct fdtable *files = NULL;
        uid_t_ uid = 0;
        if (task != NULL && task_is_leader(task)) {
            lock(&task->general_lock);
            files = task->files;
            if (files != NULL)
                files->refcount++;
            unlock(&task->general_lock);
            uid = task->uid;
        }
        unlock(&pids_lock);
        if (files == NULL)
            continue;
        lock(&files->lock);
        for (unsigned i = 0; i < files->size; i++) {
            struct fd *fd = files->files[i];
            if (fd == NULL || fd->ops != &socket_fdops || (fd->socket.net != NULL && &fd->socket.net->ns != ns_current(NS_NET)))
                continue;
            size_t k = 0;
            while (k < n_done && done[k] != fd)
                k++;
            if (k < n_done)
                continue;
            if (n_done == cap) {
                struct fd **bigger = realloc(done, (cap ? cap * 2 : 64) * sizeof(*done));
                if (bigger != NULL) {
                    done = bigger;
                    cap = cap ? cap * 2 : 64;
                }
            }
            if (n_done < cap)
                done[n_done++] = fd;
            struct net_sock s = {.fd = fd, .domain = fd->socket.domain, .type = fd->socket.type,
                                 .inode = (unsigned long) fd->stat.inode, .uid = uid,
                                 .listening = fd->socket.listening};
            if (fd->real_fd >= 0) {
                int on = 0;
                socklen_t len = sizeof(on);
                if (getsockopt(fd->real_fd, SOL_SOCKET, SO_ACCEPTCONN, &on, &len) == 0 && on)
                    s.listening = true;
                if (netns_apart(fd)) {
                    netns_getsockname(fd, &s.local, &s.local_len);
                    s.connected = netns_getpeername(fd, &s.remote, &s.remote_len) == 0;
                    if (!s.connected)
                        s.remote_len = 0;
                } else if (s.domain == AF_INET_ || s.domain == AF_INET6_) {
                    s.local_len = sizeof(s.local);
                    if (getsockname(fd->real_fd, (struct sockaddr *) &s.local, &s.local_len) < 0)
                        s.local_len = 0;
                    s.remote_len = sizeof(s.remote);
                    if (getpeername(fd->real_fd, (struct sockaddr *) &s.remote, &s.remote_len) == 0)
                        s.connected = true;
                    else
                        s.remote_len = 0;
                }
            }
            if (s.domain == AF_LOCAL_ && fd->socket.unix_peer != NULL)
                s.connected = true;
            fn(&s, arg);
        }
        unlock(&files->lock);
        fdtable_release(files);
    }
    free(done);
}

// Linux's tcp states
#define TCP_ESTABLISHED_ 1
#define TCP_CLOSE_ 7
#define TCP_LISTEN_ 10

static int net_state(const struct net_sock *s) {
    if (s->listening)
        return TCP_LISTEN_;
    return s->connected ? TCP_ESTABLISHED_ : TCP_CLOSE_;
}

// an address as /proc/net/tcp has it: the bytes in memory order, read as
// little-endian words, and the port in host order
static void net_addr(struct proc_data *buf, int domain, const struct sockaddr_storage *a, socklen_t len) {
    if (domain == AF_INET6_) {
        uint32_t w[4] = {0};
        uint16_t port = 0;
        if (len >= sizeof(struct sockaddr_in6) && a->ss_family == AF_INET6) {
            const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *) a;
            memcpy(w, &in6->sin6_addr, 16);
            port = ntohs(in6->sin6_port);
        } else if (len >= sizeof(struct sockaddr_in) && a->ss_family == AF_INET) {
            // a v4 socket of a v6 one: shown as v4-mapped, as Linux does
            const struct sockaddr_in *in = (const struct sockaddr_in *) a;
            w[2] = 0xffff0000u;
            memcpy(&w[3], &in->sin_addr, 4);
            port = ntohs(in->sin_port);
        }
        proc_printf(buf, "%08X%08X%08X%08X:%04X", w[0], w[1], w[2], w[3], port);
    } else {
        uint32_t w = 0;
        uint16_t port = 0;
        if (len >= sizeof(struct sockaddr_in) && a->ss_family == AF_INET) {
            const struct sockaddr_in *in = (const struct sockaddr_in *) a;
            memcpy(&w, &in->sin_addr, 4);
            port = ntohs(in->sin_port);
        }
        proc_printf(buf, "%08X:%04X", w, port);
    }
}

struct net_table {
    struct proc_data *buf;
    int domain, type;
    int n;
};

static void net_inet_row(const struct net_sock *s, void *arg) {
    struct net_table *t = arg;
    if (s->domain != t->domain || s->type != t->type)
        return;
    proc_printf(t->buf, t->type == SOCK_STREAM_ ? "%4d: " : "%5d: ", t->n++);
    net_addr(t->buf, t->domain, &s->local, s->local_len);
    proc_printf(t->buf, " ");
    net_addr(t->buf, t->domain, &s->remote, s->remote_len);
    // st tx_queue:rx_queue tr:tm->when retrnsmt uid timeout inode, then the
    // fields only the kernel has: refcount, pointer, (tcp) rto ato qack cwnd
    // ssthresh, (udp) drops
    proc_printf(t->buf, " %02X %08X:%08X %02X:%08lX %08X %5u %8d %lu 1 0000000000000000",
                net_state(s), 0, 0, 0, 0ul, 0, (unsigned) s->uid, 0, s->inode);
    if (t->type == SOCK_STREAM_)
        proc_printf(t->buf, " 100 0 0 10 -1\n");
    else
        proc_printf(t->buf, " 0\n");
}

static int net_inet_table(struct proc_data *buf, int domain, int type) {
    const char *addrs = domain == AF_INET6_ ?
        "local_address                         remote_address                       " : "local_address rem_address  ";
    proc_printf(buf, "  sl  %s st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode%s\n", addrs,
                type == SOCK_STREAM_ ? "" : " ref pointer drops");
    struct net_table t = {.buf = buf, .domain = domain, .type = type};
    net_sockets(net_inet_row, &t);
    return 0;
}
static int proc_show_net_tcp(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return net_inet_table(buf, AF_INET_, SOCK_STREAM_);
}
static int proc_show_net_tcp6(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return net_inet_table(buf, AF_INET6_, SOCK_STREAM_);
}
static int proc_show_net_udp(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return net_inet_table(buf, AF_INET_, SOCK_DGRAM_);
}
static int proc_show_net_udp6(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return net_inet_table(buf, AF_INET6_, SOCK_DGRAM_);
}

// /proc/net/unix: Num RefCount Protocol Flags Type St Inode Path. Flags
// 0x10000 marks a listener (__SO_ACCEPTCON), St 1 unconnected, 3 connected;
// an abstract name is shown with @ for its leading NUL.
static void net_unix_row(const struct net_sock *s, void *arg) {
    struct net_table *t = arg;
    if (s->domain != AF_LOCAL_)
        return;
    proc_printf(t->buf, "%016lx: %08X %08X %08X %04X %02X %5lu", s->inode, 1, 0, s->listening ? 0x10000 : 0,
                (unsigned) s->type, s->connected ? 3 : 1, s->inode);
    size_t len = s->fd->socket.unix_name_len;
    if (len > 0) {
        const char *name = s->fd->socket.unix_name;
        if (name[0] == '\0')
            proc_printf(t->buf, " @%.*s", (int) (len - 1), name + 1);
        else
            proc_printf(t->buf, " %.*s", (int) len, name);
    }
    proc_printf(t->buf, "\n");
}
static int proc_show_net_unix(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    struct net_table t = {.buf = buf};
    net_sockets(net_unix_row, &t);
    return 0;
}

// counts for sockstat, sockstat6 and snmp
struct net_counts {
    unsigned sockets, tcp4, tcp6, udp4, udp6, established;
};
static void net_count(const struct net_sock *s, void *arg) {
    struct net_counts *c = arg;
    c->sockets++;
    if (s->type == SOCK_STREAM_ && (s->domain == AF_INET_ || s->domain == AF_INET6_)) {
        *(s->domain == AF_INET_ ? &c->tcp4 : &c->tcp6) += 1;
        if (s->connected && !s->listening)
            c->established++;
    } else if (s->type == SOCK_DGRAM_ && (s->domain == AF_INET_ || s->domain == AF_INET6_)) {
        *(s->domain == AF_INET_ ? &c->udp4 : &c->udp6) += 1;
    }
}
static int proc_show_net_sockstat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct net_counts c = {0};
    net_sockets(net_count, &c);
    proc_printf(buf, "sockets: used %u\n", c.sockets);
    proc_printf(buf, "TCP: inuse %u orphan 0 tw 0 alloc %u mem 0\n", c.tcp4, c.tcp4);
    proc_printf(buf, "UDP: inuse %u mem 0\n", c.udp4);
    proc_printf(buf, "UDPLITE: inuse 0\nRAW: inuse 0\nFRAG: inuse 0 memory 0\n");
    return 0;
}
static int proc_show_net_sockstat6(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct net_counts c = {0};
    net_sockets(net_count, &c);
    proc_printf(buf, "TCP6: inuse %u\nUDP6: inuse %u\nUDPLITE6: inuse 0\nRAW6: inuse 0\nFRAG6: inuse 0 memory 0\n",
                c.tcp6, c.udp6);
    return 0;
}

// A header line of names and a line of values, Linux's layout for snmp and
// netstat: readers (Go procfs, psutil, netstat -s, node_exporter) pair the
// two by position, any set of names is fine
static void net_table_zero(struct proc_data *buf, const char *prefix, const char *names, const char *values) {
    proc_printf(buf, "%s: %s\n%s:", prefix, names, prefix);
    if (values != NULL) {
        proc_printf(buf, " %s\n", values);
        return;
    }
    for (const char *p = names; *p != '\0';) {
        while (*p == ' ')
            p++;
        if (*p == '\0')
            break;
        proc_printf(buf, " 0");
        while (*p != '\0' && *p != ' ')
            p++;
    }
    proc_printf(buf, "\n");
}
static int proc_show_net_snmp(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct net_counts c = {0};
    net_sockets(net_count, &c);
    net_table_zero(buf, "Ip", "Forwarding DefaultTTL InReceives InHdrErrors InAddrErrors ForwDatagrams InUnknownProtos "
                   "InDiscards InDelivers OutRequests OutDiscards OutNoRoutes ReasmTimeout ReasmReqds ReasmOKs ReasmFails "
                   "FragOKs FragFails FragCreates OutTransmits",
                   "2 64 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
    net_table_zero(buf, "Icmp", "InMsgs InErrors InCsumErrors InDestUnreachs InTimeExcds InParmProbs InSrcQuenchs "
                   "InRedirects InEchos InEchoReps InTimestamps InTimestampReps InAddrMasks InAddrMaskReps OutMsgs "
                   "OutErrors OutRateLimitGlobal OutRateLimitHost OutDestUnreachs OutTimeExcds OutParmProbs OutSrcQuenchs "
                   "OutRedirects OutEchos OutEchoReps OutTimestamps OutTimestampReps OutAddrMasks OutAddrMaskReps", NULL);
    net_table_zero(buf, "IcmpMsg", "InType3 OutType3", NULL);
    char tcp[128];
    snprintf(tcp, sizeof(tcp), "1 200 120000 -1 0 0 0 0 %u 0 0 0 0 0 0", c.established);
    net_table_zero(buf, "Tcp", "RtoAlgorithm RtoMin RtoMax MaxConn ActiveOpens PassiveOpens AttemptFails EstabResets "
                   "CurrEstab InSegs OutSegs RetransSegs InErrs OutRsts InCsumErrors", tcp);
    net_table_zero(buf, "Udp", "InDatagrams NoPorts InErrors OutDatagrams RcvbufErrors SndbufErrors InCsumErrors "
                   "IgnoredMulti MemErrors", NULL);
    net_table_zero(buf, "UdpLite", "InDatagrams NoPorts InErrors OutDatagrams RcvbufErrors SndbufErrors InCsumErrors "
                   "IgnoredMulti MemErrors", NULL);
    return 0;
}
static int proc_show_net_netstat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    net_table_zero(buf, "TcpExt", "SyncookiesSent SyncookiesRecv SyncookiesFailed EmbryonicRsts PruneCalled RcvPruned "
                   "OfoPruned OutOfWindowIcmps LockDroppedIcmps ArpFilter TW TWRecycled TWKilled PAWSActive PAWSEstab "
                   "DelayedACKs DelayedACKLocked DelayedACKLost ListenOverflows ListenDrops TCPHPHits TCPPureAcks TCPHPAcks "
                   "TCPRenoRecovery TCPSackRecovery TCPSACKReneging TCPSACKReorder TCPRenoReorder TCPTSReorder TCPFullUndo "
                   "TCPPartialUndo TCPDSACKUndo TCPLossUndo TCPLostRetransmit TCPRenoFailures TCPSackFailures TCPLossFailures "
                   "TCPFastRetrans TCPSlowStartRetrans TCPTimeouts TCPLossProbes TCPLossProbeRecovery TCPRenoRecoveryFail "
                   "TCPSackRecoveryFail TCPRcvCollapsed TCPDSACKOldSent TCPDSACKOfoSent TCPDSACKRecv TCPDSACKOfoRecv "
                   "TCPAbortOnData TCPAbortOnClose TCPAbortOnMemory TCPAbortOnTimeout TCPAbortOnLinger TCPAbortFailed "
                   "TCPMemoryPressures TCPMemoryPressuresChrono TCPSACKDiscard TCPDSACKIgnoredOld TCPDSACKIgnoredNoUndo "
                   "TCPSpuriousRTOs TCPMD5NotFound TCPMD5Unexpected TCPMD5Failure TCPSackShifted TCPSackMerged "
                   "TCPSackShiftFallback TCPBacklogDrop PFMemallocDrop TCPMinTTLDrop TCPDeferAcceptDrop IPReversePathFilter "
                   "TCPTimeWaitOverflow TCPReqQFullDoCookies TCPReqQFullDrop TCPRetransFail TCPRcvCoalesce TCPOFOQueue "
                   "TCPOFODrop TCPOFOMerge TCPChallengeACK TCPSYNChallenge TCPFastOpenActive TCPFastOpenActiveFail "
                   "TCPFastOpenPassive TCPFastOpenPassiveFail TCPFastOpenListenOverflow TCPFastOpenCookieReqd "
                   "TCPFastOpenBlackhole TCPSpuriousRtxHostQueues BusyPollRxPackets TCPAutoCorking TCPFromZeroWindowAdv "
                   "TCPToZeroWindowAdv TCPWantZeroWindowAdv TCPSynRetrans TCPOrigDataSent TCPHystartTrainDetect "
                   "TCPHystartTrainCwnd TCPHystartDelayDetect TCPHystartDelayCwnd TCPACKSkippedSynRecv TCPACKSkippedPAWS "
                   "TCPACKSkippedSeq TCPACKSkippedFinWait2 TCPACKSkippedTimeWait TCPACKSkippedChallenge TCPWinProbe "
                   "TCPKeepAlive TCPMTUPFail TCPMTUPSuccess TCPDelivered TCPDeliveredCE TCPAckCompressed TCPZeroWindowDrop "
                   "TCPRcvQDrop TCPWqueueTooBig TCPFastOpenPassiveAltKey TcpTimeoutRehash TcpDuplicateDataRehash "
                   "TCPDSACKRecvSegs TCPDSACKIgnoredDubious TCPMigrateReqSuccess TCPMigrateReqFailure TCPPLBRehash", NULL);
    net_table_zero(buf, "IpExt", "InNoRoutes InTruncatedPkts InMcastPkts OutMcastPkts InBcastPkts OutBcastPkts InOctets "
                   "OutOctets InMcastOctets OutMcastOctets InBcastOctets OutBcastOctets InCsumErrors InNoECTPkts InECT1Pkts "
                   "InECT0Pkts InCEPkts ReasmOverlaps", NULL);
    return 0;
}

#define PROC_NET_FILES \
    {"arp", .show = proc_show_net_arp}, \
    {"dev", .show = proc_show_net_dev}, \
    {"if_inet6", .show = proc_show_net_if_inet6}, \
    {"route", .show = proc_show_net_route}, \
    {"tcp", .show = proc_show_net_tcp}, \
    {"tcp6", .show = proc_show_net_tcp6}, \
    {"udp", .show = proc_show_net_udp}, \
    {"udp6", .show = proc_show_net_udp6}, \
    {"unix", .show = proc_show_net_unix}, \
    {"sockstat", .show = proc_show_net_sockstat}, \
    {"sockstat6", .show = proc_show_net_sockstat6}, \
    {"snmp", .show = proc_show_net_snmp}, \
    {"netstat", .show = proc_show_net_netstat},

// /proc/net directory entries
struct proc_dir_entry proc_net_entries[] = {
    PROC_NET_FILES
};
#define PROC_NET_LEN (sizeof(proc_net_entries)/sizeof(proc_net_entries[0]))

static bool proc_net_readdir(struct proc_entry *UNUSED(entry), uint64_t *index, struct proc_entry *next_entry) {
    if (*index < PROC_NET_LEN) {
        *next_entry = (struct proc_entry) {&proc_net_entries[*index], *index, NULL, NULL, 0, 0};
        (*index)++;
        return true;
    }
    return false;
}

// The files of /proc/net and of /proc/<pid>/net: the same, but a table each,
// as an entry knows its parent directory (struct proc_dir_entry)
struct proc_children proc_net_children = PROC_CHILDREN({
    PROC_NET_FILES
});
struct proc_children proc_pid_net_children = PROC_CHILDREN({
    PROC_NET_FILES
});
