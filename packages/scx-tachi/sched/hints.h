/* SPDX-License-Identifier: GPL-2.0 */
/* Optional user-space inputs. No frequency, fan or power policy writes. */
#include <glob.h>

struct hints {
	u32 roots[64], count;
	bool relay, active, started;
	char agx[256];
	struct {
		char temp[256];
		long trip;
	} zone[24];
	unsigned zones, high;
	double sampled, thermal_due, next;
	unsigned long long busy;
};

static void sync_policy(struct hints *h, struct scx_tachi *skel, bool game)
{
	u32 ids[64] = {}, count = 0;
	unsigned saver = 0, events = 0;
	FILE *file = NULL;

	if (!strcmp(opt.game_file, GAME_RUNNING))
		file = fopen("/run/tachi-game/policy", "re");
	if (file) {
		bool ok = fscanf(file, "T1 %u %u %u", &events, &saver, &count) == 3 &&
			  events <= 1 && saver <= 1 && count <= ARRAY_SIZE(ids);
		for (u32 i = 0; ok && i < count; i++)
			ok = fscanf(file, "%u", &ids[i]) == 1 && ids[i] > 1;
		fclose(file);
		if (!ok)
			events = saver = count = 0;
	}
	h->relay = events && !strcmp(opt.power_supply, POWER_SUPPLY);
	__atomic_store_n(&skel->bss->live_saver, saver && !game, __ATOMIC_RELEASE);
	if (!game)
		count = 0;
	if (game != h->active || h->count != count ||
	    memcmp(ids, h->roots, count * sizeof(u32))) {
		int fd = bpf_map__fd(skel->maps.game_roots);
		u32 gen = skel->bss->game_epoch + 1;

		for (u32 i = 0; i < h->count; i++)
			bpf_map_delete_elem(fd, &h->roots[i]);
		h->count = 0;
		for (u32 i = 0; i < count; i++)
			if (!bpf_map_update_elem(fd, &ids[i], &gen, BPF_ANY))
				h->roots[h->count++] = ids[i];
		h->active = game;
		__atomic_store_n(&skel->bss->have_roots, h->count != 0, __ATOMIC_RELEASE);
		__atomic_store_n(&skel->bss->game_epoch, gen, __ATOMIC_RELEASE);
	}
}

static long millidegrees(const char *path)
{
	char line[48], *end;
	if (!read_line(path, line, sizeof(line)))
		return -1;
	long n = strtol(line, &end, 10);
	return end != line && !*end && n > 0 && n < 160000 ? n : -1;
}

enum { HEAT_CPU = 1, HEAT_GPU = 2, HEAT_PART = 4 };

/* What a thermal zone measures, by its name. Most Macs have a zone for the
 * hottest spot of a die. The M2 Pro and Max only have one for each part of the
 * CPU (cpu-e0-thermal, cpu-p17-thermal). */
static int heat_of(const char *type)
{
	if (!strncmp(type, "soc-die", 7))
		return HEAT_CPU | HEAT_GPU;
	if (!strncmp(type, "cpu-die", 7))
		return HEAT_CPU;
	if (!strncmp(type, "gpu-die", 7) || !strcmp(type, "gpu-thermal"))
		return HEAT_GPU;
	if (!strncmp(type, "cpu-e", 5) || !strncmp(type, "cpu-p", 5))
		return HEAT_CPU | HEAT_PART;
	if (!strncmp(type, "gpu", 3) && type[3] >= '0' && type[3] <= '9')
		return HEAT_GPU | HEAT_PART;
	return 0;
}

/* Some Apple zones have an early switch-on trip as well as a higher passive
 * limit. Use the latter. */
static long heat_limit(const char *dir)
{
	char path[512], type[64];
	long limit = -1;

	for (int j = 0; j < 16; j++) {
		snprintf(path, sizeof(path), "%s/trip_point_%d_type", dir, j);
		if (!read_line(path, type, sizeof(type)))
			break;
		if (strcmp(type, "passive"))
			continue;
		snprintf(path, sizeof(path), "%s/trip_point_%d_temp", dir, j);
		long trip = millidegrees(path);
		if (trip > limit)
			limit = trip;
	}
	return limit;
}

static void find_heat(struct hints *h)
{
	char path[512], type[64];
	glob_t list = {};
	int whole = 0;

	snprintf(path, sizeof(path), "%s/thermal_zone[0-9]*", opt.thermal);
	if (!glob(path, 0, NULL, &list)) {
		/* The dies first. Their parts only where no die has them: each
		 * reading asks the Mac's own controller. */
		for (int parts = 0; parts < 2; parts++) {
			int found = 0;

			for (size_t i = 0; i < list.gl_pathc && h->zones < ARRAY_SIZE(h->zone); i++) {
				const char *dir = list.gl_pathv[i];

				snprintf(path, sizeof(path), "%s/type", dir);
				if (!read_line(path, type, sizeof(type)))
					continue;
				int heat = heat_of(type);
				if (!heat || !!(heat & HEAT_PART) != parts || (heat & whole))
					continue;
				long limit = heat_limit(dir);
				if (limit < 40000)
					continue;
				snprintf(h->zone[h->zones].temp, sizeof(h->zone[0].temp), "%s/temp", dir);
				h->zone[h->zones++].trip = limit;
				found |= heat;
			}
			whole = found;
		}
	}
	globfree(&list);
}

/* For --print-topology. */
static unsigned heat_sensors(void)
{
	struct hints h = {};

	find_heat(&h);
	return h.zones;
}

static void find_sensors(struct hints *h)
{
	glob_t list = {};

	if (!glob("/sys/class/drm/card[0-9]*/device/agx_stats", 0, NULL, &list))
		snprintf(h->agx, sizeof(h->agx), "%s", list.gl_pathv[0]);
	globfree(&list);
	find_heat(h);
}

/* Qualified firmware telemetry takes precedence. Older firmware exports
 * cumulative busy time. Reject resets, bad deltas, stale or absent samples. */
static int utilisation(struct hints *h, double now)
{
	FILE *f = fopen(h->agx, "re");
	char buf[256], state[40] = {};
	unsigned long long busy = 0;
	int percent = -1;
	bool counter = false;

	if (!f) {
		h->sampled = 0;
		return -1;
	}
	while (fgets(buf, sizeof(buf), f)) {
		if (sscanf(buf, "utilisation_status %39s", state) == 1)
			continue;
		if (sscanf(buf, "util_device_percent %d", &percent) == 1)
			continue;
		if (sscanf(buf, "busy_ns %llu", &busy) == 1)
			counter = true;
	}
	fclose(f);
	/* A firmware without a qualified percentage can still count busy time. */
	if (!strcmp(state, "valid") || !counter) {
		h->sampled = 0;
		return !strcmp(state, "valid") && percent >= 0 && percent <= 100 ? percent : -1;
	}
	double dt = now - h->sampled;
	double delta = busy >= h->busy ? (double)(busy - h->busy) : -1;
	bool valid = h->sampled > 0 && dt > 0 && dt < 2 && delta >= 0 && delta <= dt * 1.2e9;
	h->sampled = now;
	h->busy = busy;
	return valid ? (int)(delta / (dt * 1.0e7)) : -1;
}

/* OPPs are sorted by frequency. Read each policy frequency only once,
 * then select its nearest higher operating point. Zero means unavailable. */
static void sample_costs(struct scx_tachi *skel, bool active)
{
	struct entry { u32 khz, peak, selected, uw; } cpus[MAX_CPUS] = {};
	FILE *f = active ? fopen("/run/aurora-power-budget/cpu-opp", "re") : NULL;
	char line[512], path[96], freq[32];

	if (f) {
		while (fgets(line, sizeof(line), f)) {
			unsigned leader, khz, uw;
			int off;
			if (sscanf(line, "%u %u %u%n", &leader, &khz, &uw, &off) != 3 ||
			    leader >= T.nr_cpu_ids || !khz || !uw)
				continue;
			struct entry *policy = &cpus[leader];
			if (!policy->khz) {
				snprintf(path, sizeof(path), "cpu%u/cpufreq/scaling_cur_freq", leader);
				policy->khz = read_cpu_file(path, freq, sizeof(freq)) ?
					(u32)strtoul(freq, NULL, 10) : UINT32_MAX;
				if (!policy->khz)
					policy->khz = UINT32_MAX;
			}
			char *pos = line + off, *end;
			for (;;) {
				unsigned long id = strtoul(pos, &end, 10);
				if (pos == end || id >= T.nr_cpu_ids)
					break;
				pos = end;
				struct entry *c = &cpus[id];
				c->peak = MAX(c->peak, khz);
				if (!c->selected && khz >= policy->khz) {
					c->selected = khz;
					c->uw = uw;
				}
			}
		}
		fclose(f);
	}
	for (u32 i = 0; i < T.nr_cpu_ids; i++) {
		struct entry *c = &cpus[i];
		u32 rate = c->peak ? (u64)c->selected * capacity_of(i) / c->peak : 0;
		u32 cost = rate ? MIN((u64)c->uw * 1024 / rate, (u64)UINT32_MAX) : 0;
		skel->bss->work_rate[i] = rate;
		skel->bss->energy_cost[i] = cost;
	}
}

static void sample_hints(struct hints *h, struct scx_tachi *skel, double now)
{
	if (!h->active) {
		if (h->started) {
			h->started = false;
			sample_costs(skel, false);
			h->sampled = h->thermal_due = h->next = 0;
			h->agx[0] = 0;
			h->zones = h->high = 0;
			skel->bss->gpu_busy = skel->bss->heat_limited = false;
		}
		return;
	}
	if (!h->started) {
		h->started = true;
		find_sensors(h);
	}
	if (now < h->next)
		return;
	if (h->agx[0]) {
		int util = utilisation(h, now);
		if (util >= 94) {
			if (h->high < 3)
				h->high++;
		} else if (util < 85 || h->high < 3) {
			h->high = 0;
		}
		skel->bss->gpu_busy = h->high >= 3;
	}
	if (now >= h->thermal_due) {
		sample_costs(skel, true);
		long margin = skel->bss->heat_limited ? 9000 : 5000;
		bool hot = false;
		for (unsigned i = 0; i < h->zones; i++)
			if (millidegrees(h->zone[i].temp) >= h->zone[i].trip - margin)
				hot = true;
		skel->bss->heat_limited = hot;
		h->thermal_due = now + 1;
	}
	h->next = now + (h->agx[0] ? 0.5 : 1);
}
