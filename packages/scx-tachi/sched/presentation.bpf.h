/* SPDX-License-Identifier: GPL-2.0 */
/* Optional observers. Only timestamps and IDs are used, never pixels or
 * command buffers. All timestamps in this file use CLOCK_MONOTONIC. */
struct pending_flip {
	u64 queued, present;
	u32 crtc, generation;
};

struct output_clock {
	u64 last, matched;
	u32 generation;
	u32 period, lead;
	u8 confidence;
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 32);
	__type(key, u64);
	__type(value, struct pending_flip);
} submissions SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 8);
	__type(key, u32);
	__type(value, struct output_clock);
} displays SEC(".maps");

bool have_flips;
u64 present_at, loader_at, display_at, conflict_until;
u32 presenter_tid, present_period, display_id, display_period, submit_lead;
u32 present_generation, display_generation;

/* The game's thread @tid has a frame ready. */
static void presented(u32 tid, u32 gen, u64 now)
{
	u64 gap = now - READ_ONCE(present_at);

	if (present_generation == gen && presenter_tid == tid &&
	    gap >= 3000000 && gap <= 70000000)
		present_period = present_period ? (3 * present_period + gap) / 4 : gap;
	else
		present_period = 0;
	presenter_tid = tid;
	present_generation = gen;
	WRITE_ONCE(present_at, now);
}

/* System Vulkan loader entry, when exported. Some dispatch tables bypass it:
 * frame_handed() sees those games. */
SEC("uprobe")
int tachi_present(struct pt_regs *ctx)
{
	u64 pid = bpf_get_current_pid_tgid();
	u32 group = pid >> 32;
	struct process_info *info = bpf_map_lookup_elem(&processes, &group);
	u32 gen = READ_ONCE(game_epoch);
	u64 now = bpf_ktime_get_ns();

	if (!READ_ONCE(gaming) || !info || info->hidden || info->generation != gen || info->urgent ||
	    (!(info->traits & GAME_TREE) && !info->foreground))
		return 0;
	presented(pid, gen, now);
	WRITE_ONCE(loader_at, now);
	return 0;
}

/* ARM64 arguments x2/x3 are the pending event and its public DRM payload.
 * Both KWin and Gamescope reach this path when committing a KMS page flip.
 * drm_event_vblank is a stable UAPI structure, including the CRTC ID. */
SEC("kprobe/drm_event_reserve_init")
int tachi_commit(struct pt_regs *ctx)
{
	struct { u32 type, length; u64 cookie; u32 sec, usec, seq, crtc; } event;
	char name[COMM_LEN] = {};
	u64 key = ctx->regs[2];
	struct task_struct *p;
	struct pending_flip sample = {};

	if (!READ_ONCE(gaming) || !present_at ||
	    bpf_probe_read_kernel(&event, sizeof(event), (void *)ctx->regs[3]) ||
	    event.type != 2 || event.length < sizeof(event) || !event.crtc)
		return 0;
	p = bpf_get_current_task_btf();
	if (BPF_CORE_READ_STR_INTO(&name, p, group_leader, comm) <= 0 ||
	    /* Gamescope names its first thread gamescope-wl: match the start. */
	    (bpf_strncmp(name, 13, "kwin_wayland") && bpf_strncmp(name, 9, "gamescope")))
		return 0;
	sample.queued = bpf_ktime_get_ns();
	sample.present = READ_ONCE(present_at);
	sample.generation = READ_ONCE(game_epoch);
	sample.crtc = event.crtc;
	if (present_generation == sample.generation && sample.queued - sample.present < 40000000)
		bpf_map_update_elem(&submissions, &key, &sample, BPF_ANY);
	return 0;
}

/* drm_pending_vblank_event starts with drm_pending_event. Pair the actual
 * submission with its completion, dropping cancelled and stale samples. */
SEC("kprobe/drm_send_event_timestamp_locked")
int tachi_display(struct pt_regs *ctx)
{
	u64 key = ctx->regs[1], now = bpf_ktime_get_ns();
	struct pending_flip *entry = bpf_map_lookup_elem(&submissions, &key);
	struct output_clock empty = {}, *out;
	if (!entry)
		return 0;
	struct pending_flip f = *entry;
	bpf_map_delete_elem(&submissions, &key);
	if (f.generation != READ_ONCE(game_epoch) || now - f.queued > 50000000)
		return 0;
	out = bpf_map_lookup_elem(&displays, &f.crtc);
	if (!out) {
		empty.generation = f.generation;
		empty.last = now;
		empty.matched = f.present;
		bpf_map_update_elem(&displays, &f.crtc, &empty, BPF_NOEXIST);
		return 0;
	}
	u64 delta = now - out->last;
	u32 period = out->period;
	out->last = now;
	if (out->generation != f.generation || delta < 3000000 ||
	    delta > 50000000 || out->matched == f.present) {
		out->generation = f.generation;
		out->matched = f.present;
		out->confidence = out->period = 0;
		return 0;
	}
	out->matched = f.present;
	if (period && delta > period * 7 / 8 && delta < period * 9 / 8) {
		out->confidence = MIN(out->confidence + 1, 6);
		out->period = (7 * period + delta) / 8;
	} else {
		out->period = delta;
		out->confidence = 0;
	}
	u32 lead = MIN(now - f.queued, delta / 2);
	out->lead = (3 * out->lead + lead) / 4;
	if (out->confidence < 3 || !present_period)
		return 0;
	if (display_id != f.crtc && now - display_at < 50000000 &&
	    display_generation == f.generation)
		conflict_until = now + 150000000;
	display_id = f.crtc;
	display_generation = f.generation;
	display_period = out->period;
	submit_lead = out->lead;
	WRITE_ONCE(display_at, now);
	have_flips = true;
	return 0;
}
