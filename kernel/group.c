#include "util/list.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/ns.h"
#include "fs/tty.h"

dword_t sys_setpgid(pid_t_ id, pid_t_ pgid) {
    STRACE("setpgid(%d, %d)", id, pgid);
    int err;
    lock(&pids_lock);
    id = id == 0 ? current->pid : (pid_t_) pid_from(id);
    pgid = pgid == 0 ? id : (pid_t_) pid_from(pgid);
    struct pid *pid = pid_get(id);
    err = _ESRCH;
    if (pid == NULL)
        goto out;
    struct task *task = pid->task;
    if (task == NULL)
        goto out;
    struct tgroup *tgroup = task->group;

    // you can only join a process group in the same session
    if (id != pgid) {
        // there has to be a process in pgrp that's in the same session as id
        err = _EPERM;
        struct pid *group_pid = pid_get(pgid);
        if (group_pid == NULL || list_empty(&group_pid->pgroup))
            goto out;
        struct tgroup *group_first_tgroup = list_first_entry(&group_pid->pgroup, struct tgroup, pgroup);
        if (tgroup->sid != group_first_tgroup->sid)
            goto out;
    }

    // you can only change the process group of yourself or a child
    err = _ESRCH;
    if (task != current && task->parent != current)
        goto out;
    // a session leader cannot create a process group
    err = _EPERM;
    if (tgroup->sid == tgroup->leader->pid)
        goto out;

    // TODO cannot set process group of a child that has done exec

    if (tgroup->pgid != pgid) {
        const dword_t old = tgroup->pgid;
        list_remove(&tgroup->pgroup);
        pid_check(old);
        tgroup->pgid = pgid;
        // the group's list, which is not this process's own when it joins one
        list_add(&pid_get(pgid)->pgroup, &tgroup->pgroup);
    }

    err = 0;
out:
    unlock(&pids_lock);
    return err;
}

dword_t sys_setpgrp() {
    return sys_setpgid(0, 0);
}

pid_t_ sys_getpgid(pid_t_ pid) {
    STRACE("getpgid(%d)", pid);
    lock(&pids_lock);
    struct task *task = current;
    if (pid != 0)
        task = pid_get_task(pid_from(pid));
    if (!task) {
        unlock(&pids_lock);
        return _ESRCH;
    }
    pid = pid_nr(task->group->pgid);
    unlock(&pids_lock);
    return pid;
}
pid_t_ sys_getpgrp() {
    return sys_getpgid(0);
}

// Must lock pids_lock and task->group->lock
void task_leave_session(struct task *task) {
    struct tgroup *group = task->group;
    list_remove_safe(&group->session);
    if (group->tty) {
        lock(&ttys_lock);
        // The leader's pid entry is gone once it has been reaped and the
        // session has no other member (pid_empty): zsh exits, and its
        // gitstatusd, with the terminal still its controlling one, is reaped
        // later, the last of the session.
        struct pid *sid = pid_get(group->sid);
        if (sid == NULL || list_empty(&sid->session)) {
            lock(&group->tty->lock);
            group->tty->session = 0;
            unlock(&group->tty->lock);
        }
        tty_release(group->tty);
        group->tty = NULL;
        unlock(&ttys_lock);
    }
}

pid_t_ task_setsid(struct task *task) {
    lock(&pids_lock);
    struct tgroup *group = task->group;
    pid_t_ new_sid = group->leader->pid;
    if (group->pgid == new_sid || group->sid == new_sid) {
        unlock(&pids_lock);
        return _EPERM;
    }

    const dword_t old_sid = group->sid, old_pgid = group->pgid;
    task_leave_session(task);
    struct pid *pid = pid_get(task->pid);
    list_add(&pid->session, &group->session);
    group->sid = new_sid;

    list_remove_safe(&group->pgroup);
    list_add(&pid->pgroup, &group->pgroup);
    group->pgid = new_sid;
    pid_check(old_sid);
    pid_check(old_pgid);

    unlock(&pids_lock);
    return new_sid;
}

dword_t sys_setsid() {
    STRACE("setsid()");
    pid_t_ sid = task_setsid(current);
    return sid < 0 ? sid : (pid_t_) pid_nr(sid);
}

dword_t sys_getsid(pid_t_ pid) {
    STRACE("getsid(%d)", pid);
    lock(&pids_lock);
    struct task *task = pid == 0 ? current : pid_get_task(pid_from(pid));
    pid_t_ sid = task == NULL ? _ESRCH : (pid_t_) pid_nr(task->group->sid);
    unlock(&pids_lock);
    return sid;
}

