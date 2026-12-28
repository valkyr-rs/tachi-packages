/* SPDX-License-Identifier: GPL-2.0 */
/*
 * scx_tachi: the loader of Tachi's scheduler, in C.
 *
 * It does what scx_bpfland's Rust loader does for the scheduling code:
 * reads the CPU topology from sysfs, fills in the settings and the core
 * groups, ranks the cores (by the kernel's packing priority, else by
 * cpu_capacity), attaches the scheduler, then waits. It passes on what the
 * scheduling code reports on its BPF streams, and stops at once on an error
 * the kernel reports there. On a stop signal it detaches; if the kernel
 * asks for a restart (a CPU going on or offline) it loads again.
 * Power-supply events and changes to tachi-lavd-profile's game marker
 * update the placement policy independently of statistics. It exits
 * with 1 when the kernel ended the scheduler for an error, so that systemd
 * and scx_loader see the failure.
 *
 * Copyright (c) 2026 The Tachi project. Based on scx_bpfland's loader,
 * Copyright (c) Andrea Righi <andrea.righi@linux.dev>.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <bpf/btf.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <libudev.h>
#include <poll.h>
#include <sys/inotify.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>

#include "intf.h"
/* The allocator's state is part of the scheduler's globals; its header
 * takes this helper from the BPF side. */
#ifndef div_round_up
#define div_round_up(n, d) (((n) + (d) - 1) / (d))
#endif
#include <lib/sdt_alloc.h>
#include "scx_tachi.skel.h"

/* The BPF code is built for one page size (the Makefile's PAGE_SIZE). */
#ifndef PAGE_SIZE
#error "build with -DPAGE_SIZE=<the kernel's page size>"
#endif

#define QUEUED_BITS (QUEUED_WORDS * 64)
/* Apple's cache lines are 128 bytes: each LLC's queued bits begin on one. */
#define LINE_BITS (128 * 8)
#define MAX_TIERS 8
#define CAPACITY_TOLERANCE_PCT 5

/* The kernel's exit kinds (enum scx_exit_kind) that are not failures. */
#define EXIT_UNREG_KERN 66
#define EXIT_PARENT 68
#define EXIT_PARENT_KILL 69

/* The BPF streams (enum bpf_stream_id). */
#define STREAM_STDOUT 1
#define STREAM_STDERR 2

/* tachi-lavd-profile keeps this file while a game runs. */
#define POWER_SUPPLY "/sys/class/power_supply"
#define THERMAL "/sys/class/thermal"
#define GAME_RUNNING "/run/tachi-game/running"

static struct {
	u64 slice_us, lag_bound_us, min_granularity_us, vtime_borrowing_us, rotate_us;
	bool no_asym_packing, no_preempt, no_eligibility, no_vlag, no_vtime_borrowing;
	bool no_focus, powersave, verbose, print_topology;
	bool fixed_slice, fixed_granularity, fixed_credit;
	u64 test_tiers, exit_dump_len;
	double stats;
	const char *sysfs, *power_supply, *game_file, *thermal;
} opt = {
	.slice_us = 1600,
	.lag_bound_us = 10000,
	.min_granularity_us = 100,
	.vtime_borrowing_us = 20000,
	.sysfs = "/sys/devices/system/cpu",
	.power_supply = POWER_SUPPLY,
	.game_file = GAME_RUNNING,
	.thermal = THERMAL,
};

static volatile sig_atomic_t stopping;

static void on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

/* ---- sysfs ---------------------------------------------------------- */

static bool read_line(const char *path, char *buf, size_t size)
{
	FILE *f = fopen(path, "re");
	bool ok;

	if (!f)
		return false;
	ok = fgets(buf, (int)size, f) != NULL;
	fclose(f);
	if (ok)
		buf[strcspn(buf, "\n")] = 0;
	return ok;
}

static bool read_cpu_file(const char *file, char *buf, size_t size)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/%s", opt.sysfs, file);
	return read_line(path, buf, size);
}

/*
 * Reads a list such as "0-3,8": sets the CPUs below MAX_CPUS in @set (if
 * given) and returns the highest CPU named, whatever its size, or -1 for a
 * list that is empty or not a CPU list.
 */
static long parse_cpulist(const char *list, bool *set)
{
	long max = -1;
	const char *s = list;

	while (*s) {
		char *end;
		long a, b;

		errno = 0;
		a = strtol(s, &end, 10);
		if (end == s || errno || a < 0)
			return -1;
		b = a;
		if (*end == '-') {
			s = end + 1;
			b = strtol(s, &end, 10);
			if (end == s || errno || b < a)
				return -1;
		}
		if (b > max)
			max = b;
		if (set)
			for (long c = a; c <= b && c < MAX_CPUS; c++)
				set[c] = true;
		if (*end == ',')
			s = end + 1;
		else if (*end)
			return -1;
		else
			s = end;
	}
	return max;
}

/* ---- topology --------------------------------------------------------- */

struct domains {
	s32 of_cpu[MAX_CPUS];
	u32 base[MAX_CPUS];
	u32 len[MAX_CPUS];
	u16 cpus[MAX_CPUS];
	u32 nr;
};

static struct topo {
	u32 nr_cpu_ids;
	bool online[MAX_CPUS];
	u32 nr_online;
	bool smt;
	char llc_key[MAX_CPUS][128];
	char core_key[MAX_CPUS][128];
	u32 node[MAX_CPUS];
	long capacity[MAX_CPUS], min_capacity, max_capacity;
	struct domains llcs, nodes, cores;
} T;

/* The CPUs sharing @cpu's last-level cache, as the kernel lists them. */
static void llc_key_of(int cpu, char *out, size_t size)
{
	char file[64], buf[128];
	int best = -1;

	snprintf(out, size, "all");
	for (int i = 0; i < 16; i++) {
		int level;

		snprintf(file, sizeof(file), "cpu%d/cache/index%d/level", cpu, i);
		if (!read_cpu_file(file, buf, sizeof(buf)))
			continue;
		level = atoi(buf);
		if (level < best)
			continue;
		snprintf(file, sizeof(file), "cpu%d/cache/index%d/shared_cpu_list", cpu, i);
		if (!read_cpu_file(file, buf, sizeof(buf)))
			continue;
		best = level;
		snprintf(out, size, "%s", buf);
	}
}

static u32 node_of_cpu(int cpu)
{
	char path[PATH_MAX];
	struct dirent *e;
	DIR *d;
	u32 node = 0;

	snprintf(path, sizeof(path), "%s/cpu%d", opt.sysfs, cpu);
	d = opendir(path);
	if (!d)
		return 0;
	while ((e = readdir(d))) {
		if (!strncmp(e->d_name, "node", 4) && isdigit((unsigned char)e->d_name[4])) {
			node = (u32)atoi(e->d_name + 4);
			break;
		}
	}
	closedir(d);
	return node;
}

/* Groups the online CPUs by @key: domain ids in order of first CPU. */
static void group(struct domains *dom, const char *(*key)(int cpu))
{
	u32 pos = 0;

	memset(dom, 0, sizeof(*dom));
	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++) {
		u32 d;
		bool seen = false;

		if (!T.online[cpu])
			continue;
		/* Already placed with an earlier CPU of its group? */
		for (int prev = 0; prev < cpu; prev++) {
			if (T.online[prev] && !strcmp(key(prev), key(cpu))) {
				seen = true;
				break;
			}
		}
		if (seen)
			continue;
		d = dom->nr++;
		dom->base[d] = pos;
		for (int c = cpu; c < (int)T.nr_cpu_ids; c++) {
			if (!T.online[c] || strcmp(key(c), key(cpu)))
				continue;
			dom->of_cpu[c] = (s32)d;
			dom->cpus[pos++] = (u16)c;
			dom->len[d]++;
		}
	}
}

static const char *key_llc(int cpu) { return T.llc_key[cpu]; }
static const char *key_core(int cpu) { return T.core_key[cpu]; }
static char node_keys[MAX_CPUS][16];
static const char *key_node(int cpu) { return node_keys[cpu]; }

static int read_topology(void)
{
	char buf[4096], file[64];
	long max;

	memset(&T, 0, sizeof(T));
	T.min_capacity = LONG_MAX;
	if (!read_cpu_file("possible", buf, sizeof(buf)) || (max = parse_cpulist(buf, NULL)) < 0)
		return -1;
	if (max + 1 > MAX_CPUS) {
		fprintf(stderr, "scx_tachi: %ld CPUs, at most %d are supported\n", max + 1, MAX_CPUS);
		return -1;
	}
	T.nr_cpu_ids = (u32)max + 1;
	if (!read_cpu_file("online", buf, sizeof(buf)) || parse_cpulist(buf, T.online) < 0)
		return -1;
	for (u32 cpu = T.nr_cpu_ids; cpu < MAX_CPUS; cpu++)
		T.online[cpu] = false;
	T.smt = read_cpu_file("smt/active", buf, sizeof(buf)) && atoi(buf) == 1;

	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++) {
		if (!T.online[cpu])
			continue;
		T.nr_online++;
		llc_key_of(cpu, T.llc_key[cpu], sizeof(T.llc_key[cpu]));
		snprintf(file, sizeof(file), "cpu%d/topology/thread_siblings_list", cpu);
		if (!read_cpu_file(file, T.core_key[cpu], sizeof(T.core_key[cpu])))
			snprintf(T.core_key[cpu], sizeof(T.core_key[cpu]), "%d", cpu);
		T.node[cpu] = node_of_cpu(cpu);
		snprintf(node_keys[cpu], sizeof(node_keys[cpu]), "%u", T.node[cpu]);
		snprintf(file, sizeof(file), "cpu%d/cpu_capacity", cpu);
		T.capacity[cpu] = read_cpu_file(file, buf, sizeof(buf)) ? atol(buf) : 0;
		T.min_capacity = MIN(T.min_capacity, T.capacity[cpu]);
		T.max_capacity = MAX(T.max_capacity, T.capacity[cpu]);
	}
	if (!T.nr_online)
		return -1;
	group(&T.llcs, key_llc);
	group(&T.nodes, key_node);
	group(&T.cores, key_core);
	return 0;
}

/* Where each CPU's bit sits in the queued mask: an LLC's bits together. */
static void queued_bits(u32 *bits)
{
	u32 lines = 0, line = 0;

	for (u32 i = 0; i < T.nr_cpu_ids; i++)
		bits[i] = i;
	for (u32 d = 0; d < T.llcs.nr; d++)
		lines += (T.llcs.len[d] + LINE_BITS - 1) / LINE_BITS;
	if (lines * LINE_BITS > QUEUED_BITS)
		return;
	for (u32 d = 0; d < T.llcs.nr; d++) {
		for (u32 pos = 0; pos < T.llcs.len[d]; pos++)
			bits[T.llcs.cpus[T.llcs.base[d] + pos]] = line * LINE_BITS + pos;
		line += (T.llcs.len[d] + LINE_BITS - 1) / LINE_BITS;
	}
}

/* ---- power and games -------------------------------------------------- */

/* On battery: a battery present, and no mains supply online. */
static bool on_battery(void)
{
	char path[PATH_MAX], buf[32];
	bool battery = false, mains = false;
	struct dirent *e;
	DIR *d = opendir(opt.power_supply);

	if (!d)
		return false;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s/type", opt.power_supply, e->d_name);
		if (!read_line(path, buf, sizeof(buf)))
			continue;
		if (!strcmp(buf, "Battery")) {
			/* Ignore batteries belonging to mice, keyboards and controllers. */
			snprintf(path, sizeof(path), "%s/%s/scope", opt.power_supply, e->d_name);
			if (read_line(path, buf, sizeof(buf)) && !strcmp(buf, "Device"))
				continue;
			snprintf(path, sizeof(path), "%s/%s/present", opt.power_supply, e->d_name);
			battery |= !read_line(path, buf, sizeof(buf)) || atoi(buf) == 1;
		} else if (!strcmp(buf, "Mains") || !strncmp(buf, "USB", 3)) {
			snprintf(path, sizeof(path), "%s/%s/online", opt.power_supply, e->d_name);
			mains |= read_line(path, buf, sizeof(buf)) && atoi(buf) == 1;
		}
	}
	closedir(d);
	return battery && !mains;
}

static bool game_running(void)
{
	return access(opt.game_file, F_OK) == 0;
}

/* ---- core ranking ----------------------------------------------------- */

static int cmp_desc_long(const void *a, const void *b)
{
	long x = *(const long *)a, y = *(const long *)b;

	return (x < y) - (x > y);
}

/* Ranks by the kernel's packing priority, where every CPU has one and they differ. */
static bool packing_tiers(struct scx_tachi *skel, u32 *tier)
{
	int fd = bpf_program__fd(skel->progs.bpfland_cpu_priority);
	long prio[MAX_CPUS], levels[MAX_CPUS];
	u32 n = 0, nl = 0;
	bool distinct = false;

	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++) {
		struct cpu_priority_args args = { .cpu = (u64)cpu };
		LIBBPF_OPTS(bpf_test_run_opts, o, .ctx_in = &args, .ctx_size_in = sizeof(args));

		if (!T.online[cpu])
			continue;
		if (bpf_prog_test_run_opts(fd, &o) || o.retval)
			return false;
		if (!args.asym_packing)
			return false;
		prio[cpu] = args.priority;
		if (n && prio[cpu] != levels[0])
			distinct = true;
		levels[n++] = prio[cpu];
	}
	if (!distinct)
		return false;
	qsort(levels, n, sizeof(levels[0]), cmp_desc_long);
	for (u32 i = 0; i < n; i++)
		if (!nl || levels[nl - 1] != levels[i])
			levels[nl++] = levels[i];
	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++) {
		if (!T.online[cpu])
			continue;
		for (u32 l = 0; l < nl; l++)
			if (levels[l] == prio[cpu])
				tier[cpu] = l < MAX_TIERS ? l : MAX_TIERS - 1;
	}
	return true;
}

/* Ranks by cpu_capacity: a new tier below 95% of the last tier's top. */
static bool capacity_tiers(u32 *tier)
{
	long caps[MAX_CPUS];
	u32 n = 0, t = 0;
	long anchor;

	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++) {
		if (!T.online[cpu])
			continue;
		if (T.capacity[cpu] <= 0)
			return false;
		caps[n++] = T.capacity[cpu];
	}
	if (!n)
		return false;
	qsort(caps, n, sizeof(caps[0]), cmp_desc_long);
	/* The tier of each distinct capacity, walking down from the top. */
	anchor = caps[0];
	for (u32 i = 0; i < n; i++) {
		if (caps[i] * 100 < anchor * (100 - CAPACITY_TOLERANCE_PCT)) {
			t = t + 1 < MAX_TIERS ? t + 1 : MAX_TIERS - 1;
			anchor = caps[i];
		}
		for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++)
			if (T.online[cpu] && T.capacity[cpu] == caps[i])
				tier[cpu] = t;
	}
	return t > 0;
}

/* @cpu's capacity against the fastest CPU's, 1024 for it; 1024 when unknown. */
static u32 capacity_of(int cpu)
{
	long max = T.max_capacity;

	if (max <= 0 || T.capacity[cpu] <= 0)
		return 1024;
	return (u32)MAX(1L, T.capacity[cpu] * 1024 / max);
}

/* The ranking the scheduler gets, fastest 0 (slowest 0 in power saving). */
struct ranking {
	u32 tier[MAX_CPUS];
	u32 nr;
	const char *source; /* NULL: all alike, not ranked */
};

/* @skel NULL: no packing priority (--print-topology). */
static void rank(struct scx_tachi *skel, struct ranking *rk)
{
	u32 tier[MAX_CPUS] = { 0 }, used[MAX_TIERS] = { 0 }, map[MAX_TIERS] = { 0 };

	memset(rk, 0, sizeof(*rk));
	if (opt.test_tiers > 1) {
		/* Tests on a machine whose cores all match: pretend they don't. */
		u32 k = 0;

		for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++)
			if (T.online[cpu])
				tier[cpu] = (u32)((k++ * opt.test_tiers) / T.nr_online);
		rk->source = "test split";
	} else if (skel && packing_tiers(skel, tier)) {
		rk->source = "packing priority";
	} else if (capacity_tiers(tier)) {
		rk->source = "capacity";
	}

	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++)
		if (T.online[cpu])
			used[tier[cpu] & (MAX_TIERS - 1)] = 1;
	/* Tiers numbered without gaps. */
	for (u32 t = 0; t < MAX_TIERS; t++)
		if (used[t])
			map[t] = rk->nr++;
	if (rk->nr < 2) {
		rk->nr = 1;
		rk->source = NULL;
	}
	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++) {
		u32 t;

		if (!T.online[cpu] || !rk->source)
			continue;
		t = map[tier[cpu] & (MAX_TIERS - 1)];
		rk->tier[cpu] = opt.powersave ? rk->nr - 1 - t : t;
	}
}

static void apply_ranking(struct scx_tachi *skel, const struct ranking *rk)
{
	skel->bss->cpus_ranked = rk->source != NULL;
	skel->bss->nr_place_tiers = rk->nr;
	for (u32 i = 0; i < T.llcs.nr; i++)
		skel->bss->llc_place_tier[i] = UINT32_MAX;
	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++) {
		u32 llc;

		if (!T.online[cpu])
			continue;
		skel->bss->place_tier[cpu] = rk->tier[cpu];
		/* The fastest rank last when saving power, see rank(). */
		if (rk->source && rk->tier[cpu] == (opt.powersave ? rk->nr - 1 : 0))
			skel->bss->fast_count++;
		llc = (u32)T.llcs.of_cpu[cpu];
		if (rk->tier[cpu] < skel->bss->llc_place_tier[llc])
			skel->bss->llc_place_tier[llc] = rk->tier[cpu];
	}
	if (rk->source)
		fprintf(stderr, "scx_tachi: cores ranked by %s, %u tiers%s\n", rk->source, rk->nr,
			opt.powersave ? ", efficiency first" : "");
	else
		fprintf(stderr, "scx_tachi: cores all alike: no ranking, no focus placement\n");
}

/* For tests: the topology and ranking, as read, one line a CPU. */
static unsigned heat_sensors(void);

static int print_topology(void)
{
	struct ranking rk;

	if (read_topology() < 0) {
		fprintf(stderr, "scx_tachi: cannot read the CPU topology in %s\n", opt.sysfs);
		return 1;
	}
	rank(NULL, &rk);
	printf("cpus %u online %u llcs %u nodes %u cores %u smt %d tiers %u by %s\n", T.nr_cpu_ids,
	       T.nr_online, T.llcs.nr, T.nodes.nr, T.cores.nr, T.smt, rk.nr,
	       rk.source ? rk.source : "none");
	printf("battery %d game %d\n", on_battery(), game_running());
	printf("heat %u\n", heat_sensors());
	for (int cpu = 0; cpu < (int)T.nr_cpu_ids; cpu++)
		if (T.online[cpu])
			printf("cpu %d llc %d core %d node %d tier %u capacity %u\n", cpu,
			       T.llcs.of_cpu[cpu], T.cores.of_cpu[cpu], T.nodes.of_cpu[cpu], rk.tier[cpu],
			       capacity_of(cpu));
	return 0;
}

/* ---- BPF streams -------------------------------------------------------- */

/*
 * What the scheduling code writes with bpf_stream_printk(), and the errors
 * the kernel reports on a program's stderr stream (an arena fault, say),
 * passed on a line at a time. A line the kernel starts with "ERROR: " is
 * fatal, as BPFLand's loader has it; "IGN: " lines are dropped.
 */
struct stream {
	char carry[4096];
	size_t len;
	bool warned;
};

static struct stream *streams; /* two per program: stdout, stderr */
static size_t nr_streams;

static bool stream_line(const char *prog, int id, const char *line)
{
	if (strncmp(line, "IGN: ", 5))
		fprintf(id == STREAM_STDOUT ? stdout : stderr, "BPF %s of prog %s: %s\n",
			id == STREAM_STDOUT ? "stdout" : "stderr", prog, line);
	return id == STREAM_STDERR && !strncmp(line, "ERROR: ", 7);
}

/* Reads every stream; @last flushes partial lines. Returns true on a fatal error. */
static bool read_streams(struct scx_tachi *skel, bool last)
{
	struct bpf_program *prog;
	bool fatal = false;
	size_t k = 0;

	bpf_object__for_each_program(prog, skel->obj) {
		int fd = bpf_program__fd(prog);

		for (int id = STREAM_STDOUT; id <= STREAM_STDERR; id++, k++) {
			struct stream *st;
			char *nl;
			int n;

			if (k >= nr_streams || fd < 0)
				continue;
			st = &streams[k];
			for (;;) {
				n = bpf_prog_stream_read(fd, (u32)id, st->carry + st->len,
							 (u32)(sizeof(st->carry) - 1 - st->len), NULL);
				if (n == -EINTR && !stopping)
					continue;
				if (n < 0 && n != -EAGAIN && n != -EINTR &&
				    !st->warned) {
					fprintf(stderr, "scx_tachi: %s stream %d: %s\n",
						bpf_program__name(prog), id, strerror(-n));
					st->warned = true;
				}
				if (n <= 0)
					break;
				st->warned = false;
				st->len += (size_t)n;
				st->carry[st->len] = 0;
				while ((nl = strchr(st->carry, '\n'))) {
					*nl = 0;
					fatal |= stream_line(bpf_program__name(prog), id, st->carry);
					st->len -= (size_t)(nl + 1 - st->carry);
					memmove(st->carry, nl + 1, st->len + 1);
				}
				/* A line longer than the buffer goes out in pieces. */
				if (st->len == sizeof(st->carry) - 1) {
					fatal |= stream_line(bpf_program__name(prog), id, st->carry);
					st->len = 0;
				}
			}
			if (st->len && (last || (id == STREAM_STDERR && st->len >= 7 &&
					      !memcmp(st->carry, "ERROR: ", 7)))) {
				fatal |= stream_line(bpf_program__name(prog), id, st->carry);
				st->len = 0;
			}
		}
	}
	fflush(stdout);
	return fatal;
}

static int setup_streams(struct scx_tachi *skel)
{
	struct bpf_program *prog;
	size_t n = 0;

	bpf_object__for_each_program(prog, skel->obj)
		n += 2;
	free(streams);
	streams = calloc(n ? n : 1, sizeof(*streams));
	if (!streams)
		return -ENOMEM;
	nr_streams = n;
	return 0;
}

/* ---- the scheduler ---------------------------------------------------- */

/* Names the scheduler, before it is loaded. The skeleton leaves character
 * arrays out of struct_ops, so the field is found in the object's own types. */
static void set_ops_name(struct scx_tachi *skel, const char *name)
{
	const struct btf *btf = bpf_object__btf(skel->obj);
	const struct btf_type *ops;
	size_t size = 0;
	char *data = bpf_map__initial_value(skel->maps.tachi_ops, &size);
	s32 id = btf ? btf__find_by_name_kind(btf, "sched_ext_ops", BTF_KIND_STRUCT) : -1;

	if (!data || id < 0)
		return;
	ops = btf__type_by_id(btf, (u32)id);
	for (u32 i = 0; i < btf_vlen(ops); i++) {
		const struct btf_member *m = btf_members(ops) + i;
		s64 len = btf__resolve_size(btf, m->type);
		u32 at = btf_member_bit_offset(ops, i) / 8;

		if (strcmp(btf__name_by_offset(btf, m->name_off), "name"))
			continue;
		if (len > (s64)strlen(name) && at + (u64)len <= size)
			snprintf(data + at, (size_t)len, "%s", name);
		return;
	}
}

static struct scx_tachi *open_and_load(bool observers)
{
	struct scx_tachi *skel;
	struct ranking rk;
	u64 tid;
	static u32 bits[MAX_CPUS];

	skel = SCX_OPS_OPEN(tachi_ops, scx_tachi);
	skel->struct_ops.tachi_ops->exit_dump_len = (u32)opt.exit_dump_len;

	/* Advertise the capability only for a live adaptive placement policy.
	 * Old schedulers and explicit comparison modes keep their original name. */
	if (!opt.no_focus && !opt.no_asym_packing && !opt.test_tiers &&
	    !strcmp(opt.game_file, GAME_RUNNING) && T.min_capacity > 0 &&
	    T.min_capacity * 100 < T.max_capacity * (100 - CAPACITY_TOLERANCE_PCT)) {
		set_ops_name(skel, opt.powersave ? "tachi_saver" : "tachi_adaptive");
	}
	bpf_program__set_autoattach(skel->progs.tachi_flip, false);
	struct bpf_program *optional[] = { skel->progs.tachi_present, skel->progs.tachi_commit,
					   skel->progs.tachi_display };
	for (size_t i = 0; i < ARRAY_SIZE(optional); i++) {
		bpf_program__set_autoattach(optional[i], false);
		if (!observers)
			bpf_program__set_autoload(optional[i], false);
	}
	if (!observers)
		bpf_program__set_autoload(skel->progs.tachi_flip, false);
	/* Keys are dense domain indices, independent of sparse CPU IDs. */
	bpf_map__set_max_entries(skel->maps.llc_masks, T.llcs.nr);
	bpf_map__set_max_entries(skel->maps.node_masks, T.nodes.nr);
	bpf_map__set_max_entries(skel->maps.tier_masks, MAX_TIERS * T.llcs.nr);
	skel->rodata->fixed_slice = opt.fixed_slice;
	skel->rodata->fixed_granularity = opt.fixed_granularity;
	skel->rodata->fixed_credit = opt.fixed_credit;
	skel->rodata->slice_ns = opt.slice_us * 1000;
	skel->rodata->lag_bound_ns = opt.lag_bound_us * 1000;
	skel->rodata->min_granularity_ns = opt.min_granularity_us * 1000;
	skel->rodata->vtime_borrowing_ns = opt.vtime_borrowing_us * 1000;
	skel->rodata->rotate_ns = opt.rotate_us * 1000;
	skel->rodata->no_asym_packing = opt.no_asym_packing;
	skel->rodata->no_preempt = opt.no_preempt;
	skel->rodata->no_eligibility = opt.no_eligibility;
	skel->rodata->no_vlag = opt.no_vlag;
	skel->rodata->no_vtime_borrowing = opt.no_vtime_borrowing;
	skel->rodata->no_focus = opt.no_focus;
	skel->rodata->tiers_reversed = opt.powersave;
	skel->rodata->stats_enabled = opt.stats > 0;
	skel->rodata->smt_enabled = T.smt;
	skel->rodata->nr_cpus = T.nr_cpu_ids;
	skel->rodata->primary_all = true;
	skel->rodata->nr_llcs = T.llcs.nr;

	queued_bits(bits);
	for (u32 i = 0; i < T.nr_cpu_ids; i++) {
		skel->rodata->cpu_llc[i] = T.llcs.of_cpu[i];
		skel->rodata->cpu_node[i] = T.nodes.of_cpu[i];
		skel->rodata->cpu_core[i] = T.cores.of_cpu[i];
		skel->rodata->llc_base[i] = T.llcs.base[i];
		skel->rodata->llc_len[i] = T.llcs.len[i];
		skel->rodata->node_base[i] = T.nodes.base[i];
		skel->rodata->node_len[i] = T.nodes.len[i];
		skel->rodata->core_base[i] = T.cores.base[i];
		skel->rodata->core_len[i] = T.cores.len[i];
		skel->rodata->llc_cpus[i] = T.llcs.cpus[i];
		skel->rodata->node_cpus[i] = T.nodes.cpus[i];
		skel->rodata->core_cpus[i] = T.cores.cpus[i];
		skel->rodata->cpu_queued_bit[i] = bits[i];
		skel->rodata->cpu_capacity[i] = T.online[i] ? capacity_of((int)i) : 0;
		if (T.online[i] && (!skel->rodata->slowest_capacity ||
		    skel->rodata->cpu_capacity[i] < skel->rodata->slowest_capacity))
			skel->rodata->slowest_capacity = skel->rodata->cpu_capacity[i];
	}

	tid = __COMPAT_ENUM_OR_ZERO("scx_ops_flags", "SCX_OPS_TID_TO_TASK");
	skel->struct_ops.tachi_ops->flags = SCX_OPS_ENQ_LAST | SCX_OPS_ENQ_MIGRATION_DISABLED |
					    SCX_OPS_ALLOW_QUEUED_WAKEUP | SCX_OPS_KEEP_BUILTIN_IDLE | tid;
	skel->rodata->tid_lookup = tid != 0;
	if (tid)
		skel->struct_ops.tachi_ops->flags |= SCX_OPS_ENQ_EXITING;

	/* Mirror SCX_OPS_LOAD, allowing one clean retry without observers
	 * if the host lacks tracing privileges or rejects a probe. */
	UEI_SET_SIZE(skel, tachi_ops, uei);
	if (scx_tachi__load(skel)) {
		scx_tachi__destroy(skel);
		if (!observers)
			return NULL;
		fprintf(stderr, "scx_tachi: retrying load without presentation hooks\n");
		return open_and_load(false);
	}
	struct bpf_program *prog;
	bpf_object__for_each_program(prog, skel->obj) {
		enum bpf_prog_type type = bpf_program__type(prog);
		if (bpf_program__fd(prog) >= 0 && type != BPF_PROG_TYPE_STRUCT_OPS &&
		    type != BPF_PROG_TYPE_KPROBE)
			__scx_ops_assoc_prog(prog, skel->maps.tachi_ops, "tachi_ops");
	}
	rank(skel, &rk);
	apply_ranking(skel, &rk);
	return skel;
}

static void print_counters(struct scx_tachi *skel)
{
	static int nr;
	static struct counters *per;
	struct counters sum = { 0 };
	u32 key = 0;

	if (!per) {
		nr = libbpf_num_possible_cpus();
		if (nr <= 0)
			return;
		per = calloc((size_t)nr, sizeof(*per));
	}
	if (!per)
		return;
	if (!bpf_map_lookup_elem(bpf_map__fd(skel->maps.counters_stor), &key, per)) {
		for (int i = 0; i < nr; i++) {
			sum.learned += per[i].learned;
			sum.redirected += per[i].redirected;
			sum.avoided += per[i].avoided;
			sum.rescued += per[i].rescued;
			sum.taken += per[i].taken;
			sum.given += per[i].given;
			sum.early += per[i].early;
			sum.called += per[i].called;
			sum.levelled += per[i].levelled;
			sum.handed += per[i].handed;
			sum.cross_llc += per[i].cross_llc;
			sum.frame_wakes += per[i].frame_wakes;
			sum.direct += per[i].direct;
			sum.borrowed += per[i].borrowed;
			sum.moved += per[i].moved;
			sum.missed += per[i].missed;
			sum.preempts += per[i].preempts;
			sum.steals += per[i].steals;
			sum.balanced += per[i].balanced;
			sum.rotated += per[i].rotated;
			sum.front += per[i].front;
			sum.hidden += per[i].hidden;
			sum.chained += per[i].chained;
			sum.promoted += per[i].promoted;
			sum.demoted += per[i].demoted;
			sum.move_failed += per[i].move_failed;
		}
		printf("direct=%llu borrowed=%llu moved=%llu missed=%llu preempts=%llu steals=%llu "
		       "balanced=%llu rotated=%llu front=%llu hidden=%llu chained=%llu promoted=%llu "
		       "demoted=%llu move_failed=%llu cross_llc=%llu frame_wakes=%llu gpu_busy=%d thermal=%d saver=%d "
		       "learned=%llu energy_picks=%llu avoided=%llu rescued=%llu taken=%llu given=%llu early=%llu called=%llu handed=%llu levelled=%llu crtc=%u\n",
		       (unsigned long long)sum.direct, (unsigned long long)sum.borrowed,
		       (unsigned long long)sum.moved, (unsigned long long)sum.missed,
		       (unsigned long long)sum.preempts, (unsigned long long)sum.steals,
		       (unsigned long long)sum.balanced, (unsigned long long)sum.rotated,
		       (unsigned long long)sum.front, (unsigned long long)sum.hidden,
		       (unsigned long long)sum.chained, (unsigned long long)sum.promoted,
		       (unsigned long long)sum.demoted, (unsigned long long)sum.move_failed,
		       (unsigned long long)sum.cross_llc, (unsigned long long)sum.frame_wakes,
		       skel->bss->gpu_busy, skel->bss->heat_limited, skel->bss->live_saver || opt.powersave,
		       (unsigned long long)sum.learned, (unsigned long long)sum.redirected,
		       (unsigned long long)sum.avoided, (unsigned long long)sum.rescued,
		       (unsigned long long)sum.taken, (unsigned long long)sum.given,
		       (unsigned long long)sum.early,
		       (unsigned long long)sum.called,
		       (unsigned long long)sum.handed,
		       (unsigned long long)sum.levelled,
		       skel->bss->display_id);
		fflush(stdout);
	}
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

#include "hints.h"

/* scx_loader only allows AF_UNIX. The existing profile service relays
 * power events by rename. Fall back to polling if either watch is lost. */
struct monitors {
	struct hints hints;
	struct bpf_link *flips, *present, *commit, *display;
	bool observing;
	struct udev *udev;
	struct udev_monitor *power;
	struct pollfd fd[3]; /* power, games, the scheduler has ended */
};

/* Scope attachment to a live game. libbpf returns NULL, never an error in a
 * pointer, since 1.0. Unsupported probes degrade to DRM
 * cadence alone. The kernel owns links only while this loader is alive. */
static void observe_game(struct monitors *m, struct scx_tachi *skel, bool active)
{
	if (active == m->observing || bpf_program__fd(skel->progs.tachi_commit) < 0)
		return;
	m->observing = active;
	if (active) {
		LIBBPF_OPTS(bpf_uprobe_opts, opts, .func_name = "vkQueuePresentKHR");
		m->present = bpf_program__attach_uprobe_opts(skel->progs.tachi_present, -1,
							    "/usr/lib/libvulkan.so.1", 0, &opts);
		/* Without the loader's entry point the game's own hand-over
		 * to the screen tells, see frame_handed(). */
		m->commit = bpf_program__attach_kprobe(skel->progs.tachi_commit, false,
						      "drm_event_reserve_init");
		m->display = bpf_program__attach_kprobe(skel->progs.tachi_display, false,
						       "drm_send_event_timestamp_locked");
		if (m->commit && m->display)
			return;
	}
	bpf_link__destroy(m->display);
	bpf_link__destroy(m->commit);
	bpf_link__destroy(m->present);
	m->display = m->commit = m->present = NULL;
}

static int watch_games(void)
{
	char dir[PATH_MAX], *slash;
	int fd;

	if (snprintf(dir, sizeof(dir), "%s", opt.game_file) >= (int)sizeof(dir))
		return -1;
	slash = strrchr(dir, '/');
	if (!slash)
		return -1;
	if (slash == dir)
		slash++;
	*slash = '\0';
	fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (fd >= 0 && inotify_add_watch(fd, dir, IN_CREATE | IN_DELETE | IN_MOVED_FROM |
					 IN_MOVED_TO | IN_MOVE_SELF | IN_DELETE_SELF) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void update_modes(struct monitors *m, struct scx_tachi *skel, bool games)
{
	bool battery = on_battery();
	bool game = games ? game_running() : skel->bss->gaming;
	bool changed = battery != skel->bss->on_battery || game != skel->bss->gaming;

	/* Assert new restrictions before clearing old ones. Publish the
	 * classification generation after both the game bit and PID map. */
	if (battery)
		__atomic_store_n(&skel->bss->on_battery, true, __ATOMIC_RELEASE);
	__atomic_store_n(&skel->bss->gaming, game, __ATOMIC_RELEASE);
	if (!battery)
		__atomic_store_n(&skel->bss->on_battery, false, __ATOMIC_RELEASE);
	if (games)
		sync_policy(&m->hints, skel, game);
	observe_game(m, skel, game);
	if (changed)
		fprintf(stderr, "scx_tachi: %s%s\n", battery ? "on battery" : "on mains power",
			game ? ", a game is running" : "");
}

static void monitor_start(struct monitors *m, struct scx_tachi *skel)
{
	m->fd[0] = (struct pollfd){ .fd = -1, .events = POLLIN };
	m->fd[1] = m->fd[0];
	m->fd[2] = (struct pollfd){ .fd = bpf_map__fd(skel->maps.ended), .events = POLLIN };
	if (opt.no_focus)
		return;
	/* A made-up power supply (--power-supply) sends no events: it is polled. */
	if (!strcmp(opt.power_supply, POWER_SUPPLY))
		m->udev = udev_new();
	if (m->udev)
		m->power = udev_monitor_new_from_netlink(m->udev, "udev");
	if (m->power &&
	    udev_monitor_filter_add_match_subsystem_devtype(m->power, "power_supply", NULL) >= 0 &&
	    udev_monitor_enable_receiving(m->power) >= 0)
		m->fd[0].fd = udev_monitor_get_fd(m->power);
	m->fd[1].fd = watch_games();
	update_modes(m, skel, true);
	if (bpf_program__fd(skel->progs.tachi_flip) < 0)
		return;
	m->flips = bpf_program__attach_kprobe(skel->progs.tachi_flip, false,
					      "drm_send_event_timestamp_locked");
	if (!m->flips || libbpf_get_error(m->flips)) {
		m->flips = NULL;
		fprintf(stderr, "scx_tachi: DRM cadence unavailable, using wakeup policy\n");
	}
}

/* How often the streams are read: often at first, then every 10 seconds. */
#define STREAMS_MAX 10.0

static bool watch_scheduler(struct monitors *m, struct scx_tachi *skel, const sigset_t *open)
{
	double now = now_s(), streams_due = now + 1, stats_due = now + opt.stats;
	double power_due = now + 1, every = 1;

	while (!stopping && !UEI_EXITED(skel, uei)) {
		double due = opt.stats > 0 ? MIN(streams_due, stats_due) : streams_due;
		if (!opt.no_focus)
			due = MIN(due, power_due);
		if (m->hints.active) {
			sample_hints(&m->hints, skel, now);
			due = MIN(due, m->hints.next);
		}
		double remaining = MAX(0.0, due - now_s());
		struct timespec wait = { .tv_sec = (time_t)remaining };
		wait.tv_nsec = (long)((remaining - (double)wait.tv_sec) * 1e9);
		int ret = ppoll(m->fd, 3, &wait, open);
		bool power = false, games = false;

		if (ret < 0) {
			if (errno == EINTR)
				continue;
			perror("scx_tachi: ppoll");
			return true;
		}
		now = now_s();
		if (m->fd[2].revents)
			m->fd[2].fd = -1; /* once is enough, see UEI_EXITED() above */
		if (m->fd[0].revents) {
			struct udev_device *dev;
			while ((dev = udev_monitor_receive_device(m->power)))
				udev_device_unref(dev);
			if (m->fd[0].revents & (POLLERR | POLLHUP | POLLNVAL))
				m->fd[0].fd = -1;
			power = true;
		}
		if (m->fd[1].revents) {
			/* Re-arm after deletion or replacement of the runtime directory. */
			char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
			bool lost = m->fd[1].revents & (POLLERR | POLLHUP | POLLNVAL);
			ssize_t len;

			while ((len = read(m->fd[1].fd, buf, sizeof(buf))) > 0) {
				for (ssize_t i = 0; i < len;) {
					struct inotify_event *ev = (void *)(buf + i);
					if (ev->mask & (IN_IGNORED | IN_MOVE_SELF | IN_DELETE_SELF | IN_Q_OVERFLOW))
						lost = true;
					if (ev->len && (strcmp(opt.game_file, GAME_RUNNING) ||
					    !strcmp(ev->name, "running") || !strcmp(ev->name, "policy")))
						games = true;
					i += sizeof(*ev) + ev->len;
				}
			}
			if (lost || (len < 0 && errno != EAGAIN && errno != EINTR)) {
				close(m->fd[1].fd);
				m->fd[1].fd = -1;
				games = true;
			}
		}
		if (now >= streams_due) {
			if (read_streams(skel, false))
				return true;
			every = MIN(every * 2, STREAMS_MAX);
			streams_due = now + every;
			if (!opt.no_focus && m->fd[1].fd < 0) {
				m->fd[1].fd = watch_games();
				games = true;
				streams_due = now + 1;
			}
		}
		if (!opt.no_focus && (power || games || now >= power_due)) {
			/* The directory includes power notifications too. The slow
			 * resync also covers a missed rename or a restarted relay. */
			update_modes(m, skel, games || now >= power_due);
			if (!m->hints.active)
				sample_hints(&m->hints, skel, now);
			bool events = m->fd[0].fd >= 0 || (m->fd[1].fd >= 0 && m->hints.relay);
			power_due = now + (events ? 30 : 1);
		}
		if (opt.stats > 0 && now >= stats_due) {
			print_counters(skel);
			stats_due = now + opt.stats;
		}
	}
	return false;
}

/* A signal to stop is only let in while waiting: one that came just before
 * would otherwise be noticed at the next wakeup, seconds later. */
static bool run_scheduler(struct monitors *m, struct scx_tachi *skel)
{
	sigset_t stop, open;

	sigemptyset(&stop);
	sigaddset(&stop, SIGINT);
	sigaddset(&stop, SIGTERM);
	sigprocmask(SIG_BLOCK, &stop, &open);
	bool fatal = watch_scheduler(m, skel, &open);
	sigprocmask(SIG_SETMASK, &open, NULL);
	return fatal;
}

static int libbpf_print(enum libbpf_print_level level, const char *fmt, va_list args)
{
	if (level == LIBBPF_DEBUG && !opt.verbose)
		return 0;
	return vfprintf(stderr, fmt, args);
}

static void usage(const char *name)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -s, --slice-us N            fixed slice, 50-1000000 (default adaptive)\n"
		"  -l, --lag-bound-us N        lag bound, 0-10000000 (10000)\n"
		"  -g, --min-granularity-us N  fixed guard, 1-1000000 (default adaptive)\n"
		"      --vtime-borrowing-us N  0-10000000 (20000)\n"
		"      --rotate-us N           0-10000000 (0, off)\n"
		"      --no-asym-packing --no-preempt --no-eligibility --no-vlag --no-vtime-borrowing\n"
		"      --no-focus              none of Tachi's additions: BPFLand as it is\n"
		"      --powersave             efficiency cores first\n"
		"      --stats SECONDS         print counters this often, 0.1-3600\n"
		"      --exit-dump-len N       0-16777216\n"
		"  -v, --verbose\n"
		"Tests:\n"
		"      --test-tiers N          split matching cores into N tiers, 2-8\n"
		"      --sysfs DIR             read the topology from DIR, not sysfs\n"
		"      --print-topology        print the topology and ranking, then exit\n"
		"      --power-supply DIR      read the power supplies from DIR\n"
		"      --thermal DIR           read the temperatures from DIR\n"
		"      --game-file FILE        a game runs while FILE exists\n",
		name);
}

/* A whole number in [@min, @max], or false. */
static bool parse_u64(const char *s, u64 min, u64 max, u64 *out)
{
	char *end;
	unsigned long long v;

	if (!s || !isdigit((unsigned char)*s))
		return false;
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno || *end || v < min || v > max)
		return false;
	*out = v;
	return true;
}

static bool parse_seconds(const char *s, double *out)
{
	char *end;
	double v;

	if (!s || !*s)
		return false;
	errno = 0;
	v = strtod(s, &end);
	if (errno || *end || !isfinite(v) || v < 0.1 || v > 3600)
		return false;
	*out = v;
	return true;
}

int main(int argc, char **argv)
{
	enum {
		O_VTB = 256, O_ROT, O_NAP, O_NPR, O_NEL, O_NVL, O_NVB, O_NFO, O_PWR, O_STA, O_TT, O_EDL,
		O_SYS, O_PRT, O_PWS, O_THE, O_GAM,
	};
	static const struct option longs[] = {
		{ "slice-us", required_argument, 0, 's' },
		{ "lag-bound-us", required_argument, 0, 'l' },
		{ "min-granularity-us", required_argument, 0, 'g' },
		{ "vtime-borrowing-us", required_argument, 0, O_VTB },
		{ "rotate-us", required_argument, 0, O_ROT },
		{ "no-asym-packing", no_argument, 0, O_NAP },
		{ "no-preempt", no_argument, 0, O_NPR },
		{ "no-eligibility", no_argument, 0, O_NEL },
		{ "no-vlag", no_argument, 0, O_NVL },
		{ "no-vtime-borrowing", no_argument, 0, O_NVB },
		{ "no-focus", no_argument, 0, O_NFO },
		{ "powersave", no_argument, 0, O_PWR },
		{ "stats", required_argument, 0, O_STA },
		{ "test-tiers", required_argument, 0, O_TT },
		{ "exit-dump-len", required_argument, 0, O_EDL },
		{ "sysfs", required_argument, 0, O_SYS },
		{ "print-topology", no_argument, 0, O_PRT },
		{ "power-supply", required_argument, 0, O_PWS },
		{ "thermal", required_argument, 0, O_THE },
		{ "game-file", required_argument, 0, O_GAM },
		{ "verbose", no_argument, 0, 'v' },
		{ "help", no_argument, 0, 'h' },
		{ 0 },
	};
	struct sigaction sa = { .sa_handler = on_signal };
	bool ok = true, failed = false;
	long page;
	int c;
	u64 ecode;

	while ((c = getopt_long(argc, argv, "s:l:g:vh", longs, NULL)) != -1) {
		switch (c) {
		case 's': opt.fixed_slice = true; ok = parse_u64(optarg, 50, 1000000, &opt.slice_us); break;
		case 'l': ok = parse_u64(optarg, 0, 10000000, &opt.lag_bound_us); break;
		case 'g': opt.fixed_granularity = true; ok = parse_u64(optarg, 1, 1000000, &opt.min_granularity_us); break;
		case O_VTB: opt.fixed_credit = true; ok = parse_u64(optarg, 0, 10000000, &opt.vtime_borrowing_us); break;
		case O_ROT: ok = parse_u64(optarg, 0, 10000000, &opt.rotate_us); break;
		case O_NAP: opt.no_asym_packing = true; break;
		case O_NPR: opt.no_preempt = true; break;
		case O_NEL: opt.no_eligibility = true; break;
		case O_NVL: opt.no_vlag = true; break;
		case O_NVB: opt.no_vtime_borrowing = true; break;
		case O_NFO: opt.no_focus = true; break;
		case O_PWR: opt.powersave = true; break;
		case O_STA: ok = parse_seconds(optarg, &opt.stats); break;
		case O_TT: ok = parse_u64(optarg, 2, MAX_TIERS, &opt.test_tiers); break;
		case O_EDL: ok = parse_u64(optarg, 0, 1 << 24, &opt.exit_dump_len); break;
		case O_SYS: opt.sysfs = optarg; break;
		case O_PRT: opt.print_topology = true; break;
		case O_PWS: opt.power_supply = optarg; break;
		case O_THE: opt.thermal = optarg; break;
		case O_GAM: opt.game_file = optarg; break;
		case 'v': opt.verbose = true; break;
		case 'h': usage(argv[0]); return 0;
		default: usage(argv[0]); return 2;
		}
		if (!ok) {
			fprintf(stderr, "scx_tachi: value out of range or not a number: %s\n", optarg);
			usage(argv[0]);
			return 2;
		}
	}
	if (optind < argc) {
		usage(argv[0]);
		return 2;
	}
	if (opt.print_topology)
		return print_topology();

	page = sysconf(_SC_PAGESIZE);
	if (page != PAGE_SIZE) {
		fprintf(stderr, "scx_tachi: built for %d-byte pages, but this kernel's are %ld bytes\n",
			PAGE_SIZE, page);
		return 1;
	}

	libbpf_set_print(libbpf_print);
	setrlimit(RLIMIT_MEMLOCK, &(struct rlimit){ RLIM_INFINITY, RLIM_INFINITY });
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	do {
		struct scx_tachi *skel;
		struct bpf_link *link;
		struct monitors monitors = { 0 };
		bool fatal;
		int kind;

		if (read_topology() < 0) {
			fprintf(stderr, "scx_tachi: cannot read the CPU topology\n");
			return 1;
		}
		skel = open_and_load(!opt.no_focus);
		if (!skel)
			return 1;
		if (setup_streams(skel) < 0) {
			fprintf(stderr, "scx_tachi: out of memory\n");
			scx_tachi__destroy(skel);
			return 1;
		}
		monitor_start(&monitors, skel);
		link = SCX_OPS_ATTACH(skel, tachi_ops, scx_tachi);
		fprintf(stderr, "scx_tachi: running on %u CPUs, %u core groups%s\n", T.nr_online, T.llcs.nr,
			opt.no_focus ? ", focus placement off" : "");
		fatal = run_scheduler(&monitors, skel);
		bpf_link__destroy(link);
		observe_game(&monitors, skel, false);
		bpf_link__destroy(monitors.flips);
		if (monitors.fd[1].fd >= 0)
			close(monitors.fd[1].fd);
		if (monitors.power)
			udev_monitor_unref(monitors.power);
		if (monitors.udev)
			udev_unref(monitors.udev);
		fatal |= read_streams(skel, true);
		ecode = UEI_REPORT(skel, uei);
		kind = skel->data->uei.kind;
		scx_tachi__destroy(skel);
		if (fatal) {
			fprintf(stderr, "scx_tachi: stopped on a scheduler or monitoring error\n");
			return 1;
		}
		/* As BPFLand's loader judges it: an unregistration, or a parent's doing, is no failure. */
		failed = kind > EXIT_UNREG_KERN && kind != EXIT_PARENT && kind != EXIT_PARENT_KILL;
	} while (!stopping && UEI_ECODE_RESTART(ecode));

	return failed ? 1 : 0;
}
