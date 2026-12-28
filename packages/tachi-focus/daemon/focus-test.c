/* SPDX-License-Identifier: MIT */
/*
 * Test for focus-core.c against a made-up /proc, /sys and cgroup tree:
 *   focus-test DIR    (DIR is created and filled)
 * Priorities are made up too: nothing running is changed.
 * Exits non-zero on the first wrong answer.
 */
#define _GNU_SOURCE
#include "focus-core.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                 \
        }                                                               \
    } while (0)

static char root[512];

static void put(const char *rel, const char *text) {
    char path[1024];
    if ((size_t)snprintf(path, sizeof path, "%s/%s", root, rel) >= sizeof path) exit(2);
    /* Every folder on the way, then the file. */
    for (char *slash = strchr(path + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        if (mkdir(path, 0755) < 0 && errno != EEXIST) exit(2);
        *slash = '/';
    }
    FILE *f = fopen(path, "w");
    if (!f) exit(2);
    fputs(text, f);
    fclose(f);
}

/* A process: its /proc/PID directory (owned by us) and cgroup file. */
static void proc(int pid, const char *cgroup) {
    char rel[64], text[600];
    snprintf(rel, sizeof rel, "proc/%d/cgroup", pid);
    snprintf(text, sizeof text, "0::%s\n", cgroup);
    put(rel, text);
}

static void record(uint8_t *at, uint32_t pid, int state) {
    at[0] = pid & 0xff;
    at[1] = pid >> 8 & 0xff;
    at[2] = pid >> 16 & 0xff;
    at[3] = pid >> 24 & 0xff;
    at[4] = (uint8_t)state;
}

/* ---- made-up priorities ---- */

static struct { int nice, sets; bool alive; } threads[2000];

static int fake_get(pid_t tid) {
    errno = threads[tid].alive ? 0 : ESRCH;
    return threads[tid].nice;
}

static int fake_set(pid_t tid, int nice) {
    if (!threads[tid].alive) {
        errno = ESRCH;
        return -1;
    }
    threads[tid].nice = nice;
    threads[tid].sets++;
    return 0;
}

static char game[400]; /* the app's group */

/* A thread of process @tgid, child of @ppid. Its name is a nasty one. */
static void thread(int tid, int tgid, int ppid, int start, int policy, int nice) {
    char rel[80], text[300];
    snprintf(rel, sizeof rel, "proc/%d/task/%d/comm", tgid, tid);
    put(rel, "x\n");
    snprintf(rel, sizeof rel, "proc/%d/stat", tid);
    snprintf(text, sizeof text,
             "%d (a) 9 (b) S %d 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 %d 1 0 %d 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 17 1 0 %d 0 0 0\n",
             tid, ppid, nice, start, policy);
    put(rel, text);
    threads[tid].nice = nice;
    threads[tid].alive = true;
    threads[tid].sets = 0;
}

static void procs(const char *sub, const char *list) {
    char rel[600];
    snprintf(rel, sizeof rel, "cgroup%s%s/cgroup.procs", game, sub);
    put(rel, list);
}

static bool saved(void) {
    char path[400];
    snprintf(path, sizeof path, "%s/app-steam@3c.scope", focus_run_dir);
    return access(path, F_OK) == 0;
}

/* Hides an app, lets it start things, and shows it again. */
static void test_priorities(uid_t me) {
    enum { OTHER = 0, BATCH = 3 };
    struct focus_unit u = {0};
    snprintf(u.name, sizeof u.name, "app-steam@3c.scope");
    snprintf(u.cgroup, sizeof u.cgroup, "%s", game);

    thread(1100, 1100, 1, 50, OTHER, 0);
    thread(1101, 1100, 1, 51, OTHER, 0);
    thread(1102, 1100, 1, 52, OTHER, 10); /* a thread that is low by itself */
    thread(1110, 1110, 1100, 53, OTHER, 19);  /* a program as low as it gets */
    thread(1120, 1120, 1100, 54, OTHER, -5);
    procs("", "1100\n1110\n");
    procs("/inner", "1120\n");
    focus_lower(&u, me);
    CHECK(u.n_nice == 5 && saved());
    CHECK(threads[1100].nice == 10 && threads[1101].nice == 10 && threads[1102].nice == 19);
    CHECK(threads[1110].nice == 19 && threads[1110].sets == 0 && threads[1120].nice == 5);

    /* Started while hidden: they take on the lowered priority. */
    thread(1103, 1100, 1, 60, OTHER, 10);
    thread(1104, 1100, 1, 61, OTHER, 19);     /* by the thread that was at 10 */
    thread(1200, 1200, 1100, 62, OTHER, 10);  /* a launcher, then its game */
    thread(1210, 1210, 1200, 63, OTHER, 10);
    thread(1211, 1210, 1200, 64, OTHER, 10);
    thread(1220, 1220, 1, 65, OTHER, 10);     /* what started it has ended */
    thread(1230, 1230, 1100, 66, OTHER, 15);  /* lowered itself further */
    thread(1231, 1231, 1230, 67, OTHER, 15);
    thread(1240, 1240, 1200, 68, BATCH, 10);  /* a compiler, as ananicy sets it */
    thread(1250, 1250, 1110, 69, OTHER, 19);  /* by the program at 19 */
    thread(1260, 1260, 1120, 70, OTHER, 5);
    threads[1101].nice = 3;                   /* someone changed it meanwhile */
    procs("", "1100\n1110\n1200\n1210\n1220\n1230\n1231\n1240\n1250\n");
    procs("/inner", "1120\n1260\n");
    focus_restore(&u, me);
    CHECK(!saved() && u.n_nice == 0);
    CHECK(threads[1100].nice == 0 && threads[1102].nice == 10 && threads[1120].nice == -5);
    CHECK(threads[1101].nice == 3 && threads[1110].nice == 19);
    CHECK(threads[1103].nice == 0 && threads[1104].nice == 10);
    CHECK(threads[1200].nice == 0 && threads[1210].nice == 0 && threads[1211].nice == 0);
    CHECK(threads[1220].nice == 0 && threads[1260].nice == -5);
    CHECK(threads[1230].nice == 15 && threads[1231].nice == 15 && threads[1240].nice == 10);
    CHECK(threads[1250].nice == 19);

    /* tachi-focusd is killed while the app is hidden. The next one puts the
     * priorities back, but not on a thread id used again since, and never
     * above normal: the file is the user's. */
    thread(1101, 1100, 1, 51, OTHER, 0);
    procs("", "1100\n1110\n1200\n");
    procs("/inner", "1120\n");
    focus_lower(&u, me);
    CHECK(threads[1100].nice == 10 && threads[1120].nice == 5 && saved());
    free(u.nice);
    thread(1101, 1100, 1, 99, OTHER, 10);  /* a new thread at the old id */
    thread(1200, 1200, 1, 98, BATCH, 10); /* a new program at the old id */
    struct focus_set set = {0};
    focus_load(&set, me);
    CHECK(set.n == 1 && set.units[0].applied == FOCUS_HIDDEN && set.units[0].state == FOCUS_GONE);
    CHECK(strcmp(set.units[0].cgroup, game) == 0);
    focus_restore(&set.units[0], me);
    CHECK(threads[1100].nice == 0 && threads[1102].nice == 10 && threads[1120].nice == 0);
    CHECK(threads[1101].nice == 0 && threads[1200].nice == 10 && !saved());
    focus_free(&set);

    /* Processes of someone else are left alone. */
    struct focus_unit v = {0};
    snprintf(v.name, sizeof v.name, "app-steam@3c.scope");
    snprintf(v.cgroup, sizeof v.cgroup, "%s", game);
    focus_lower(&v, me + 1);
    CHECK(v.n_nice == 0 && threads[1100].nice == 0);
    focus_restore(&v, me);
    free(v.nice);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s DIR\n", argv[0]);
        return 2;
    }
    snprintf(root, sizeof root, "%s", argv[1]);
    uid_t me = getuid();
    char app[256], other[256];
    snprintf(app, sizeof app, "/user.slice/user-%u.slice/user@%u.service/app.slice", me, me);
    snprintf(other, sizeof other, "/user.slice/user-%u.slice/user@%u.service/session.slice", me, me);

    char cg[600];
    snprintf(cg, sizeof cg, "%s/app-org.kde.dolphin@1a.service", app);
    proc(100, cg);
    snprintf(cg, sizeof cg, "%s/app-brave@2b.scope", app);
    proc(200, cg);
    snprintf(cg, sizeof cg, "%s/app-brave@2b.scope/renderers", app); /* a browser's own sub-group */
    proc(201, cg);
    snprintf(cg, sizeof cg, "%s/plasma-plasmashell.service", other); /* the desktop itself */
    proc(300, cg);
    snprintf(cg, sizeof cg, "%s/app-steam@3c.scope", app);
    proc(400, cg);
    snprintf(cg, sizeof cg, "%s/not-a-unit", app); /* not .scope or .service */
    proc(500, cg);
    proc(600, "/system.slice/sshd.service");
    /* D-Bus gives each app it starts a slice of its own. */
    snprintf(cg, sizeof cg, "%s/app-dbus\\x2d:1.2\\x2dorg.gnome.Nautilus.slice/dbus-:1.2-org.gnome.Nautilus@0.service",
             app);
    proc(700, cg);

    put("sys/devices/system/cpu/cpu0/cpu_capacity", "391\n");
    put("sys/devices/system/cpu/cpu1/cpu_capacity", "391\n");
    put("sys/devices/system/cpu/cpu4/cpu_capacity", "1024\n");
    put("sys/devices/system/cpu/cpu5/cpu_capacity", "1024\n");

    static char p[600], c[600], s[600];
    snprintf(p, sizeof p, "%s/proc", root);
    snprintf(c, sizeof c, "%s/cgroup", root);
    snprintf(s, sizeof s, "%s/sys", root);
    focus_proc_root = p;
    focus_cgroup_root = c;
    focus_sys_root = s;

    /* Which unit a process belongs to. */
    char name[256], path[600];
    CHECK(focus_unit_of(100, me, name, sizeof name, path, sizeof path) == 0);
    CHECK(strcmp(name, "app-org.kde.dolphin@1a.service") == 0);
    CHECK(focus_unit_of(201, me, name, sizeof name, path, sizeof path) == 0);
    CHECK(strcmp(name, "app-brave@2b.scope") == 0);
    snprintf(cg, sizeof cg, "%s/app-brave@2b.scope", app);
    CHECK(strcmp(path, cg) == 0);
    snprintf(cg, sizeof cg, "%s/app-dbus\\x2d:1.2\\x2dorg.gnome.Nautilus.slice", app);
    CHECK(focus_unit_of(700, me, name, sizeof name, path, sizeof path) == 0); /* started through D-Bus */
    CHECK(strcmp(name, "app-dbus\\x2d:1.2\\x2dorg.gnome.Nautilus.slice") == 0 && strcmp(path, cg) == 0);
    CHECK(focus_unit_of(300, me, name, sizeof name, path, sizeof path) < 0); /* desktop: never touched */
    CHECK(focus_unit_of(500, me, name, sizeof name, path, sizeof path) < 0);
    CHECK(focus_unit_of(600, me, name, sizeof name, path, sizeof path) < 0);
    CHECK(focus_unit_of(999, me, name, sizeof name, path, sizeof path) < 0); /* gone */
    CHECK(focus_unit_of(100, me + 1, name, sizeof name, path, sizeof path) < 0); /* someone else's */

    /* KWin's list: Dolphin in front, Brave's two processes (one hidden, one
     * on screen: the app takes the higher), Steam hidden, the desktop. */
    uint8_t list[6 * 5];
    record(list + 0, 100, FOCUS_FRONT);
    record(list + 5, 200, FOCUS_HIDDEN);
    record(list + 10, 201, FOCUS_SHOWN);
    record(list + 15, 300, FOCUS_FRONT);
    record(list + 20, 400, FOCUS_HIDDEN);
    record(list + 25, 999, FOCUS_SHOWN);
    struct focus_set set = {0};
    CHECK(focus_read(&set, list, sizeof list, me) == 6);
    CHECK(set.n == 3);
    struct focus_unit *u;
    CHECK((u = focus_find(&set, "app-org.kde.dolphin@1a.service")) && u->state == FOCUS_FRONT && u->applied == -2);
    CHECK((u = focus_find(&set, "app-brave@2b.scope")) && u->state == FOCUS_SHOWN);
    CHECK((u = focus_find(&set, "app-steam@3c.scope")) && u->state == FOCUS_HIDDEN);

    /* Steam's window closes: it is marked gone, the others keep theirs. */
    CHECK(focus_read(&set, list, 20, me) == 4);
    CHECK((u = focus_find(&set, "app-steam@3c.scope")) && u->state == FOCUS_GONE);
    CHECK((u = focus_find(&set, "app-org.kde.dolphin@1a.service")) && u->state == FOCUS_FRONT);
    size_t steam = (size_t)(focus_find(&set, "app-steam@3c.scope") - set.units);
    focus_forget(&set, steam);
    CHECK(set.n == 2 && !focus_find(&set, "app-steam@3c.scope"));

    /* KWin's effect is switched off: an empty list, and everything is gone. */
    CHECK(focus_read(&set, list, 0, me) == 0);
    CHECK((u = focus_find(&set, "app-org.kde.dolphin@1a.service")) && u->state == FOCUS_GONE);
    CHECK(focus_read(&set, list, 20, me) == 4);

    /* A broken list changes nothing. */
    CHECK(focus_read(&set, list, 7, me) < 0);
    CHECK((u = focus_find(&set, "app-org.kde.dolphin@1a.service")) && u->state == FOCUS_FRONT);
    /* A state out of range is skipped. */
    uint8_t bad[5];
    record(bad, 100, 7);
    CHECK(focus_read(&set, bad, sizeof bad, me) == 1);
    CHECK((u = focus_find(&set, "app-org.kde.dolphin@1a.service")) && u->state == FOCUS_GONE);

    /* The slow cores: 391 of 1024 is 38%. Alike or unknown: 100. */
    CHECK(focus_slow_core_share() == 38);
    put("sys/devices/system/cpu/cpu0/cpu_capacity", "1024\n");
    put("sys/devices/system/cpu/cpu1/cpu_capacity", "1024\n");
    CHECK(focus_slow_core_share() == 100);

    /* On battery only with a charger input that has nothing in it. */
    CHECK(!focus_on_battery());
    put("sys/class/power_supply/macsmc-battery/type", "Battery\n");
    put("sys/class/power_supply/macsmc-battery/online", "1\n");
    CHECK(!focus_on_battery());
    put("sys/class/power_supply/macsmc-ac/type", "Mains\n");
    put("sys/class/power_supply/macsmc-ac/online", "0\n");
    CHECK(focus_on_battery());
    put("sys/class/power_supply/macsmc-ac/online", "1\n");
    CHECK(!focus_on_battery());
    snprintf(s, sizeof s, "%s/nothing", root);
    CHECK(focus_slow_core_share() == 100);

    focus_free(&set);

    /* app.slice's protection follows the front app, up to a quarter. */
    const uint64_t gib = 1 << 30, ram = 16 * gib;
    CHECK(focus_slice_low(gib, ram, UINT64_MAX) == gib);
    CHECK(focus_slice_low(gib, ram, 0) == gib);
    CHECK(focus_slice_low(gib + gib / 8, ram, gib) == gib); /* small changes: nothing sent */
    CHECK(focus_slice_low(gib - gib / 8, ram, gib) == gib);
    CHECK(focus_slice_low(2 * gib, ram, gib) == 2 * gib);
    CHECK(focus_slice_low(12 * gib, ram, 2 * gib) == 4 * gib);
    CHECK(focus_slice_low(12 * gib, ram, 4 * gib - 1) == 4 * gib);
    CHECK(focus_slice_low(gib, ram, 4 * gib) == gib);

    snprintf(focus_run_dir, sizeof focus_run_dir, "focus-test-run.%d", (int)getpid());
    snprintf(game, sizeof game, "%s/app-steam@3c.scope", app);
    focus_get_nice = fake_get;
    focus_set_nice = fake_set;
    test_priorities(me);
    CHECK(rmdir(focus_run_dir) == 0); /* nothing left behind */

    if (failures) {
        fprintf(stderr, "focus-test: %d failures\n", failures);
        return 1;
    }
    puts("focus-test: passed");
    return 0;
}
