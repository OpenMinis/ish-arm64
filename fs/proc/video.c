// The video devices in /sys, where programs look what a device node is: the devices
// themselves in /sys/devices/virtual/video4linux, and links to them by class and by
// number, as on Linux. Nothing of it is there if the host has no codecs (fs/video.h).
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "fs/proc.h"
#include "fs/video.h"
#include "misc.h"

#define DEVICES 2
static const char *const names[DEVICES] = {"ish video decoder", "ish video encoder"};

static int show_dev(struct proc_entry *entry, struct proc_data *buf) {
    proc_printf(buf, "%d:%d\n", VIDEO_MAJOR, (int) entry->fd);
    return 0;
}
static int show_index(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "0\n");
    return 0;
}
static int show_name(struct proc_entry *entry, struct proc_data *buf) {
    proc_printf(buf, "%s\n", names[entry->fd]);
    return 0;
}
static int show_uevent(struct proc_entry *entry, struct proc_data *buf) {
    proc_printf(buf, "MAJOR=%d\nMINOR=%d\nDEVNAME=video%d\n", VIDEO_MAJOR, (int) entry->fd, (int) entry->fd);
    return 0;
}
static struct proc_children device_children = PROC_CHILDREN({
    {"dev", .show = show_dev},
    {"index", .show = show_index},
    {"name", .show = show_name},
    {"uevent", .show = show_uevent},
});

static void video_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "video%d", (int) entry->fd);
}
static void number_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d:%d", VIDEO_MAJOR, (int) entry->fd);
}
static int link_readlink(struct proc_entry *entry, char *buf) {
    sprintf(buf, "../../devices/virtual/video4linux/video%d", (int) entry->fd);
    return 0;
}
static struct proc_dir_entry device = {NULL, S_IFDIR, .getname = video_getname, .children = &device_children};
static struct proc_dir_entry by_class = {NULL, S_IFLNK, .getname = video_getname, .readlink = link_readlink};
static struct proc_dir_entry by_number = {NULL, S_IFLNK, .getname = number_getname, .readlink = link_readlink};

static bool each(struct proc_dir_entry *what, uint64_t *index, struct proc_entry *next) {
    if (!video_has_codecs() || *index >= DEVICES)
        return false;
    *next = (struct proc_entry) {.meta = what, .fd = (*index)++};
    return true;
}
bool sys_video_devices_readdir(struct proc_entry *UNUSED(entry), uint64_t *index, struct proc_entry *next) {
    return each(&device, index, next);
}
bool sys_video_class_readdir(struct proc_entry *UNUSED(entry), uint64_t *index, struct proc_entry *next) {
    return each(&by_class, index, next);
}
bool sys_video_numbers_readdir(struct proc_entry *UNUSED(entry), uint64_t *index, struct proc_entry *next) {
    return each(&by_number, index, next);
}
