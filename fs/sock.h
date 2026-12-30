#ifndef SYS_SOCK_H
#define SYS_SOCK_H

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include "kernel/errno.h"
#include "fs/fd.h"
#include "misc.h"
#include "debug.h"

extern const struct fd_ops socket_fdops;   // fs/sock.c: every socket's, the mark of one in an fd table

int_t sys_socketcall(dword_t call_num, addr_t args_addr);

int_t sys_socket(dword_t domain, dword_t type, dword_t protocol);
int_t sys_bind(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len);
int_t sys_connect(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len);
int_t sys_listen(fd_t sock_fd, int_t backlog);
int_t sys_accept(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr);
int_t sys_accept4(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr, int_t flags);
int_t sys_getsockname(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr);
int_t sys_getpeername(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr);
int_t sys_socketpair(dword_t domain, dword_t type, dword_t protocol, addr_t sockets_addr);
int_t sys_sendto(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, dword_t sockaddr_len);
int_t sys_recvfrom(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, addr_t sockaddr_len_addr);
int_t sys_shutdown(fd_t sock_fd, dword_t how);
int_t sys_setsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, dword_t value_len);
int_t sys_getsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, addr_t len_addr);
int_t sys_sendmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags);
int_t sys_recvmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags);
int_t sys_sendmmsg(fd_t sock_fd, addr_t msgvec_addr, uint_t msgvec_len, int_t flags);
int_t sys_recvmmsg(fd_t sock_fd, addr_t msg_vec, uint_t vec_len, int_t flags, addr_t timeout_addr);

#define SOCKADDR_DATA_MAX 108

struct sockaddr_ {
    uint16_t family;
    char data[14];
};
struct sockaddr_max_ {
    uint16_t family;
    char data[SOCKADDR_DATA_MAX];
};

size_t sockaddr_size(void *p);
// result comes from malloc
struct sockaddr *sockaddr_to_real(void *p);

struct msghdr_ {
    addr_t msg_name;
    uint_t msg_namelen;
    addr_t msg_iov;
    uint_t msg_iovlen;
    addr_t msg_control;
    uint_t msg_controllen;
    int_t msg_flags;
};

#ifdef GUEST_64BIT
// ARM64 Linux uses 64-bit pointers and size_t in msghdr
struct msghdr64_ {
    uint64_t msg_name;       // void *
    uint32_t msg_namelen;    // socklen_t
    uint32_t _pad0;
    uint64_t msg_iov;        // struct iovec *
    uint64_t msg_iovlen;     // size_t
    uint64_t msg_control;    // void *
    uint64_t msg_controllen; // size_t
    int32_t  msg_flags;
    int32_t  _pad1;
};
#endif

// The guest's struct cmsghdr. Linux's cmsg_len is a size_t (musl and glibc
// on 64-bit put a socklen_t and 4 bytes of padding there, which is the same
// thing little-endian), so on a 64-bit guest the header is 16 bytes, the data
// starts at 16, and every message is aligned to 8; on a 32-bit guest it is
// 12, 12 and 4. sizeof(struct cmsghdr_) is that header on both.
struct cmsghdr_ {
#ifdef GUEST_64BIT
    qword_t len;
#else
    dword_t len;
#endif
    int_t level;
    int_t type;
    uint8_t data[];
};
#define SCM_RIGHTS_ 1
#define SCM_CREDENTIALS_ 2
#define CMSG_ALIGN_(len) (((len) + sizeof(addr_t) - 1) & ~(sizeof(addr_t) - 1))
// as Linux's __cmsg_nxthdr: the next header, if a whole one fits before the
// end. The caller has checked that cmsg->len fits (sys_sendmsg does).
#define CMSG_NXTHDR_(cmsg, mhdr_end) \
        (CMSG_ALIGN_((size_t) (cmsg)->len) + sizeof(struct cmsghdr_) > (size_t) ((mhdr_end) - (uint8_t *) (cmsg)) \
        ? NULL : (struct cmsghdr_ *) ((uint8_t *) (cmsg) + CMSG_ALIGN_((size_t) (cmsg)->len)))

struct scm {
    struct list queue;
    uint64_t serial;    // of those that were queued, no two alike
    struct scm *next_to_free;
    // SCM_CREDENTIALS: given by the sender, or its own when either end set
    // SO_PASSCRED (then a message may carry credentials and no fds)
    bool has_cred;
    struct ucred_ cred;
    unsigned num_fds;
    struct fd *fds[];
};

#define PF_LOCAL_ 1
#define PF_INET_ 2
#define PF_INET6_ 10
#define AF_LOCAL_ PF_LOCAL_
#define AF_INET_ PF_INET_
#define AF_INET6_ PF_INET6_
static inline int sock_family_to_real(int fake) {
    switch (fake) {
        case PF_LOCAL_: return PF_LOCAL;
        case PF_INET_: return PF_INET;
        case PF_INET6_: return PF_INET6;
    }
    return -1;
}
static inline int sock_family_from_real(int fake) {
    switch (fake) {
        case PF_LOCAL: return PF_LOCAL_;
        case PF_INET: return PF_INET_;
        case PF_INET6: return PF_INET6_;
    }
    return -1;
}

#define SOCK_STREAM_ 1
#define SOCK_DGRAM_ 2
#define SOCK_RAW_ 3
#define SOCK_SEQPACKET_ 5
#define SOCK_NONBLOCK_ 0x800
#define SOCK_CLOEXEC_ 0x80000

static inline int sock_type_to_real(int type, int protocol) {
    switch (type & 0xff) {
        case SOCK_STREAM_:
            if (protocol != 0 && protocol != IPPROTO_TCP)
                return -1;
            return SOCK_STREAM;
        case SOCK_DGRAM_:
            switch (protocol) {
                default:
                    return -1;
                case 0:
                case IPPROTO_UDP:
                case IPPROTO_ICMP:
                case IPPROTO_ICMPV6:
                    break;
            }
            return SOCK_DGRAM;
        case SOCK_RAW_:
            switch (protocol) {
                default:
                    return -1;
                case IPPROTO_RAW:
                case IPPROTO_UDP:
                case IPPROTO_ICMP:
                case IPPROTO_ICMPV6:
                    break;
            }
            return SOCK_DGRAM;
        case SOCK_SEQPACKET_:
            // macOS doesn't support SOCK_SEQPACKET; for AF_UNIX,
            // SOCK_STREAM is functionally equivalent (reliable, ordered,
            // bidirectional). Rust std uses SOCK_SEQPACKET for spawn pipes.
            if (protocol != 0)
                return -1;
            return SOCK_STREAM;
    }
    return -1;
}

#define MSG_OOB_ 0x1
#define MSG_PEEK_ 0x2
#define MSG_CTRUNC_  0x8
#define MSG_TRUNC_  0x20
#define MSG_DONTWAIT_ 0x40
#define MSG_EOR_    0x80
#define MSG_WAITALL_ 0x100
#define MSG_CMSG_CLOEXEC_ 0x40000000

static inline int sock_flags_to_real(int fake) {
    int real = 0;
    if (fake & MSG_OOB_) real |= MSG_OOB;
    if (fake & MSG_PEEK_) real |= MSG_PEEK;
    if (fake & MSG_CTRUNC_) real |= MSG_CTRUNC;
    if (fake & MSG_TRUNC_) real |= MSG_TRUNC;
    if (fake & MSG_DONTWAIT_) real |= MSG_DONTWAIT;
    if (fake & MSG_EOR_) real |= MSG_EOR;
    if (fake & MSG_WAITALL_) real |= MSG_WAITALL;
    if (fake & ~(MSG_OOB_|MSG_PEEK_|MSG_CTRUNC_|MSG_TRUNC_|MSG_DONTWAIT_|MSG_EOR_|MSG_WAITALL_|MSG_CMSG_CLOEXEC_))
        TRACE("unimplemented socket flags %d\n", fake);
    return real;
}
static inline int sock_flags_from_real(int real) {
    int fake = 0;
    if (real & MSG_OOB) fake |= MSG_OOB_;
    if (real & MSG_PEEK) fake |= MSG_PEEK_;
    if (real & MSG_CTRUNC) fake |= MSG_CTRUNC_;
    if (real & MSG_TRUNC) fake |= MSG_TRUNC_;
    if (real & MSG_DONTWAIT) fake |= MSG_DONTWAIT_;
    if (real & MSG_EOR) fake |= MSG_EOR_;
    if (real & MSG_WAITALL) fake |= MSG_WAITALL_;
    if (real & ~(MSG_OOB|MSG_PEEK|MSG_CTRUNC|MSG_TRUNC|MSG_DONTWAIT|MSG_EOR|MSG_WAITALL))
        TRACE("unimplemented socket flags %d\n", real);
    return fake;
}

#define SOL_SOCKET_ 1

#define SO_REUSEADDR_ 2
#define SO_TYPE_ 3
#define SO_ERROR_ 4
#define SO_BROADCAST_ 6
#define SO_SNDBUF_ 7
#define SO_RCVBUF_ 8
#define SO_KEEPALIVE_ 9
#define SO_LINGER_ 13
#define SO_REUSEPORT_ 15
#define SO_PASSCRED_ 16
#define SO_PEERCRED_ 17
#define SO_BINDTODEVICE_ 25
#define SO_MARK_ 36
#define SO_TIMESTAMP_ 29
#define SO_PROTOCOL_ 38
#define SO_DOMAIN_ 39
#define SO_RCVTIMEO_ 66
#define SO_SNDTIMEO_ 67
#define IP_TOS_ 1
#define IP_TTL_ 2
#define IP_HDRINCL_ 3
#define IP_RETOPTS_ 7
#define IP_PKTINFO_ 8
#define IP_MTU_DISCOVER_ 10
#define IP_RECVERR_ 11
#define IP_RECVTTL_ 12
#define IP_RECVTOS_ 13
#define IP_MULTICAST_IF_ 32
#define IP_MULTICAST_TTL_ 33
#define IP_MULTICAST_LOOP_ 34
#define IP_ADD_MEMBERSHIP_ 35
#define IP_DROP_MEMBERSHIP_ 36
#define IP_MULTICAST_ALL_ 49
#define TCP_NODELAY_ 1
#define TCP_MAXSEG_ 2
#define TCP_CORK_ 3
#define TCP_KEEPIDLE_ 4
#define TCP_KEEPINTVL_ 5
#define TCP_KEEPCNT_ 6
#define TCP_DEFER_ACCEPT_ 9
#define TCP_INFO_ 11
#define TCP_CONGESTION_ 13
#define TCP_USER_TIMEOUT_ 18
#define IPV6_UNICAST_HOPS_ 16
#define IPV6_MULTICAST_IF_ 17
#define IPV6_MULTICAST_HOPS_ 18
#define IPV6_MULTICAST_LOOP_ 19
#define IPV6_ADD_MEMBERSHIP_ 20
#define IPV6_DROP_MEMBERSHIP_ 21
#define IPV6_V6ONLY_ 26
#define IPV6_RECVPKTINFO_ 49
#define IPV6_RECVERR_ 25
#define IPV6_PKTINFO_ 50
#define IPV6_TCLASS_ 67
#define ICMP6_FILTER_ 1

// The host's options that ask for packet info, and the cmsgs that carry it.
// Darwin defines the RFC 3542 IPv6 ones only under __APPLE_USE_RFC_3542.
#if defined(__APPLE__)
#define IP_RECVPKTINFO_HOST IP_RECVPKTINFO
#define IP_PKTINFO_HOST IP_PKTINFO
#define IPV6_RECVPKTINFO_HOST 61
#define IPV6_PKTINFO_HOST 46
#else
#define IP_RECVPKTINFO_HOST IP_PKTINFO
#define IP_PKTINFO_HOST IP_PKTINFO
#define IPV6_RECVPKTINFO_HOST IPV6_RECVPKTINFO
#define IPV6_PKTINFO_HOST IPV6_PKTINFO
#endif

static inline int sock_opt_to_real(int fake, int level) {
    switch (level) {
        case SOL_SOCKET_: switch (fake) {
            case SO_REUSEADDR_: return SO_REUSEADDR;
            case SO_TYPE_: return SO_TYPE;
            case SO_ERROR_: return SO_ERROR;
            case SO_BROADCAST_: return SO_BROADCAST;
            case SO_KEEPALIVE_: return SO_KEEPALIVE;
            case SO_LINGER_: return SO_LINGER;
            case SO_SNDBUF_: return SO_SNDBUF;
            case SO_RCVBUF_: return SO_RCVBUF;
            case SO_TIMESTAMP_: return SO_TIMESTAMP;
            case SO_RCVTIMEO_: return SO_RCVTIMEO;
            case SO_SNDTIMEO_: return SO_SNDTIMEO;
            case SO_REUSEPORT_: return SO_REUSEPORT;
        } break;
        case IPPROTO_TCP: switch (fake) {
            case TCP_NODELAY_: return TCP_NODELAY;
            case TCP_MAXSEG_: return TCP_MAXSEG;
#if defined(__APPLE__)
            case TCP_KEEPIDLE_: return TCP_KEEPALIVE; // macOS equivalent
#else
            case TCP_KEEPIDLE_: return TCP_KEEPIDLE;
#endif
            case TCP_KEEPINTVL_: return TCP_KEEPINTVL;
            case TCP_KEEPCNT_: return TCP_KEEPCNT;
            case TCP_DEFER_ACCEPT_: return 0; // unimplemented
            // TCP_CORK holds partial frames back until the cork comes out: a
            // sending hint (nginx sets it for every sendfile response with
            // tcp_nopush on, its default config). Darwin's TCP_NOPUSH has
            // held data back until close on some versions, so the frames go
            // out as they are and the option is only remembered (socket.cork).
            case TCP_CORK_: return 0;
#if defined(__linux__)
            case TCP_INFO_: return TCP_INFO;
            case TCP_CONGESTION_: return TCP_CONGESTION;
            case TCP_USER_TIMEOUT_: return TCP_USER_TIMEOUT;
#endif
        } break;
        case IPPROTO_IP: switch (fake) {
            case IP_TOS_: return IP_TOS;
            case IP_TTL_: return IP_TTL;
            case IP_HDRINCL_: return IP_HDRINCL;
            case IP_RETOPTS_: return IP_RETOPTS;
            case IP_RECVTTL_: return IP_RECVTTL;
            case IP_RECVTOS_: return IP_RECVTOS;
            // set in sys_setsockopt (sock_set_ip_multicast); both read back
            // an address
            case IP_MULTICAST_IF_: return IP_MULTICAST_IF;
            case IP_MULTICAST_TTL_: return IP_MULTICAST_TTL;
            case IP_MULTICAST_LOOP_: return IP_MULTICAST_LOOP;
            // a flag on both sides; the cmsg it asks for is translated in
            // recvmsg (sock_cmsgs_to_guest)
            case IP_PKTINFO_: return IP_RECVPKTINFO_HOST;
            // Linux queues send errors for MSG_ERRQUEUE; Darwin has no such
            // queue, errors come back from the next call as they do without
            // it. glibc's resolver sets it on every UDP socket and gives the
            // server up if that fails (DNS over UDP failed on Ubuntu guests,
            // while musl's resolver, which does not set it, worked).
            case IP_RECVERR_: return 0;
        } break;
        case IPPROTO_IPV6: switch (fake) {
            case IPV6_UNICAST_HOPS_: return IPV6_UNICAST_HOPS;
            case IPV6_TCLASS_: return IPV6_TCLASS;
            case IPV6_V6ONLY_: return IPV6_V6ONLY;
            // ints (an interface index, a hop limit, a flag) on both sides;
            // the JDK sets IPV6_MULTICAST_HOPS on every IPv6 datagram socket
            case IPV6_MULTICAST_IF_: return IPV6_MULTICAST_IF;
            case IPV6_MULTICAST_HOPS_: return IPV6_MULTICAST_HOPS;
            case IPV6_MULTICAST_LOOP_: return IPV6_MULTICAST_LOOP;
            // struct ipv6_mreq is the same on both sides: group address,
            // then an interface index the guest got from the host
            case IPV6_ADD_MEMBERSHIP_: return IPV6_JOIN_GROUP;
            case IPV6_DROP_MEMBERSHIP_: return IPV6_LEAVE_GROUP;
            case IPV6_RECVPKTINFO_: return IPV6_RECVPKTINFO_HOST;
            case IPV6_RECVERR_: return 0;   // as IP_RECVERR
        } break;
    }
    return -1;
}

static inline int sock_level_to_real(int fake) {
    if (fake == SOL_SOCKET_)
        return SOL_SOCKET;
    return fake;
}

extern const char *sock_tmp_prefix;

struct tcp_info_ {
    uint8_t state;
    uint8_t ca_state;
    uint8_t retransmits;
    uint8_t probes;
    uint8_t backoff;
    uint8_t options;
    uint8_t snd_wscale:4, rcv_wscale:4;

    uint32_t rto;
    uint32_t ato;
    uint32_t snd_mss;
    uint32_t rcv_mss;

    uint32_t unacked;
    uint32_t sacked;
    uint32_t lost;
    uint32_t retrans;
    uint32_t fackets;

    uint32_t last_data_sent;
    uint32_t last_ack_sent;
    uint32_t last_data_recv;
    uint32_t last_ack_recv;

    uint32_t pmtu;
    uint32_t rcv_ssthresh;
    uint32_t rtt;
    uint32_t rttvar;
    uint32_t snd_ssthresh;
    uint32_t snd_cwnd;
    uint32_t advmss;
    uint32_t reordering;

    uint32_t rcv_rtt;
    uint32_t rcv_space;

    uint32_t total_retrans;
};

#endif
