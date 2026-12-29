#include <stdlib.h>
#include "kernel/calls.h"
#include "kernel/clone.h"
#include "kernel/ns.h"
#include "kernel/task.h"

// Everything in the kernel goes by the numbers of the first namespace, the
// index in its table (struct pid). A guest's calls give and get those of its
// own: translated at the edge, with pid_from() and pid_nr().

static struct pid_ns first_pid = {
    .ns = {.refcount = 1, .number = 4026531836u, .type = &pid_ns_type},
};

static struct ns *pid_ns_copy(struct ns *old_ns) {
    struct pid_ns *old = (struct pid_ns *) old_ns;
    if (old->level + 1 == PID_NS_LEVELS)
        return NULL;
    struct pid_ns *new = calloc(1, sizeof(*new));
    if (new == NULL)
        return NULL;
    // (pages of it that nobody uses are not there)
    new->ids = calloc(MAX_PID + 1, sizeof(*new->ids));
    if (new->ids == NULL) {
        free(new);
        return NULL;
    }
    ns_init(&new->ns, &pid_ns_type);
    new->parent = (struct pid_ns *) ns_retain(&old->ns);
    new->level = old->level + 1;
    return &new->ns;
}
static void pid_ns_free(struct ns *old) {
    struct pid_ns *ns = (struct pid_ns *) old;
    ns_release(&ns->parent->ns);
    free(ns->ids);
    free(ns);
}
const struct ns_type pid_ns_type = {"pid", CLONE_NEWPID_, &first_pid.ns, pid_ns_copy, pid_ns_free};

static struct pid_ns *here(void) {
    return current != NULL && current->pid_ns != NULL ? current->pid_ns : &first_pid;
}

bool pid_ns_is_in(struct pid_ns *ns, struct pid_ns *outer) {
    while (ns != NULL && ns != outer)
        ns = ns->parent;
    return ns != NULL;
}

dword_t pid_nr_in(struct pid_ns *ns, dword_t id) {
    if (ns == NULL || ns == &first_pid)
        return id;
    struct pid *pid = pid_get(id);
    if (pid == NULL || pid->ns == NULL || pid->ns->level < ns->level || !pid_ns_is_in(pid->ns, ns))
        return 0;
    return pid->numbers[ns->level];
}

dword_t pid_nr(dword_t id) {
    return pid_nr_in(here(), id);
}

dword_t pid_from_in(struct pid_ns *ns, pid_t_ nr) {
    if (ns == NULL || ns == &first_pid)
        return nr;
    if (nr <= 0 || nr > MAX_PID)
        return 0;
    dword_t id = ns->ids[nr];
    return id != 0 && pid_get(id) != NULL ? id : 0;
}

dword_t pid_from(pid_t_ nr) {
    return pid_from_in(here(), nr);
}

int pid_ns_join(struct task *task, struct pid_ns *ns) {
    struct pid *pid = pid_get(task->pid);
    if (ns->dead)
        return _ENOMEM;     // its first process is gone: as on Linux
    for (struct pid_ns *at = ns; at->level > 0; at = at->parent) {
        dword_t nr = at->last;
        for (dword_t tried = 0;; tried++) {
            nr = nr < MAX_PID ? nr + 1 : 1;
            if (at->ids[nr] == 0)
                break;
            if (tried == MAX_PID) {
                pid_ns_leave(pid);
                return _EAGAIN;
            }
        }
        at->ids[nr] = pid->id;
        at->last = nr;
        pid->numbers[at->level] = nr;
        if (pid->ns == NULL)
            pid->ns = (struct pid_ns *) ns_retain(&ns->ns);
    }
    task->pid_ns = ns;
    if (ns->level > 0 && ns->init == NULL && pid->numbers[ns->level] == 1)
        ns->init = task;
    return 0;
}

void pid_ns_leave(struct pid *pid) {
    struct pid_ns *ns = pid->ns;
    if (ns == NULL)
        return;
    for (struct pid_ns *at = ns; at->level > 0; at = at->parent) {
        if (pid->numbers[at->level] != 0)
            at->ids[pid->numbers[at->level]] = 0;
        pid->numbers[at->level] = 0;
    }
    pid->ns = NULL;
    ns_release(&ns->ns);
}

struct task *pid_ns_init_of(struct task *task) {
    struct pid_ns *ns = task->pid_ns;
    if (ns != NULL && ns->level > 0 && ns->init != NULL && ns->init->group != task->group && !ns->init->exiting && !ns->init->zombie)
        return ns->init;
    return pid_get_task(1);
}

bool pid_ns_is_init(struct task *task) {
    return task->pid_ns != NULL && task->pid_ns->init != NULL && task->pid_ns->init->group == task->group;
}
