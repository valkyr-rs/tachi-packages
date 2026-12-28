/* SPDX-License-Identifier: MIT */
/*
 * Tachi Focus, the parts of tachi-focusd that need no D-Bus and no
 * privileges of its own: reading KWin's list, finding each app's systemd
 * unit, lowering a hidden app's priorities and putting them back, and
 * working out the slow cores' share. Tested by focus-test.c against a
 * made-up /proc, /sys and cgroup tree and made-up priorities.
 */
#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/* Where the kernel's files are; the test points these at a fake tree. */
extern const char *focus_proc_root;   /* "/proc" */
extern const char *focus_cgroup_root; /* "/sys/fs/cgroup" */
extern const char *focus_sys_root;    /* "/sys" */
/* Where a hidden app's old priorities are kept, for a tachi-focusd that
 * starts after a crash; "" for nowhere. */
extern char focus_run_dir[64];        /* "/run/user/1000/tachi-focus" */

/* A thread's priority, read (errno says if that failed) and set (0 or -1);
 * the test has its own. */
extern int (*focus_get_nice)(pid_t tid);
extern int (*focus_set_nice)(pid_t tid, int nice);

#define FOCUS_NICE_STEP 10

enum {
    FOCUS_GONE = -1,  /* no window any more: back to normal, then forgotten */
    FOCUS_HIDDEN = 0, /* minimised, or on another desktop or activity */
    FOCUS_SHOWN = 1,  /* on screen, not in front */
    FOCUS_FRONT = 2,  /* the window you're using */
};

/* A thread that was in the app when it was hidden: put back only if still
 * what it was set to, so a priority someone else changed is left alone. */
struct focus_nice {
    pid_t tid, tgid;
    uint64_t start; /* when it began: a thread id can be used again */
    signed char was, set;
    signed char policy; /* its scheduling policy (normal, batch, idle) */
};

struct focus_unit {
    char name[256];   /* app-org.kde.dolphin@1a2b.service */
    char cgroup[512]; /* its path under the cgroup root, from '/' */
    int state;        /* what KWin's latest list says */
    int applied;      /* what was last done to it; -2 before anything */
    uint64_t request; /* Latest property request, valid across array moves. */
    bool retry;       /* systemd refused the last change: send it again */
    int failures;     /* refusals in a row */
    struct focus_nice *nice;
    size_t n_nice, cap_nice;
};

struct focus_set {
    struct focus_unit *units;
    size_t n, cap;
};

/* The systemd unit an app's process runs in: the group right below
 * app.slice. For an app started through D-Bus that is a slice of its own
 * (app-dbus….slice) with the app's service inside: the slice is what
 * competes with the other apps, so it is what gets the priority. Only the
 * user's own apps count: processes owned by @uid in its user manager's
 * app.slice. Returns
 * 0 and fills @name and @cgroup, or -1 for anything else (the desktop
 * itself, other users, a process that has gone). */
int focus_unit_of(pid_t pid, uid_t uid, char *name, size_t name_size, char *cgroup, size_t cgroup_size);

/* Reads KWin's list (5-byte records: pid, little-endian, then the state)
 * into @set. Every unit's state is set from it; units that were known and
 * are not in it get FOCUS_GONE. Returns the number of records read, or -1
 * if the list is malformed (then @set is untouched). */
int focus_read(struct focus_set *set, const uint8_t *data, size_t size, uid_t uid);

/* Drops a unit (after it has been put back to normal). */
void focus_forget(struct focus_set *set, size_t index);

/* Finds a unit by name, or NULL. */
struct focus_unit *focus_find(struct focus_set *set, const char *name);

/* Lowers every thread of a hidden app by FOCUS_NICE_STEP, after saving what
 * they were. Only threads of @uid's processes are ever touched. */
void focus_lower(struct focus_unit *u, uid_t uid);

/* Puts the app's priorities back, those of threads and programs it started
 * while hidden too, as they took on its lowered priority. A program that
 * changed its own priority since keeps it. */
void focus_restore(struct focus_unit *u, uid_t uid);

/* Adds the apps a crashed tachi-focusd left lowered, as hidden before and
 * without a window now, so that applying @set puts them back. */
void focus_load(struct focus_set *set, uid_t uid);

/* app.slice's memory protection while the app in front uses @usage: that
 * much, at most a quarter of @ram. @sent is what it has now (UINT64_MAX:
 * unknown), kept while the difference is small. */
uint64_t focus_slice_low(uint64_t usage, uint64_t ram, uint64_t sent);

/* The slow cores' speed as a share of the fast ones', in percent (from
 * each CPU's cpu_capacity): a cap at or below it lets the scheduler keep
 * a task on the slow cores. 100 when all cores are alike or unknown. */
int focus_slow_core_share(void);

/* Whether this Mac runs on its battery: it has a charger input and nothing is
 * plugged in. Desktops and virtual machines have none: false. */
bool focus_on_battery(void);

void focus_free(struct focus_set *set);
