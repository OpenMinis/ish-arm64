#include <stdlib.h>
#include <string.h>
#include "fs/proc.h"
#include "fs/stat.h"
#include "kernel/calls.h"
#include "kernel/clone.h"
#include "kernel/ns.h"
#include "kernel/task.h"

// Users and groups by namespace. As with processes, everything in the kernel
// goes by the numbers of the first one, and so do the files; a guest's calls
// give and get those of its own, by the maps that were written for it.
//
// Being root is being it somewhere. Who made a user namespace, and who is root
// around it, is root in it; every other namespace belongs to the user namespace
// it was made in. superuser() is root in the first one.

enum { USERS, GROUPS };
#define MAP_RANGES 340      // as Linux
#define LEVELS 34      // as Linux: 33 of them, one in another
#define NOBODY_ 65534       // who is not in the caller's namespace
#define NO_ID ((dword_t) -1)

struct id_range { dword_t inside, outside, count; };    // outside: in the first one
struct user_ns {
    struct ns ns;           // ns.user: the one it was made in
    unsigned level;
    uid_t_ uid;             // who made it
    lock_t lock;
    // Written once, the number of ranges last; none: nobody is in there yet.
    struct id_map { _Atomic unsigned count; struct id_range *ranges; } maps[2];
    bool no_setgroups;
};

static struct id_range everybody = {0, 0, NO_ID};
static struct user_ns first_user = {
    .ns = {.refcount = 1, .number = 4026531837u, .type = &user_ns_type},
    .lock = LOCK_INITIALIZER,
    .maps = {{1, &everybody}, {1, &everybody}},
};

static struct ns *user_ns_copy(struct ns *old_ns) {
    struct user_ns *old = (struct user_ns *) old_ns;
    if (old->level + 1 == LEVELS)
        return NULL;
    struct user_ns *new = calloc(1, sizeof(*new));
    if (new == NULL)
        return NULL;
    ns_init(&new->ns, &user_ns_type);
    new->ns.user = (struct user_ns *) ns_retain(&old->ns);
    new->level = old->level + 1;
    new->uid = current->euid;
    new->no_setgroups = old->no_setgroups;
    lock_init(&new->lock);
    return &new->ns;
}
static void user_ns_free(struct ns *old) {
    struct user_ns *ns = (struct user_ns *) old;
    free(ns->maps[USERS].ranges);
    free(ns->maps[GROUPS].ranges);
    free(ns);
}
const struct ns_type user_ns_type = {"user", CLONE_NEWUSER_, &first_user.ns, user_ns_copy, user_ns_free};

static struct user_ns *here(void) {
    return (struct user_ns *) ns_current(NS_USER);
}
static struct user_ns *or_first(struct user_ns *ns) {
    return ns != NULL ? ns : &first_user;
}
bool user_ns_is_full(struct ns *ns) {
    return ((struct user_ns *) ns)->level + 1 == LEVELS;
}

// ==== Numbers ====

static dword_t id_out(struct id_map *map, dword_t nr, dword_t count) {
    for (unsigned i = 0; i < map->count; i++) {
        struct id_range *r = &map->ranges[i];
        if (nr >= r->inside && nr - r->inside < r->count && count <= r->count - (nr - r->inside))
            return r->outside + (nr - r->inside);
    }
    return NO_ID;
}
static dword_t id_in(struct id_map *map, dword_t id) {
    for (unsigned i = 0; i < map->count; i++) {
        struct id_range *r = &map->ranges[i];
        if (id >= r->outside && id - r->outside < r->count)
            return r->inside + (id - r->outside);
    }
    return NO_ID;
}
static dword_t id_nr(struct user_ns *ns, int kind, dword_t id) {
    if (ns == &first_user || id == NO_ID)
        return id;
    dword_t nr = id_in(&ns->maps[kind], id);
    return nr != NO_ID ? nr : NOBODY_;
}
static dword_t id_from(int kind, dword_t nr) {
    struct user_ns *ns = here();
    return ns == &first_user || nr == NO_ID ? nr : id_out(&ns->maps[kind], nr, 1);
}
dword_t uid_nr(uid_t_ id) { return id_nr(here(), USERS, id); }
dword_t gid_nr(uid_t_ id) { return id_nr(here(), GROUPS, id); }
uid_t_ uid_from(dword_t nr) { return id_from(USERS, nr); }
uid_t_ gid_from(dword_t nr) { return id_from(GROUPS, nr); }

bool ids_are_here(uid_t_ uid, uid_t_ gid) {
    struct user_ns *ns = here();
    return ns == &first_user || (id_in(&ns->maps[USERS], uid) != NO_ID && id_in(&ns->maps[GROUPS], gid) != NO_ID);
}

static _Atomic unsigned made;       // any at all: until then there is nothing to translate
dword_t uid_nr_for(struct task *task, uid_t_ id) {
    if (made == 0)
        return id;
    struct ns *ns = ns_of(task, NS_USER);
    if (ns == NULL)
        return id;
    dword_t nr = id_nr((struct user_ns *) ns, USERS, id);
    ns_release(ns);
    return nr;
}

// ==== Root ====

static bool has_all(struct task *task, struct user_ns *ns) {
    if (ns == &first_user)
        return task->euid == 0;
    return task->ns_root || task->euid == id_out(&ns->maps[USERS], 0, 1);
}
bool is_root_here(void) {
    return current != NULL && has_all(current, here());
}
bool task_is_root(struct task *task) {
    struct ns *ns = ns_of(task, NS_USER);
    bool is = ns != NULL && has_all(task, (struct user_ns *) ns);
    if (ns != NULL)
        ns_release(ns);
    return is;
}
bool superuser(void) {
    return current != NULL && current->euid == 0 && here() == &first_user;
}
bool root_in(struct user_ns *ns) {
    if (current == NULL)
        return false;
    struct user_ns *mine = here();
    for (ns = or_first(ns); ns != NULL; ns = ns->ns.user) {
        if (ns == mine)
            return has_all(current, mine);
        if (ns->ns.user == mine && ns->uid == current->euid)
            return true;
    }
    return false;
}
bool root_over(const struct statbuf *stat) {
    return superuser() || (is_root_here() && ids_are_here(stat->uid, stat->gid));
}
bool root_over_task(struct task *task) {
    if (superuser())
        return true;
    if (made == 0)
        return false;
    struct ns *ns = ns_of(task, NS_USER);
    bool is = ns != NULL && root_in((struct user_ns *) ns);
    if (ns != NULL)
        ns_release(ns);
    return is;
}

bool is_uid_0(uid_t_ id) {
    struct user_ns *ns = here();
    return id != NO_ID && id == (ns == &first_user ? 0 : id_out(&ns->maps[USERS], 0, 1));
}

int user_ns_may_make(void) {
    if (!ids_are_here(current->euid, current->egid))
        return _EPERM;
    char root[MAX_PATH];
    int err = fs_root_path(current->fs, root);
    if (err < 0)
        return err;
    // A chroot() is a wall until one may do another.
    return strcmp(root, "/") == 0 ? 0 : _EPERM;
}
void user_ns_entered(struct task *task) {
    made = 1;
    task->ns_root = true;
    task->keepcaps = task->kept_setid = false;
}

bool may_setgroups(void) {
    struct user_ns *ns = here();
    return may_setid() && ns->maps[GROUPS].count != 0 && !ns->no_setgroups;
}

// ==== The maps, in /proc/<pid> ====

static bool overlap(dword_t a, dword_t b, dword_t a_count, dword_t b_count) {
    return a < b ? b - a < a_count : a - b < b_count;
}

static int parse_map(char *text, struct id_range *ranges, unsigned *count) {
    unsigned n = 0;
    char *rest = text;
    for (char *line; (line = strsep(&rest, "\n")) != NULL;) {
        if (*line == '\0' && rest == NULL)
            break;
        dword_t numbers[3];
        for (int i = 0; i < 3; i++) {
            char *end;
            line += strspn(line, " \t");
            unsigned long number = strtoul(line, &end, 10);
            if (*line < '0' || *line > '9' || number > NO_ID)
                return _EINVAL;
            numbers[i] = number;
            line = end;
        }
        if (line[strspn(line, " \t")] != '\0' || n == MAP_RANGES)
            return _EINVAL;
        struct id_range new = {numbers[0], numbers[1], numbers[2]};
        if (new.inside == NO_ID || new.outside == NO_ID || new.count == 0 ||
                new.inside + new.count <= new.inside || new.outside + new.count <= new.outside)
            return _EINVAL;
        for (unsigned i = 0; i < n; i++)
            if (overlap(new.inside, ranges[i].inside, new.count, ranges[i].count) ||
                    overlap(new.outside, ranges[i].outside, new.count, ranges[i].count))
                return _EINVAL;
        ranges[n++] = new;
    }
    *count = n;
    return n > 0 ? 0 : _EINVAL;
}

// Without being root around it: oneself alone. A group only where setgroups()
// is off, or one could leave a group that is there to keep one out.
static bool may_map(struct user_ns *ns, int kind, const struct id_range *ranges, unsigned count) {
    struct user_ns *around = ns->ns.user;
    if (root_in(around))
        return true;
    if (count != 1 || ranges[0].count != 1 || ns->uid != current->euid)
        return false;
    dword_t id = id_out(&around->maps[kind], ranges[0].outside, 1);
    return kind == USERS ? id == current->euid : ns->no_setgroups && id == current->egid;
}

int user_ns_write_map(struct ns *of, bool groups, char *text) {
    struct user_ns *ns = (struct user_ns *) of, *around = ns->ns.user;
    const int kind = groups ? GROUPS : USERS;
    if (ns == &first_user || (here() != ns && here() != around) || !root_in(ns))
        return _EPERM;
    struct id_range *ranges = calloc(MAP_RANGES, sizeof(*ranges));
    if (ranges == NULL)
        return _ENOMEM;
    unsigned count = 0;
    lock(&ns->lock);
    int err = ns->maps[kind].count != 0 ? _EPERM : parse_map(text, ranges, &count);
    if (err >= 0 && !may_map(ns, kind, ranges, count))
        err = _EPERM;
    for (unsigned i = 0; i < count && err >= 0; i++) {
        ranges[i].outside = id_out(&around->maps[kind], ranges[i].outside, ranges[i].count);
        if (ranges[i].outside == NO_ID)
            err = _EPERM;
    }
    if (err >= 0) {
        ns->maps[kind].ranges = ranges;
        ns->maps[kind].count = count;
    }
    unlock(&ns->lock);
    if (err < 0)
        free(ranges);
    return err;
}

void user_ns_show_map(struct ns *of, bool groups, struct proc_data *buf) {
    struct user_ns *ns = (struct user_ns *) of, *seen = here();
    const int kind = groups ? GROUPS : USERS;
    if (seen == ns && ns->ns.user != NULL)
        seen = ns->ns.user;
    for (unsigned i = 0; i < ns->maps[kind].count; i++) {
        struct id_range *r = &ns->maps[kind].ranges[i];
        proc_printf(buf, "%10u %10u %10u\n", r->inside, seen == &first_user ? r->outside : id_in(&seen->maps[kind], r->outside), r->count);
    }
}

bool user_ns_has_setgroups(struct ns *of) {
    return !((struct user_ns *) of)->no_setgroups;
}
int user_ns_set_setgroups(struct ns *of, bool on) {
    struct user_ns *ns = (struct user_ns *) of;
    if (!root_in(ns))
        return _EPERM;
    int err = 0;
    lock(&ns->lock);
    if (on ? ns->no_setgroups : ns->maps[GROUPS].count != 0)
        err = _EPERM;
    else if (!on)
        ns->no_setgroups = true;
    unlock(&ns->lock);
    return err;
}

uid_t_ user_ns_maker(struct ns *ns) {
    return ((struct user_ns *) ns)->uid;
}
bool user_ns_is_in(struct user_ns *ns, struct user_ns *outer) {
    for (ns = or_first(ns); ns != NULL; ns = ns->ns.user)
        if (ns == or_first(outer))
            return true;
    return false;
}
