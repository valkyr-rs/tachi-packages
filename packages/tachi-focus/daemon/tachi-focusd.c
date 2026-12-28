/* SPDX-License-Identifier: MIT */
/*
 * tachi-focusd: macOS-style app priorities for Tachi.
 *
 * KWin's Tachi Focus effect sends the list of apps with windows and where
 * each one is: in front, on screen, or hidden (minimised, or on another
 * desktop or activity). For each app's systemd unit this sets:
 *
 *   in front:  CPU weight 200, its memory protected (memory.low: up to a
 *              quarter of RAM of what it uses), no core cap;
 *   on screen: CPU weight 100 (normal), no protection, no core cap;
 *   hidden:    CPU weight 25, every thread's priority lowered by 10
 *              (nice) and, on battery only, a core cap at the slow cores'
 *              speed (cpu.uclamp.max) so it can live on the efficiency cores.
 *
 * Why both: BORE (the kernel's own scheduler) follows the CPU weight and
 * the core cap; LAVD and the other sched_ext schedulers ignore those but
 * follow each thread's priority. Memory protection works under all of them.
 * Nothing is frozen, so a download or a build on another desktop goes on.
 * On the charger it gets every bit of CPU nobody else wants. On battery the
 * core cap keeps it at the slow cores' speed even when the fast ones are idle:
 * it takes longer and uses less. Sound is untouched: audio threads run at real-time priority, which
 * none of this changes.
 *
 * Apps that lose their last window go back to normal and are forgotten;
 * so does everything when tachi-focusd stops, KWin ends or its effect is
 * switched off. The old priorities of hidden
 * apps are kept in the user's runtime folder too, so one that starts after
 * a crash puts them back. It needs CAP_SYS_NICE (set on the file by the
 * package) only to put lowered priorities back.
 */
#define _GNU_SOURCE
#include "focus-core.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <systemd/sd-bus.h>
#include <systemd/sd-device.h>
#include <systemd/sd-event.h>

#define PATH "/org/tachi/Focus"
#define IFACE "org.tachi.Focus"

static sd_bus *bus;
static struct focus_set apps;
static uid_t me;
static int slow_share = 100;
static bool on_battery;
static uint64_t ram_bytes;
static char kwin[128]; /* KWin's unique bus name, to trust its list only */
static sd_event *loop;
static sd_event_source *retry_timer;
/* app.slice's memory protection as last sent; UINT64_MAX: send it again. */
static uint64_t app_slice_low = UINT64_MAX;
static int app_slice_failures;
static uint64_t next_request, slice_request;

/* Callbacks can outlive a window or a newer focus change. Never keep a
 * pointer into apps.units across a D-Bus call, as the array can move. */
struct property_request {
    uint64_t id;
    char name[256];
};

/* Retry active changes five times. Keep pending cleanup until systemd
 * acknowledges it or confirms the unit is gone. */
#define RETRY_USEC (2 * 1000 * 1000)
#define MAX_FAILURES 5
static void arm_retry(void);

/* When the front app's size is looked at again, see watch_growth(). */
#define GROWTH_MIN_USEC (15 * 1000 * 1000)
#define GROWTH_MAX_USEC (8 * 60 * 1000 * 1000)
static sd_event_source *growth_timer;
static uint64_t growth_delay;
static char growing[256]; /* the unit it is about */
static void watch_growth(const struct focus_unit *front, bool more);

static int write_text(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, text, strlen(text));
    int r = n < 0 ? -errno : 0;
    close(fd);
    return r;
}

static uint64_t read_u64(const char *path) {
    char buf[64] = "";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return strtoull(buf, NULL, 10);
}

static void cg_path(const struct focus_unit *u, const char *file, char *out, size_t size) {
    snprintf(out, size, "%s%s/%s", focus_cgroup_root, u->cgroup, file);
}

/* The core cap, only on battery: with a charger in, a hidden app may use the
 * fast cores when nobody else does. The file exists once systemd has the cpu controller on for
 * the unit, which setting its CPU weight does. */
static void set_core_cap(const struct focus_unit *u, int state) {
    if (slow_share >= 100) return; /* all cores alike: nothing to steer */
    char path[700], value[16];
    cg_path(u, "cpu.uclamp.max", path, sizeof path);
    if (state == FOCUS_HIDDEN && on_battery)
        snprintf(value, sizeof value, "%d", slow_share);
    else
        snprintf(value, sizeof value, "max");
    int r = write_text(path, value);
    if (r < 0 && r != -ENOENT) fprintf(stderr, "%s: core cap not set: %s\n", u->name, strerror(-r));
}

static void retry_unit(struct focus_unit *u) {
    if (u->failures < MAX_FAILURES || u->state == FOCUS_GONE) {
        if (u->failures <= MAX_FAILURES) u->failures++;
        u->retry = true;
        arm_retry();
    }
}

static int after_properties(sd_bus_message *reply, void *data, sd_bus_error *err) {
    (void)err;
    struct property_request *req = data;
    bool slice = strcmp(req->name, "app.slice") == 0;
    struct focus_unit *u = slice ? NULL : focus_find(&apps, req->name);
    if (slice ? req->id != slice_request : !u || req->id != u->request) goto out;

    if (sd_bus_message_is_method_error(reply, NULL)) {
        const sd_bus_error *e = sd_bus_message_get_error(reply);
        if (sd_bus_error_has_name(e, "org.freedesktop.systemd1.NoSuchUnit")) {
            if (u && u->state == FOCUS_GONE) focus_forget(&apps, (size_t)(u - apps.units));
            goto out;
        }
        if (!u || u->failures < MAX_FAILURES)
            fprintf(stderr, "%s: %s\n", req->name, e && e->message ? e->message : "properties not set");
        if (slice) {
            if (++app_slice_failures <= MAX_FAILURES) {
                app_slice_low = UINT64_MAX;
                arm_retry();
            }
        } else {
            retry_unit(u);
        }
    } else if (slice) {
        app_slice_failures = 0;
    } else {
        u->failures = 0;
        set_core_cap(u, u->applied);
        if (u->state == FOCUS_GONE) focus_forget(&apps, (size_t)(u - apps.units));
    }
out:
    free(req);
    return 0;
}

/* CPU weight and memory protection, through the user's systemd (runtime
 * only: they end with the unit). UINT64_MAX puts the weight back to the
 * default; 0 leaves it out (for app.slice). */
static int set_properties(const char *unit, uint64_t weight, uint64_t low, bool wait, uint64_t *latest) {
    *latest = ++next_request;
    sd_bus_message *m = NULL;
    int r = sd_bus_message_new_method_call(bus, &m, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                                           "org.freedesktop.systemd1.Manager", "SetUnitProperties");
    if (r >= 0) r = sd_bus_message_append(m, "sb", unit, 1);
    if (r >= 0 && weight)
        r = sd_bus_message_append(m, "a(sv)", 2, "CPUWeight", "t", weight, "MemoryLow", "t", low);
    else if (r >= 0)
        r = sd_bus_message_append(m, "a(sv)", 1, "MemoryLow", "t", low);
    if (r < 0) {
        sd_bus_message_unref(m);
        return r;
    }
    if (wait) {
        sd_bus_error e = SD_BUS_ERROR_NULL;
        r = sd_bus_call(bus, m, 2 * 1000 * 1000, &e, NULL);
        sd_bus_error_free(&e);
    } else {
        struct property_request *req = malloc(sizeof(*req));
        r = -ENOMEM;
        if (req) {
            req->id = *latest;
            snprintf(req->name, sizeof req->name, "%s", unit);
            r = sd_bus_call_async(bus, NULL, m, after_properties, req, 5 * 1000 * 1000);
            if (r < 0) free(req);
        }
    }
    sd_bus_message_unref(m);
    return r;
}

/* The CPU weight and memory protection for what @u is now. Scx-tachi, Tachi's
 * scheduler, reads the weights 200 and 25 on an app's unit as in front and
 * hidden. */
static void send_properties(struct focus_unit *u, bool wait) {
    int want = u->applied;
    uint64_t weight = want == FOCUS_FRONT ? 200 : want == FOCUS_HIDDEN ? 25 : 100;
    /* A fixed amount does: the kernel protects no more than the app uses,
     * so what it doesn't use yet is not taken from anyone. */
    uint64_t low = want == FOCUS_FRONT ? ram_bytes / 4 : 0;
    if (u->state == FOCUS_GONE) weight = UINT64_MAX; /* back to systemd's default */
    u->retry = false;
    if (set_properties(u->name, weight, low, wait, &u->request) < 0 && !wait)
        retry_unit(u);
}

static void apply(struct focus_unit *u, bool wait) {
    /* GONE resets the systemd override even if the last state was SHOWN. */
    int want = u->state;
    if (!wait && want == u->applied) return;
    if (u->applied == FOCUS_HIDDEN) focus_restore(u, me);
    u->applied = want;
    u->failures = 0;
    send_properties(u, wait);
    set_core_cap(u, want); /* now if the file exists; again once systemd answers */
    if (want == FOCUS_HIDDEN) focus_lower(u, me);
}

/* Memory protection only reaches an app if every group above it has as
 * much: Tachi gives user.slice a share (see tachi-focus's drop-ins), and
 * the user's app.slice gets the front app's. This one follows the app's
 * real size: whatever app.slice has beyond that, the kernel would hand to
 * the hidden apps and take from the desktop itself. */
static void protect_app_slice(bool wait) {
    uint64_t low = 0;
    const struct focus_unit *front = NULL;
    for (size_t i = 0; i < apps.n; i++)
        if (apps.units[i].applied == FOCUS_FRONT && apps.units[i].state != FOCUS_GONE) front = &apps.units[i];
    if (front) {
        char path[700];
        cg_path(front, "memory.current", path, sizeof path);
        low = focus_slice_low(read_u64(path), ram_bytes, app_slice_low);
    }
    if (!wait) watch_growth(front, low < ram_bytes / 4);
    if (!wait && low == app_slice_low) return;
    app_slice_low = low;
    if (set_properties("app.slice", 0, low, wait, &slice_request) < 0 && !wait && ++app_slice_failures <= MAX_FAILURES) {
        app_slice_low = UINT64_MAX;
        arm_retry();
    }
}

static int on_growth(sd_event_source *s, uint64_t usec, void *data) {
    (void)s;
    (void)usec;
    (void)data;
    growth_delay = growth_delay * 2 < GROWTH_MAX_USEC ? growth_delay * 2 : GROWTH_MAX_USEC;
    protect_app_slice(false);
    return 0;
}

/* Nothing tells when an app grows, so the one in front is looked at again
 * after 15 seconds, then after ever longer (a game grows while it loads).
 * Not at all once it has all it can get, or with no app in front. */
static void watch_growth(const struct focus_unit *front, bool more) {
    if (!front || !more) {
        growing[0] = 0;
        if (growth_timer) sd_event_source_set_enabled(growth_timer, SD_EVENT_OFF);
        return;
    }
    if (strcmp(growing, front->name) != 0) {
        snprintf(growing, sizeof growing, "%s", front->name);
        growth_delay = GROWTH_MIN_USEC;
    } else {
        int on = SD_EVENT_OFF;
        if (growth_timer && sd_event_source_get_enabled(growth_timer, &on) >= 0 && on != SD_EVENT_OFF) return;
    }
    if (growth_timer) {
        sd_event_source_set_time_relative(growth_timer, growth_delay);
        sd_event_source_set_enabled(growth_timer, SD_EVENT_ONESHOT);
    } else if (sd_event_add_time_relative(loop, &growth_timer, CLOCK_MONOTONIC, growth_delay, GROWTH_MIN_USEC / 2,
                                          on_growth, NULL) < 0) {
        growth_timer = NULL;
    }
}

static int on_retry(sd_event_source *s, uint64_t usec, void *data) {
    (void)s;
    (void)usec;
    (void)data;
    for (size_t i = 0; i < apps.n; i++)
        if (apps.units[i].retry) send_properties(&apps.units[i], false);
    protect_app_slice(false);
    return 0;
}

static void arm_retry(void) {
    if (!loop) return;
    uint64_t delay = 30 * 1000 * 1000;
    if (app_slice_low == UINT64_MAX) delay = RETRY_USEC;
    for (size_t i = 0; i < apps.n; i++)
        if (apps.units[i].retry && apps.units[i].failures <= MAX_FAILURES) delay = RETRY_USEC;
    if (retry_timer) {
        int on = SD_EVENT_OFF;
        uint64_t now, due;
        if (sd_event_source_get_enabled(retry_timer, &on) >= 0 && on != SD_EVENT_OFF &&
            sd_event_now(loop, CLOCK_MONOTONIC, &now) >= 0 &&
            sd_event_source_get_time(retry_timer, &due) >= 0 && due <= now + delay) return;
        sd_event_source_set_time_relative(retry_timer, delay);
        sd_event_source_set_enabled(retry_timer, SD_EVENT_ONESHOT);
        return;
    }
    if (sd_event_add_time_relative(loop, &retry_timer, CLOCK_MONOTONIC, delay, 0, on_retry, NULL) < 0)
        retry_timer = NULL;
}

static void apply_all(void) {
    /* The asynchronous reply owns removal, including retry on failure. */
    for (size_t i = 0; i < apps.n; i++) apply(&apps.units[i], false);
    protect_app_slice(false);
}

static void find_kwin(void) {
    sd_bus_error e = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    const char *owner = NULL;
    kwin[0] = 0;
    if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                           "GetNameOwner", &e, &reply, "s", "org.kde.KWin") >= 0 &&
        sd_bus_message_read(reply, "s", &owner) >= 0)
        snprintf(kwin, sizeof kwin, "%s", owner);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&e);
}

/* KWin came, went or restarted. Without it nobody says which app is where: all
 * go back to normal. A new one's effect sends the whole list by itself. */
static int on_kwin(sd_bus_message *m, void *data, sd_bus_error *err) {
    (void)data;
    (void)err;
    const char *name, *before, *now;
    if (sd_bus_message_read(m, "sss", &name, &before, &now) < 0 || strcmp(name, "org.kde.KWin") != 0) return 0;
    snprintf(kwin, sizeof kwin, "%s", now);
    if (!*now && focus_read(&apps, (const uint8_t *)"", 0, me) >= 0) apply_all();
    return 0;
}

/* The charger went in or out: the hidden apps' core cap follows. */
static int on_power(sd_device_monitor *monitor, sd_device *device, void *data) {
    (void)monitor;
    (void)device;
    (void)data;
    bool now = focus_on_battery();
    if (now == on_battery) return 0;
    on_battery = now;
    for (size_t i = 0; i < apps.n; i++)
        if (apps.units[i].applied == FOCUS_HIDDEN) set_core_cap(&apps.units[i], FOCUS_HIDDEN);
    return 0;
}

static int on_states(sd_bus_message *m, void *data, sd_bus_error *err) {
    (void)data;
    (void)err;
    const char *sender = sd_bus_message_get_sender(m);
    if (!sender) return 0;
    if (strcmp(sender, kwin) != 0) {
        find_kwin(); /* KWin may have restarted */
        if (strcmp(sender, kwin) != 0) return 0;
    }
    const void *records;
    size_t size;
    if (sd_bus_message_read_array(m, 'y', &records, &size) < 0) return 0;
    if (focus_read(&apps, records, size, me) < 0) return 0;
    apply_all();
    return 0;
}

static void put_all_back(void) {
    for (size_t i = 0; i < apps.n; i++) {
        apps.units[i].state = FOCUS_GONE;
        apply(&apps.units[i], true);
    }
    focus_free(&apps);
    protect_app_slice(true);
}

static int on_stop(sd_event_source *s, const struct signalfd_siginfo *si, void *data) {
    (void)si;
    (void)data;
    put_all_back();
    return sd_event_exit(sd_event_source_get_event(s), 0);
}

/* The user's own bus, at its fixed place. sd_bus_default_user() would read
 * the place from the environment, which is ignored for a program with a
 * file capability (it runs in secure mode), so it could never connect. */
static int open_user_bus(sd_bus **out) {
    char address[64];
    snprintf(address, sizeof address, "unix:path=/run/user/%u/bus", (unsigned)me);
    sd_bus *b = NULL;
    int r = sd_bus_new(&b);
    if (r >= 0) r = sd_bus_set_address(b, address);
    if (r >= 0) r = sd_bus_set_bus_client(b, 1);
    if (r >= 0) r = sd_bus_start(b);
    if (r < 0) {
        sd_bus_unref(b);
        return r;
    }
    *out = b;
    return 0;
}

int main(void) {
    me = getuid();
    slow_share = focus_slow_core_share();
    long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    ram_bytes = pages > 0 && page > 0 ? (uint64_t)pages * (uint64_t)page : 0;

    sigset_t stop;
    sigemptyset(&stop);
    sigaddset(&stop, SIGTERM);
    sigaddset(&stop, SIGINT);
    sigprocmask(SIG_BLOCK, &stop, NULL);

    sd_event *ev = NULL;
    int r = sd_event_default(&ev);
    if (r >= 0) r = open_user_bus(&bus);
    if (r >= 0) r = sd_bus_attach_event(bus, ev, SD_EVENT_PRIORITY_NORMAL);
    if (r >= 0) r = sd_event_add_signal(ev, NULL, SIGTERM, on_stop, NULL);
    if (r >= 0) r = sd_event_add_signal(ev, NULL, SIGINT, on_stop, NULL);
    if (r >= 0) r = sd_bus_match_signal(bus, NULL, NULL, PATH, IFACE, "States", on_states, NULL);
    if (r >= 0)
        r = sd_bus_add_match(bus, NULL,
                             "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
                             "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.kde.KWin'",
                             on_kwin, NULL);
    loop = ev;
    if (r < 0) {
        fprintf(stderr, "tachi-focusd: cannot start: %s\n", strerror(-r));
        return 1;
    }
    find_kwin();
    on_battery = focus_on_battery();
    sd_device_monitor *power = NULL;
    if (slow_share < 100) {
        r = sd_device_monitor_new(&power);
        if (r >= 0) r = sd_device_monitor_filter_add_match_subsystem_devtype(power, "power_supply", NULL);
        if (r >= 0) r = sd_device_monitor_attach_event(power, ev);
        if (r >= 0) r = sd_device_monitor_start(power, on_power, NULL);
        if (r < 0) fprintf(stderr, "tachi-focusd: charger changes not seen: %s\n", strerror(-r));
    }
    /* The program has a capability, so it goes by the user, not by
     * XDG_RUNTIME_DIR (see open_user_bus). Apps left lowered by a crash go
     * back to normal here; the list from KWin then sorts them again. */
    snprintf(focus_run_dir, sizeof focus_run_dir, "/run/user/%u/tachi-focus", (unsigned)me);
    focus_load(&apps, me);
    apply_all();
    /* KWin's effect answers with the whole list. */
    sd_bus_emit_signal(bus, PATH, IFACE, "Hello", "");
    fprintf(stderr, "tachi-focusd: running; slow cores at %d%% of the fast ones\n", slow_share);
    r = sd_event_loop(ev);
    sd_device_monitor_unref(power);
    sd_bus_flush_close_unref(bus);
    sd_event_unref(ev);
    return r < 0 ? 1 : 0;
}
