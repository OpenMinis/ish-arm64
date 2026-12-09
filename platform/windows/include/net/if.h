// <net/if.h> for the Windows build: Linux's interface flag values (the guest
// sees them unchanged) and a name lookup that knows only the loopback link,
// the one interface the Windows line shows the guest.
#ifndef PX_NET_IF_H
#define PX_NET_IF_H
#include <string.h>

#define IF_NAMESIZE 16
#define IFNAMSIZ IF_NAMESIZE

#define IFF_UP 0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK 0x8
#define IFF_POINTOPOINT 0x10
#define IFF_RUNNING 0x40
#define IFF_NOARP 0x80
#define IFF_PROMISC 0x100
#define IFF_ALLMULTI 0x200
#define IFF_MULTICAST 0x1000

static inline unsigned px_if_nametoindex(const char *name) {
    return name != NULL && strcmp(name, "lo") == 0 ? 1 : 0;
}
#define if_nametoindex px_if_nametoindex

#endif
