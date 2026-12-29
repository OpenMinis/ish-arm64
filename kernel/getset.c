#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/personality.h"
#include "kernel/ns.h"

pid_t_ sys_getpid() {
    STRACE("getpid()");
    return pid_nr(current->tgid);
}
pid_t_ sys_gettid() {
    STRACE("gettid()");
    return pid_nr(current->pid);
}
pid_t_ sys_getppid() {
    STRACE("getppid()");
    pid_t_ ppid;
    lock(&pids_lock);
    if (current->parent != NULL)
        ppid = pid_nr(current->parent->pid);
    else
        ppid = 0;
    unlock(&pids_lock);
    return ppid;
}

dword_t sys_getuid32() {
    STRACE("getuid32()");
    return current->uid;
}
dword_t sys_getuid() {
    STRACE("getuid()");
    return current->uid & 0xffff;
}

dword_t sys_geteuid32() {
    STRACE("geteuid32()");
    return current->euid;
}
dword_t sys_geteuid() {
    STRACE("geteuid()");
    return current->euid & 0xffff;
}

// setpriv, su and services that drop root set PR_SET_KEEPCAPS, change the user
// first and the groups after it.
static void uid_changed(bool was_root) {
    bool root = current->uid == 0 || current->euid == 0 || current->suid == 0;
    if (was_root && !root && current->keepcaps)
        current->kept_setid = true;
}

int_t sys_setuid(uid_t_ uid) {
    STRACE("setuid(%d)", uid);
    if (may_setid()) {
        bool was_root = current->uid == 0 || current->euid == 0 || current->suid == 0;
        current->uid = current->suid = current->euid = uid;
        uid_changed(was_root);
        return 0;
    }
    if (uid != current->uid && uid != current->suid)
        return _EPERM;
    current->euid = uid;
    return 0;
}

dword_t sys_setresuid(uid_t_ ruid, uid_t_ euid, uid_t_ suid) {
    STRACE("setresuid(%d, %d, %d)", ruid, euid, suid);
    if (!may_setid()) {
        if (ruid != (uid_t) -1 && ruid != current->uid && ruid != current->euid && ruid != current->suid)
            return _EPERM;
        if (euid != (uid_t) -1 && euid != current->uid && euid != current->euid && euid != current->suid)
            return _EPERM;
        if (suid != (uid_t) -1 && suid != current->uid && suid != current->euid && suid != current->suid)
            return _EPERM;
    }

    bool was_root = current->uid == 0 || current->euid == 0 || current->suid == 0;
    if (ruid != (uid_t) -1)
        current->uid = ruid;
    if (euid != (uid_t) -1)
        current->euid = euid;
    if (suid != (uid_t) -1)
        current->suid = suid;
    uid_changed(was_root);
    return 0;
}

int_t sys_getresuid(addr_t ruid_addr, addr_t euid_addr, addr_t suid_addr) {
    STRACE("getresuid(%#x, %#x, %#x)", ruid_addr, euid_addr, suid_addr);
    if (user_put(ruid_addr, current->uid))
        return _EFAULT;
    if (user_put(euid_addr, current->euid))
        return _EFAULT;
    if (user_put(suid_addr, current->suid))
        return _EFAULT;
    return 0;
}

int_t sys_setreuid(uid_t_ ruid, uid_t_ euid) {
    return sys_setresuid(ruid, euid, -1);
}

dword_t sys_getgid32() {
    STRACE("getgid32()");
    return current->gid;
}
dword_t sys_getgid() {
    STRACE("getgid()");
    return current->gid & 0xffff;
}

dword_t sys_getegid32() {
    STRACE("getegid32()");
    return current->egid;
}
dword_t sys_getegid() {
    STRACE("getegid()");
    return current->egid & 0xffff;
}

int_t sys_setgid(uid_t_ gid) {
    STRACE("setgid(%d)", gid);
    if (may_setid()) {
        current->gid = current->sgid = gid;
    } else {
        if (gid != current->gid && gid != current->sgid)
            return _EPERM;
    }
    current->egid = gid;
    return 0;
}

dword_t sys_setresgid(uid_t_ rgid, uid_t_ egid, uid_t_ sgid) {
    STRACE("setresgid(%d, %d, %d)", rgid, egid, sgid);
    if (!may_setid()) {
        if (rgid != (uid_t) -1 && rgid != current->gid && rgid != current->egid && rgid != current->sgid)
            return _EPERM;
        if (egid != (uid_t) -1 && egid != current->gid && egid != current->egid && egid != current->sgid)
            return _EPERM;
        if (sgid != (uid_t) -1 && sgid != current->gid && sgid != current->egid && sgid != current->sgid)
            return _EPERM;
    }

    if (rgid != (uid_t) -1)
        current->gid = rgid;
    if (egid != (uid_t) -1)
        current->egid = egid;
    if (sgid != (uid_t) -1)
        current->sgid = sgid;
    return 0;
}

int_t sys_getresgid(addr_t rgid_addr, addr_t egid_addr, addr_t sgid_addr) {
    STRACE("getresgid(%#x, %#x, %#x)", rgid_addr, egid_addr, sgid_addr);
    if (user_put(rgid_addr, current->gid))
        return _EFAULT;
    if (user_put(egid_addr, current->egid))
        return _EFAULT;
    if (user_put(sgid_addr, current->sgid))
        return _EFAULT;
    return 0;
}

int_t sys_setregid(uid_t_ rgid, uid_t_ egid) {
    return sys_setresgid(rgid, egid, -1);
}

int_t sys_getgroups(dword_t size, addr_t list) {
    STRACE("getgroups(%d, %#x)", size, list);
    if (size == 0)
        return current->ngroups;
    if (size < current->ngroups)
        return _EINVAL;
    for (unsigned i = 0; i < current->ngroups; i++)
        STRACE(" %d", current->groups[i]);
    if (user_write(list, current->groups, current->ngroups * sizeof(uid_t_)))
        return _EFAULT;
    return current->ngroups;
}

int_t sys_setgroups(dword_t size, addr_t list) {
    STRACE("setgroups(%d, %#x)", size, list);
    if (!may_setid())
        return _EPERM;
    if (size > MAX_GROUPS)
        return _EINVAL;
    if (user_read(list, current->groups, size * sizeof(uid_t_)))
        return _EFAULT;
    for (unsigned i = 0; i < size; i++)
        STRACE(" %d", current->groups[i]);
    current->ngroups = size;
    return 0;
}

// this does not really work
int_t sys_capget(addr_t header_addr, addr_t data_addr) {
    STRACE("capget(%#x, %#x)", header_addr, data_addr);
    struct { dword_t version; dword_t pid; } header;
    if (user_get(header_addr, header))
        return _EFAULT;
    int sets = header.version == 0x19980330 ? 1 :
        header.version == 0x20071026 || header.version == 0x20080522 ? 2 : 0;
    if (sets == 0) {
        // how the caller finds out which version to use
        header.version = 0x20080522;
        if (user_put(header_addr, header))
            return _EFAULT;
        return data_addr == 0 ? 0 : _EINVAL;
    }
    if (data_addr == 0)
        return 0;
    struct { dword_t effective, permitted, inheritable; } data[2] = {{0}};
    if (current->euid == 0)
        data[0].effective = ROOT_CAPS;
    if (current->euid == 0 || current->uid == 0 || current->kept_setid)
        data[0].permitted = ROOT_CAPS;
    if (user_write(data_addr, data, sizeof(data[0]) * sets))
        return _EFAULT;
    return 0;
}
int_t sys_capset(addr_t header_addr, addr_t data_addr) {
    STRACE("capset(%#x, %#x)", header_addr, data_addr);
    // only what outlived setuid can be given up; root is who has uid 0
    struct { dword_t effective, permitted, inheritable; } data;
    if (current->kept_setid) {
        if (user_get(data_addr, data))
            return _EFAULT;
        if (!(data.permitted & (1 << CAP_SETGID_ | 1 << CAP_SETUID_)))
            current->kept_setid = false;
    }
    return 0;
}

// minimal version according to Linux sys/personality.h
int_t sys_personality(dword_t persona) {
    STRACE("personality(%#x)", persona);
    // Get the personality
    if (persona == 0xffffffff)
        return current->group->personality;

    // ADDR_NO_RANDOMIZE is the only thing we support, and you can't turn it off
    if (persona != ADDR_NO_RANDOMIZE_)
        return _EINVAL;

    return current->group->personality;
}

// There is no fsuid/fsgid of its own here: a process's file accesses carry
// its euid/egid. The calls answer as Linux's do, with the previous value, so
// procps (top, ps) and the like go on instead of seeing ENOSYS.
uid_t_ sys_setfsuid(uid_t_ uid) {
    STRACE("setfsuid(%d)", uid);
    (void) uid;
    return current->euid;
}
uid_t_ sys_setfsgid(uid_t_ gid) {
    STRACE("setfsgid(%d)", gid);
    (void) gid;
    return current->egid;
}
