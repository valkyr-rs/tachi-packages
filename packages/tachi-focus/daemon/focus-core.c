/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "focus-core.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

const char *focus_proc_root = "/proc";
const char *focus_cgroup_root = "/sys/fs/cgroup";
const char *focus_sys_root = "/sys";
char focus_run_dir[64];

static int get_nice(pid_t tid) {
    errno = 0;
    return getpriority(PRIO_PROCESS, (id_t)tid);
}

static int set_nice(pid_t tid, int nice) {
    return setpriority(PRIO_PROCESS, (id_t)tid, nice);
}

int (*focus_get_nice)(pid_t tid) = get_nice;
int (*focus_set_nice)(pid_t tid, int nice) = set_nice;

/* A small file's text (cgroup and sysfs files), without the newline. */
static int read_small(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n;
    do n = read(fd, buf, size - 1);
    while (n < 0 && errno == EINTR);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    return 0;
}

static bool ends_with(const char *s, size_t len, const char *end) {
    size_t n = strlen(end);
    return len > n && memcmp(s + len - n, end, n) == 0;
}

static bool is_unit(const char *s, size_t len) {
    return ends_with(s, len, ".scope") || ends_with(s, len, ".service") || ends_with(s, len, ".slice");
}

static int app_slice_of(uid_t uid, char *out, size_t size) {
    return snprintf(out, size, "/user.slice/user-%u.slice/user@%u.service/app.slice/", (unsigned)uid, (unsigned)uid);
}

int focus_unit_of(pid_t pid, uid_t uid, char *name, size_t name_size, char *cgroup, size_t cgroup_size) {
    char path[256], text[1024];
    struct stat st;
    snprintf(path, sizeof path, "%s/%d", focus_proc_root, (int)pid);
    if (stat(path, &st) < 0 || st.st_uid != uid) return -1;
    snprintf(path, sizeof path, "%s/%d/cgroup", focus_proc_root, (int)pid);
    if (read_small(path, text, sizeof text) < 0) return -1;
    /* cgroup v2: one line, "0::/user.slice/.../app.slice/app-x@y.service". */
    char *line = strstr(text, "0::");
    if (!line) return -1;
    line += 3;
    line[strcspn(line, "\n")] = 0;
    char app_slice[128];
    size_t n = (size_t)app_slice_of(uid, app_slice, sizeof app_slice);
    if (strncmp(line, app_slice, n) != 0) return -1;
    /* The unit is the first part after app.slice; what is inside it (a
     * browser's own sub-groups, the service in a D-Bus app's slice) stays
     * with it. */
    const char *unit = line + n;
    size_t len = strcspn(unit, "/");
    if (len == 0 || len >= name_size) return -1;
    if (!is_unit(unit, len)) return -1;
    if (n + len >= cgroup_size) return -1;
    memcpy(name, unit, len);
    name[len] = 0;
    memcpy(cgroup, line, n + len);
    cgroup[n + len] = 0;
    return 0;
}

struct focus_unit *focus_find(struct focus_set *set, const char *name) {
    for (size_t i = 0; i < set->n; i++)
        if (strcmp(set->units[i].name, name) == 0) return &set->units[i];
    return NULL;
}

static struct focus_unit *add_unit(struct focus_set *set, const char *name, const char *cgroup) {
    if (set->n == set->cap) {
        size_t cap = set->cap ? set->cap * 2 : 16;
        struct focus_unit *u = realloc(set->units, cap * sizeof *u);
        if (!u) return NULL;
        set->units = u;
        set->cap = cap;
    }
    struct focus_unit *u = &set->units[set->n++];
    memset(u, 0, sizeof *u);
    snprintf(u->name, sizeof u->name, "%s", name);
    snprintf(u->cgroup, sizeof u->cgroup, "%s", cgroup);
    u->state = FOCUS_GONE;
    u->applied = -2;
    return u;
}

int focus_read(struct focus_set *set, const uint8_t *data, size_t size, uid_t uid) {
    if (size % 5 != 0) return -1;
    for (size_t i = 0; i < set->n; i++) set->units[i].state = FOCUS_GONE;
    int records = 0;
    for (size_t at = 0; at < size; at += 5, records++) {
        uint32_t pid = (uint32_t)data[at] | (uint32_t)data[at + 1] << 8 | (uint32_t)data[at + 2] << 16 |
                       (uint32_t)data[at + 3] << 24;
        int state = data[at + 4];
        if (pid == 0 || pid > INT32_MAX || state > FOCUS_FRONT) continue;
        char name[256], cgroup[512];
        if (focus_unit_of((pid_t)pid, uid, name, sizeof name, cgroup, sizeof cgroup) < 0) continue;
        struct focus_unit *u = focus_find(set, name);
        if (!u && !(u = add_unit(set, name, cgroup))) continue;
        if (state > u->state) u->state = state;
    }
    return records;
}

void focus_forget(struct focus_set *set, size_t index) {
    if (index >= set->n) return;
    free(set->units[index].nice);
    set->units[index] = set->units[--set->n];
}

/* ---- priorities ---- */

struct task {
    pid_t ppid;
    int policy;
    uint64_t start;
};

/* What /proc says of a process or thread. Its name comes second, in
 * brackets, and may hold anything: the fields are counted from its end. */
static int read_task(pid_t tid, struct task *t) {
    char path[320], text[1024];
    *t = (struct task){0};
    snprintf(path, sizeof path, "%s/%d/stat", focus_proc_root, (int)tid);
    if (read_small(path, text, sizeof text) < 0) return -1;
    char *at = strrchr(text, ')');
    if (!at) return -1;
    int field = 2;
    for (at = strchr(at, ' '); at; at = strchr(at + 1, ' ')) {
        field++;
        if (field == 4) t->ppid = (pid_t)strtol(at + 1, NULL, 10);
        if (field == 22) t->start = strtoull(at + 1, NULL, 10);
        if (field == 41) {
            t->policy = (int)strtol(at + 1, NULL, 10);
            return 0;
        }
    }
    return -1;
}

typedef void (*each_thread_fn)(struct focus_unit *u, pid_t tgid, pid_t tid, int *done);

static void each_thread_of(struct focus_unit *u, pid_t pid, uid_t uid, each_thread_fn fn, int *done) {
    char path[320];
    struct stat st;
    snprintf(path, sizeof path, "%s/%d", focus_proc_root, (int)pid);
    if (stat(path, &st) < 0 || st.st_uid != uid) return;
    snprintf(path, sizeof path, "%s/%d/task", focus_proc_root, (int)pid);
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        long tid = strtol(e->d_name, NULL, 10);
        if (tid > 0) fn(u, pid, (pid_t)tid, done);
    }
    closedir(d);
}

/* Calls @fn for every thread of the app. A group lists only its own
 * processes, and an app may make sub-groups of its own (a browser does), so
 * they are walked too, with a small stack of paths. */
static void each_thread(struct focus_unit *u, uid_t uid, each_thread_fn fn, int *done) {
    char first[800];
    snprintf(first, sizeof first, "%s%s", focus_cgroup_root, u->cgroup);
    size_t n = 0, cap = 8;
    char **stack = malloc(sizeof *stack * cap);
    if (!stack) return;
    if ((stack[0] = strdup(first))) n = 1;
    while (n) {
        char *dir = stack[--n], *file = NULL;
        if (asprintf(&file, "%s/cgroup.procs", dir) < 0) file = NULL;
        FILE *f = file ? fopen(file, "re") : NULL;
        free(file);
        if (f) {
            int pid;
            while (fscanf(f, "%d", &pid) == 1) each_thread_of(u, (pid_t)pid, uid, fn, done);
            fclose(f);
        }
        DIR *d = opendir(dir);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (e->d_type != DT_DIR || e->d_name[0] == '.') continue;
            if (n == cap) {
                char **s = realloc(stack, sizeof *s * cap * 2);
                if (!s) continue;
                stack = s;
                cap *= 2;
            }
            char *sub = NULL;
            if (asprintf(&sub, "%s/%s", dir, e->d_name) >= 0) stack[n++] = sub;
        }
        if (d) closedir(d);
        free(dir);
    }
    free(stack);
}

static struct focus_nice *add_record(struct focus_unit *u) {
    if (u->n_nice == u->cap_nice) {
        size_t cap = u->cap_nice ? u->cap_nice * 2 : 64;
        struct focus_nice *n = realloc(u->nice, cap * sizeof *n);
        if (!n) return NULL;
        u->nice = n;
        u->cap_nice = cap;
    }
    return &u->nice[u->n_nice++];
}

/* Notes a thread and what it is to be set to. One already at the bottom is
 * noted too: its programs are low on purpose, not because it was hidden. */
static void plan_one(struct focus_unit *u, pid_t tgid, pid_t tid, int *done) {
    (void)done;
    struct task t;
    int now = focus_get_nice(tid);
    if (errno || read_task(tid, &t) < 0) return;
    int set = now + FOCUS_NICE_STEP > 19 ? 19 : now + FOCUS_NICE_STEP;
    struct focus_nice *r = add_record(u);
    if (r)
        *r = (struct focus_nice){tid, tgid, t.start, (signed char)now, (signed char)set, (signed char)t.policy};
}

static int saved_path(const struct focus_unit *u, char *out, size_t size) {
    if (!focus_run_dir[0]) return -1;
    return (size_t)snprintf(out, size, "%s/%s", focus_run_dir, u->name) < size ? 0 : -1;
}

/* One small file for each hidden app, a line for each thread. */
static void save(const struct focus_unit *u) {
    char path[400];
    if (saved_path(u, path, sizeof path) < 0) return;
    mkdir(focus_run_dir, 0700);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "w");
    if (!f) {
        if (fd >= 0) close(fd);
        return;
    }
    for (size_t i = 0; i < u->n_nice; i++) {
        const struct focus_nice *r = &u->nice[i];
        fprintf(f, "%d %d %llu %d %d %d\n", (int)r->tid, (int)r->tgid, (unsigned long long)r->start, r->was, r->set,
                r->policy);
    }
    fclose(f);
}

void focus_lower(struct focus_unit *u, uid_t uid) {
    u->n_nice = 0;
    each_thread(u, uid, plan_one, NULL);
    /* Saved first: a crash from here on leaves nothing lowered unnoted. */
    save(u);
    for (size_t i = 0; i < u->n_nice; i++) {
        struct focus_nice *r = &u->nice[i];
        if (r->set != r->was && focus_set_nice(r->tid, r->set) < 0) r->set = r->was;
    }
}

static const struct focus_nice *record_of(const struct focus_unit *u, pid_t tid, uint64_t start) {
    for (size_t i = 0; i < u->n_nice; i++)
        if (u->nice[i].tid == tid && u->nice[i].start == start) return &u->nice[i];
    return NULL;
}

/* The lowered thread, of process @tgid or (0) of any, that something at
 * priority @now can have taken it from; the lowest of several. */
static const struct focus_nice *lowered_to(const struct focus_unit *u, pid_t tgid, int now, int policy) {
    const struct focus_nice *found = NULL;
    for (size_t i = 0; i < u->n_nice; i++) {
        const struct focus_nice *r = &u->nice[i];
        if (r->set != now || r->set == r->was || (tgid && r->tgid != tgid)) continue;
        /* ananicy gives compilers and the like a low priority of their own,
         * and always a batch or idle policy with it. */
        if (policy >= 0 && r->policy != policy) continue;
        if (!found || r->was > found->was) found = r;
    }
    return found;
}

/* Where a thread born while the app was hidden has its priority from: its
 * process, or the nearest one above it that was there before. */
static const struct focus_nice *origin_of(const struct focus_unit *u, pid_t pid, int now, int policy) {
    struct task t;
    for (int up = 0; up < 32 && pid > 1; up++, pid = t.ppid) {
        if (read_task(pid, &t) < 0) break;
        if (record_of(u, pid, t.start)) return lowered_to(u, pid, now, policy);
    }
    /* Whatever started it has ended: something of this app did. */
    return lowered_to(u, 0, now, policy);
}

static void raise_one(struct focus_unit *u, pid_t tgid, pid_t tid, int *done) {
    struct task t;
    int now = focus_get_nice(tid);
    /* Not what anything here was set to: nothing to put back, or changed
     * since on purpose. */
    if (errno || !lowered_to(u, 0, now, -1) || read_task(tid, &t) < 0) return;
    const struct focus_nice *r = record_of(u, tid, t.start);
    if (r && (r->set != now || r->set == r->was)) return;
    bool born = !r;
    if (born) r = origin_of(u, tgid, now, t.policy);
    if (!r) return;
    int was = r->was;
    if (focus_set_nice(tid, was) == 0) {
        ++*done;
        /* Noted as lowered too, so a later pass leaves it where it is now. */
        struct focus_nice *n = born ? add_record(u) : NULL;
        if (n) *n = (struct focus_nice){tid, tgid, t.start, (signed char)was, (signed char)now, (signed char)t.policy};
    } else if (errno == EACCES || errno == EPERM) {
        fprintf(stderr, "%s: priority not put back: no CAP_SYS_NICE\n", u->name);
    }
}

void focus_restore(struct focus_unit *u, uid_t uid) {
    /* Again while something was put back: a program started meanwhile, by
     * one still lowered, is low as well. */
    for (int pass = 0, done = 1; pass < 3 && done; pass++) {
        done = 0;
        each_thread(u, uid, raise_one, &done);
    }
    u->n_nice = 0;
    char path[400];
    if (saved_path(u, path, sizeof path) == 0) unlink(path);
}

void focus_load(struct focus_set *set, uid_t uid) {
    DIR *d = focus_run_dir[0] ? opendir(focus_run_dir) : NULL;
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t len = strlen(e->d_name);
        if (e->d_name[0] == '.' || !is_unit(e->d_name, len) || focus_find(set, e->d_name)) continue;
        int fd = openat(dirfd(d), e->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        FILE *f = fd < 0 ? NULL : fdopen(fd, "r");
        if (!f) {
            if (fd >= 0) close(fd);
            continue;
        }
        char cgroup[512];
        size_t n = (size_t)app_slice_of(uid, cgroup, sizeof cgroup);
        bool fits = (size_t)snprintf(cgroup + n, sizeof cgroup - n, "%s", e->d_name) < sizeof cgroup - n;
        struct focus_unit *u = fits ? add_unit(set, e->d_name, cgroup) : NULL;
        int tid, tgid, was, to, policy;
        unsigned long long start;
        while (u && fscanf(f, "%d %d %llu %d %d %d", &tid, &tgid, &start, &was, &to, &policy) == 6) {
            /* The user can write this file, and tachi-focusd may raise what
             * the user may not: never above normal on its word. */
            if (was < 0) was = 0;
            if (to < was || to > 19 || policy < 0 || policy > 7) continue;
            struct focus_nice *r = add_record(u);
            if (r) *r = (struct focus_nice){tid, tgid, start, (signed char)was, (signed char)to, (signed char)policy};
        }
        fclose(f);
        if (u) u->applied = FOCUS_HIDDEN;
    }
    closedir(d);
}

uint64_t focus_slice_low(uint64_t usage, uint64_t ram, uint64_t sent) {
    uint64_t most = ram / 4, low = usage < most ? usage : most;
    if (sent == UINT64_MAX || sent == 0 || low == most) return low;
    return (low > sent ? low - sent : sent - low) < ram / 64 ? sent : low;
}

int focus_slow_core_share(void) {
    char pattern[256], text[64];
    snprintf(pattern, sizeof pattern, "%s/devices/system/cpu/cpu[0-9]*/cpu_capacity", focus_sys_root);
    glob_t g;
    if (glob(pattern, 0, NULL, &g) != 0) return 100;
    long lo = 0, hi = 0;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        if (read_small(g.gl_pathv[i], text, sizeof text) < 0) continue;
        long c = strtol(text, NULL, 10);
        if (c <= 0) continue;
        if (!lo || c < lo) lo = c;
        if (c > hi) hi = c;
    }
    globfree(&g);
    if (!lo || !hi || lo >= hi) return 100;
    int share = (int)(lo * 100 / hi);
    return share < 1 ? 1 : share;
}

bool focus_on_battery(void) {
    char pattern[256], text[64];
    snprintf(pattern, sizeof pattern, "%s/class/power_supply/*/type", focus_sys_root);
    glob_t g;
    if (glob(pattern, 0, NULL, &g) != 0) return false;
    bool input = false, online = false;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        const char *type = g.gl_pathv[i];
        if (read_small(type, text, sizeof text) < 0 || strncmp(text, "Mains", 5) != 0) continue;
        input = true;
        char path[400];
        snprintf(path, sizeof path, "%.*s/online", (int)(strlen(type) - strlen("/type")), type);
        if (read_small(path, text, sizeof text) >= 0 && text[0] == '1') online = true;
    }
    globfree(&g);
    return input && !online;
}

void focus_free(struct focus_set *set) {
    for (size_t i = 0; i < set->n; i++) free(set->units[i].nice);
    free(set->units);
    set->units = NULL;
    set->n = set->cap = 0;
}
