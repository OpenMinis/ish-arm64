// System V shared memory: shmget, shmat, shmdt, shmctl.
//
// A segment is host memory (data_new) that attaching maps into an address
// space as shared pages (pt_map_data, P_SHARED), the way a MAP_SHARED file
// mapping is made: fork shares the pages, exec and exit unmap them. The
// segment keeps one reference of its own on the data, so shm_nattch is what
// the pages' references say, (refcount - 1) / pages, without hooks in fork
// or exit; a segment marked for deletion (IPC_RMID) is freed when a later
// call finds it has no pages mapped anywhere.
//
// Who wants it: PostgreSQL's postmaster takes a small segment as the
// interlock for its data directory (shmget + shmat + IPC_STAT's nattch, then
// IPC_RMID), before the mmap'ed shared memory it actually works in.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <assert.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/clone.h"
#include "kernel/ns.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "kernel/mm.h"
#include "kernel/memory.h"
#include "util/list.h"
#include "util/sync.h"

#define IPC_PRIVATE_ 0
#define IPC_CREAT_ 01000
#define IPC_EXCL_ 02000
#define IPC_RMID_ 0
#define IPC_SET_ 1
#define IPC_STAT_ 2
#define IPC_INFO_ 3
#define SHM_LOCK_ 11
#define SHM_UNLOCK_ 12
#define SHM_STAT_ 13
#define SHM_INFO_ 14
#define SHM_STAT_ANY_ 15
#define SHM_RDONLY_ 010000
#define SHM_RND_ 020000
#define SHM_REMAP_ 040000
#define SHM_DEST_ 01000
#define SHMMAX_PAGES_ (1ull << 22)   // 16 GB
#ifndef _EIDRM
#define _EIDRM -43
#endif

// struct ipc64_perm / shmid64_ds of the 64-bit asm-generic ABI (arm64,
// x86_64): 48 and 112 bytes
struct ipc64_perm_ {
    int32_t key;
    uint32_t uid, gid, cuid, cgid;
    uint32_t mode;
    uint16_t seq;
    uint16_t pad2;
    uint64_t unused1, unused2;
};
struct shmid64_ds_ {
    struct ipc64_perm_ perm;
    uint64_t segsz;
    int64_t atime, dtime, ctime;
    int32_t cpid, lpid;
    uint64_t nattch;
    uint64_t unused4, unused5;
};
static_assert(sizeof(struct ipc64_perm_) == 48, "ipc64_perm");
static_assert(sizeof(struct shmid64_ds_) == 112, "shmid64_ds");

#ifdef GUEST_64BIT

struct shm_seg {
    int id;
    int key;
    size_t size;
    pages_t pages;
    struct data *data;   // one reference is the segment's own
    bool rmid;
    uid_t_ uid, gid, cuid, cgid;
    unsigned mode;
    pid_t_ cpid, lpid;
    int64_t atime, dtime, ctime;
    struct list segs;
};

static lock_t shm_lock = LOCK_INITIALIZER;     // of all namespaces
struct ipc_ns {
    struct ns ns;
    struct list segs;
    int next_id;
};
static struct ipc_ns first_ipc = {
    .ns = {.refcount = 1, .number = 4026531839u, .type = &ipc_ns_type},
    .segs = LIST_INITIALIZER(first_ipc.segs),
    .next_id = 1,
};
static struct ns *ipc_ns_copy(struct ns *UNUSED(old)) {
    struct ipc_ns *new = calloc(1, sizeof(*new));
    if (new == NULL)
        return NULL;
    ns_init(&new->ns, &ipc_ns_type);
    list_init(&new->segs);
    new->next_id = 1;
    return &new->ns;
}
// The segments go with the namespace; who has one attached keeps the memory.
static void ipc_ns_free(struct ns *ns) {
    struct ipc_ns *ipc = (struct ipc_ns *) ns;
    lock(&shm_lock);
    struct shm_seg *seg, *tmp;
    list_for_each_entry_safe(&ipc->segs, seg, tmp, segs) {
        list_remove(&seg->segs);
        data_release(seg->data);
        free(seg);
    }
    unlock(&shm_lock);
    free(ipc);
}
const struct ns_type ipc_ns_type = {"ipc", CLONE_NEWIPC_, &first_ipc.ns, ipc_ns_copy, ipc_ns_free};
#define shm_ns ((struct ipc_ns *) ns_current(NS_IPC))

static uint64_t seg_nattch(struct shm_seg *seg) {
    unsigned refs = atomic_load_explicit(&seg->data->refcount, memory_order_relaxed);
    return refs > 1 ? (refs - 1) / seg->pages : 0;
}

// Segments marked for deletion with nothing attached go away.
static void shm_gc(void) {
    struct shm_seg *seg, *tmp;
    list_for_each_entry_safe(&shm_ns->segs, seg, tmp, segs) {
        if (seg->rmid && atomic_load_explicit(&seg->data->refcount, memory_order_relaxed) == 1) {
            list_remove(&seg->segs);
            data_release(seg->data);   // the last reference: the host memory goes
            free(seg);
        }
    }
}

static struct shm_seg *shm_find_id(int id) {
    struct shm_seg *seg;
    list_for_each_entry(&shm_ns->segs, seg, segs)
        if (seg->id == id)
            return seg;
    return NULL;
}

static struct shm_seg *shm_find_key(int key) {
    struct shm_seg *seg;
    list_for_each_entry(&shm_ns->segs, seg, segs)
        if (seg->key == key && !seg->rmid)
            return seg;
    return NULL;
}

// Its mode has the bits of a file's: 4 to read, 2 to write.
static bool shm_may(struct shm_seg *seg, unsigned want) {
    if (root_in(ns_current(NS_IPC)->user))
        return true;
    unsigned bits = seg->mode;
    if (current->euid == seg->uid || current->euid == seg->cuid)
        bits >>= 6;
    else if (in_group(seg->gid) || in_group(seg->cgid))
        bits >>= 3;
    return (bits & want) == want;
}

int_t sys_shmget(int_t key, addr_t size, int_t flags) {
    STRACE("shmget(%d, %#llx, %#x)", key, (unsigned long long) size, flags);
    int err;
    lock(&shm_lock);
    shm_gc();
    if (key != IPC_PRIVATE_) {
        struct shm_seg *seg = shm_find_key(key);
        if (seg != NULL) {
            if ((flags & (IPC_CREAT_ | IPC_EXCL_)) == (IPC_CREAT_ | IPC_EXCL_))
                err = _EEXIST;
            else if (size > seg->size)
                err = _EINVAL;
            else if (!shm_may(seg, ((unsigned) flags >> 6 | (unsigned) flags >> 3 | (unsigned) flags) & 7))
                err = _EACCES;
            else
                err = seg->id;
            unlock(&shm_lock);
            return err;
        }
        if (!(flags & IPC_CREAT_)) {
            unlock(&shm_lock);
            return _ENOENT;
        }
    }
    pages_t pages = PAGE_ROUND_UP(size);
    if (size == 0 || pages > SHMMAX_PAGES_) {
        unlock(&shm_lock);
        return _EINVAL;
    }
    size_t bytes = (size_t) pages << PAGE_BITS;
    void *memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        unlock(&shm_lock);
        return _ENOMEM;
    }
    struct shm_seg *seg = calloc(1, sizeof(*seg));
    struct data *data = seg ? data_new(memory, bytes) : NULL;
    if (data == NULL) {
        free(seg);
        munmap(memory, bytes);
        unlock(&shm_lock);
        return _ENOMEM;
    }
    data->refcount = 1;   // the segment's own
    seg->id = shm_ns->next_id++;
    if (shm_ns->next_id < 0)
        shm_ns->next_id = 1;
    seg->key = key;
    seg->size = size;
    seg->pages = pages;
    seg->data = data;
    seg->uid = seg->cuid = current->euid;
    seg->gid = seg->cgid = current->egid;
    seg->mode = (unsigned) flags & 0777;
    seg->cpid = current->pid;
    seg->ctime = time(NULL);
    list_add(&shm_ns->segs, &seg->segs);
    err = seg->id;
    unlock(&shm_lock);
    return err;
}

addr_t sys_shmat(int_t id, addr_t addr, int_t flags) {
    STRACE("shmat(%d, %#llx, %#x)", id, (unsigned long long) addr, flags);
    lock(&shm_lock);
    struct shm_seg *seg = shm_find_id(id);
    if (seg == NULL) {
        unlock(&shm_lock);
        return _EINVAL;
    }
    if (addr != 0 && (flags & SHM_RND_))
        addr &= ~(addr_t) (PAGE_SIZE - 1);
    if (PGOFFSET(addr) != 0) {
        unlock(&shm_lock);
        return _EINVAL;
    }
    if (!shm_may(seg, flags & SHM_RDONLY_ ? 4 : 6)) {
        unlock(&shm_lock);
        return _EACCES;
    }
    struct mem *mem = current->mem;
    write_wrlock(&mem->lock);
    page_t page;
    int err = 0;
    if (addr == 0) {
        page = pt_find_hole(mem, seg->pages);
        if (page == BAD_PAGE)
            err = _ENOMEM;
    } else {
        page = PAGE(addr);
        if (!(flags & SHM_REMAP_) && !pt_is_hole(mem, page, seg->pages))
            err = _EINVAL;
    }
    if (err == 0) {
        unsigned prot = P_READ | P_SHARED | ((flags & SHM_RDONLY_) ? 0 : P_WRITE);
        err = pt_map_data(mem, page, seg->pages, seg->data, 0, prot);
    }
    write_wrunlock(&mem->lock);
    if (err == 0) {
        seg->lpid = current->pid;
        seg->atime = time(NULL);
    }
    unlock(&shm_lock);
    if (err < 0)
        return (addr_t) err;
    return (addr_t) page << PAGE_BITS;
}

int_t sys_shmdt(addr_t addr) {
    STRACE("shmdt(%#llx)", (unsigned long long) addr);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    lock(&shm_lock);
    struct mem *mem = current->mem;
    write_wrlock(&mem->lock);
    struct pt_entry *pt = mem_pt(mem, PAGE(addr));
    struct shm_seg *seg = NULL;
    if (pt != NULL && pt->data != NULL && pt->offset == 0) {
        struct shm_seg *s;
        list_for_each_entry(&shm_ns->segs, s, segs)
            if (s->data == pt->data) {
                seg = s;
                break;
            }
    }
    int err = _EINVAL;
    if (seg != NULL) {
        pt_unmap_always(mem, PAGE(addr), seg->pages);
        seg->lpid = current->pid;
        seg->dtime = time(NULL);
        err = 0;
    }
    write_wrunlock(&mem->lock);
    shm_gc();
    unlock(&shm_lock);
    return err;
}

int_t sys_shmctl(int_t id, int_t cmd, addr_t buf) {
    STRACE("shmctl(%d, %d, %#llx)", id, cmd, (unsigned long long) buf);
    cmd &= ~0x100;   // IPC_64, which the 64-bit ABIs do not set
    if (cmd == IPC_INFO_ || cmd == SHM_INFO_)
        return _EINVAL;   // no limits to report; ipcs does without
    if (cmd == IPC_STAT_)
        mm_wait_destroyed();   // shm_nattch
    lock(&shm_lock);
    struct shm_seg *seg = shm_find_id(id);
    if (seg == NULL) {
        unlock(&shm_lock);
        return _EINVAL;
    }
    int err = 0;
    if ((cmd == IPC_STAT_ || cmd == SHM_STAT_) && !shm_may(seg, 4))
        err = _EACCES;
    if ((cmd == IPC_SET_ || cmd == IPC_RMID_) && !root_in(ns_current(NS_IPC)->user) && current->euid != seg->uid && current->euid != seg->cuid)
        err = _EPERM;
    if (err < 0)
        cmd = -1;
    switch (cmd) {
        case -1:
            break;
        case IPC_STAT_:
        case SHM_STAT_:
        case SHM_STAT_ANY_: {
            struct shmid64_ds_ ds = {
                .perm = {
                    .key = seg->key, .uid = uid_nr(seg->uid), .gid = gid_nr(seg->gid),
                    .cuid = uid_nr(seg->cuid), .cgid = gid_nr(seg->cgid),
                    .mode = seg->mode | (seg->rmid ? SHM_DEST_ : 0),
                },
                .segsz = seg->size,
                .atime = seg->atime, .dtime = seg->dtime, .ctime = seg->ctime,
                .cpid = pid_nr(seg->cpid), .lpid = pid_nr(seg->lpid),
                .nattch = seg_nattch(seg),
            };
            if (user_put(buf, ds))
                err = _EFAULT;
            break;
        }
        case IPC_SET_: {
            struct shmid64_ds_ ds;
            if (user_get(buf, ds)) {
                err = _EFAULT;
                break;
            }
            uid_t_ uid = uid_from(ds.perm.uid), gid = gid_from(ds.perm.gid);
            if (uid == (uid_t_) -1 || gid == (uid_t_) -1) {
                err = _EINVAL;
                break;
            }
            seg->uid = uid;
            seg->gid = gid;
            seg->mode = ds.perm.mode & 0777;
            seg->ctime = time(NULL);
            break;
        }
        case IPC_RMID_:
            seg->rmid = true;
            seg->key = IPC_PRIVATE_;   // no longer found by key
            shm_gc();
            break;
        case SHM_LOCK_:
        case SHM_UNLOCK_:
            break;
        default:
            err = _EINVAL;
    }
    unlock(&shm_lock);
    return err;
}

#else   // 32-bit guests reach these through ipc(), which does not route here

static struct ns first_ipc = {.refcount = 1, .number = 4026531839u, .type = &ipc_ns_type};
static struct ns *ipc_ns_copy(struct ns *UNUSED(old)) {
    struct ns *new = malloc(sizeof(*new));
    if (new != NULL)
        ns_init(new, &ipc_ns_type);
    return new;
}
static void ipc_ns_free(struct ns *ns) {
    free(ns);
}
const struct ns_type ipc_ns_type = {"ipc", CLONE_NEWIPC_, &first_ipc, ipc_ns_copy, ipc_ns_free};

int_t sys_shmget(int_t key, addr_t size, int_t flags) { return _ENOSYS; }
addr_t sys_shmat(int_t id, addr_t addr, int_t flags) { return (addr_t) _ENOSYS; }
int_t sys_shmdt(addr_t addr) { return _ENOSYS; }
int_t sys_shmctl(int_t id, int_t cmd, addr_t buf) { return _ENOSYS; }

#endif
