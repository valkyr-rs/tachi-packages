/* SPDX-License-Identifier: GPL-2.0 */
/* Included after the base placement and focus helpers. */

bool have_roots;

/* NAMED: the thread's name has been read, whether it said anything or not.
 * SCREEN: its process draws the screen. */
enum { GAME_TREE = 1, TRANSLATED = 2, NAMED = 4, SCREEN = 8 };
enum { ORDINARY, MAIN, RENDER, INPUT, AUDIO, WORKER, BACKGROUND };

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 64);
	__type(key, u32);
	__type(value, u32);
} game_roots SEC(".maps");

struct process_info {
	u64 birth, at, exec_id;
	u32 generation;
	u8 traits;
	bool urgent;
	bool foreground, hidden;
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 512);
	__type(key, u32);
	__type(value, struct process_info);
} processes SEC(".maps");

struct tachi_group_info {
	u64 at;
	u32 epoch;
	u8 focus;
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 256);
	__type(key, u64);
	__type(value, struct tachi_group_info);
} groups SEC(".maps");

/* Invalidate descendants too. The bounded refresh remains the backstop
 * for concurrent weight changes and moves to a different cgroup. */
void BPF_STRUCT_OPS(tachi_weight_changed, struct cgroup *cgrp, u32 weight)
{
	if (!no_focus)
		__sync_fetch_and_add(&focus_epoch, 1);
}

static __noinline u32 cached_focus(const struct task_struct *p, u64 now, u32 epoch)
{
	struct tachi_group_info *old, value = { .at = now, .epoch = epoch };
	u64 key;

	if (!bpf_core_field_exists(((struct task_group *)0)->scx))
		return FOCUS_NORMAL;
	key = BPF_CORE_READ(p, sched_task_group, css.cgroup, kn, id);
	if (!key)
		return focus_of(p);
	old = bpf_map_lookup_elem(&groups, &key);
	if (old && old->epoch == epoch && now - old->at < NSEC_PER_MSEC)
		return old->focus;
	value.focus = focus_of(p);
	bpf_map_update_elem(&groups, &key, &value, BPF_ANY);
	return value.focus;
}

#define PREFIX(buf, text) (bpf_strncmp(buf, sizeof(text) - 1, text) == 0)

/* Match reaper descendants even when the main executable has changed
 * names. Never infer game membership from an arbitrary .exe suffix. */
static __noinline u8 game_traits(const struct task_struct *p)
{
	const struct task_struct *ancestor = p;
	char name[COMM_LEN] = {};
	u32 i;
	u8 flags = 0;

	bpf_for(i, 0, 12) {
		u32 id = BPF_CORE_READ(ancestor, tgid);
		u32 *gen;

		if (id <= 1)
			break;
		gen = bpf_map_lookup_elem(&game_roots, &id);
		if (gen && *gen == READ_ONCE(game_epoch)) {
			flags = GAME_TREE;
			break;
		}
		ancestor = BPF_CORE_READ(ancestor, real_parent);
		if (!ancestor)
			break;
	}
	const unsigned char *exe = BPF_CORE_READ(p, mm, exe_file, f_path.dentry, d_name.name);
	if (exe && bpf_probe_read_kernel_str(name, sizeof(name), exe) > 0 &&
	    (PREFIX(name, "FEXInterpreter") || PREFIX(name, "FEXLoader")))
		flags |= TRANSLATED;
	return flags;
}

/* Cache process-wide identity separately from per-thread behaviour. A
 * leader's birth timestamp distinguishes recycled PIDs. Recheck after exec. */
static __noinline void identify(const struct task_struct *p, task_ctx_t *tctx, u64 now)
{
	u32 id = p->tgid;
	struct process_info value = {
		.birth = BPF_CORE_READ(p, group_leader, start_boottime),
		.generation = READ_ONCE(game_epoch), .at = now,
		.exec_id = BPF_CORE_READ(p, group_leader, self_exec_id),
	};
	struct process_info *old = bpf_map_lookup_elem(&processes, &id);
	char name[COMM_LEN] = {};

	if (old && old->birth == value.birth && old->exec_id == value.exec_id &&
	    old->generation == value.generation &&
	    now - old->at < 250 * NSEC_PER_MSEC) {
		value = *old;
		if (old->hidden)
			old->hidden = false;
		if (old->foreground != (tctx->focus == FOCUS_FRONT))
			old->foreground = tctx->focus == FOCUS_FRONT;
	} else {
		u32 kind = urgent_process(p);

		value.urgent = kind;
		if (kind && kind <= NR_SCREEN)
			value.traits = SCREEN;
		value.foreground = tctx->focus == FOCUS_FRONT;
		if (READ_ONCE(gaming) && !value.urgent && READ_ONCE(have_roots))
			value.traits = game_traits(p);
		bpf_map_update_elem(&processes, &id, &value, BPF_ANY);
	}
	tctx->urgent = value.urgent;
	bool named = tctx->traits & NAMED;
	tctx->traits = value.traits;
	/* Names are only initial hints. Cache them beyond the focus interval. */
	if (READ_ONCE(gaming) && ((value.traits & GAME_TREE) || tctx->focus == FOCUS_FRONT) &&
	    named && (now >> 27) == (tctx->class_at >> 27)) {
		tctx->traits |= NAMED;
		return;
	}
	tctx->role = ORDINARY;
	if (!READ_ONCE(gaming) ||
	    (!(value.traits & GAME_TREE) && tctx->focus != FOCUS_FRONT))
		return;
	if (bpf_core_read_str(name, sizeof(name), &p->comm) <= 0)
		return;
	tctx->traits |= NAMED;
	if (PREFIX(name, "Shader") || PREFIX(name, "shader") || PREFIX(name, "Pipeline") ||
	    PREFIX(name, "FEXJIT") || PREFIX(name, "Compiling") ||
	    PREFIX(name, "dxvk-shader") || PREFIX(name, "dxvk-cache") ||
	    PREFIX(name, "vkd3d-disk"))
		tctx->role = BACKGROUND;
	else if (PREFIX(name, "Audio") || PREFIX(name, "FMOD") || PREFIX(name, "SDL_Audio"))
		tctx->role = AUDIO;
	else if (PREFIX(name, "Input") || PREFIX(name, "SDL_Input") || PREFIX(name, "HID"))
		tctx->role = INPUT;
	else if (PREFIX(name, "Render") || PREFIX(name, "RHIThread") ||
		 /* DXVK: replays the game's drawing, submits it, and tells the
		  * game a frame is done. VKD3D-Proton: the same for D3D12. */
		 PREFIX(name, "dxvk-cs") || PREFIX(name, "dxvk-submit") ||
		 PREFIX(name, "dxvk-queue") || PREFIX(name, "dxvk-frame") ||
		 PREFIX(name, "vkd3d_queue") || PREFIX(name, "vkd3d_fence") ||
		 PREFIX(name, "vkd3d-swapchain") ||
		 PREFIX(name, "vkQueue") || PREFIX(name, "GfxDevice"))
		tctx->role = RENDER;
	else if (p->pid == id || PREFIX(name, "GameThread"))
		tctx->role = MAIN;
	else if (PREFIX(name, "Physics") || PREFIX(name, "Job") || PREFIX(name, "Worker"))
		tctx->role = WORKER;
}
#undef PREFIX

/* KWin and Gamescope both present through DRM. Observe delivered events,
 * not a user-space frame timer. No dependency on a fixed refresh rate.
 * A long gap can also mean a static scene or VRR: treat it as pressure
 * for one interval only and relearn a sustained rate change. */
#include "presentation.bpf.h"

struct flip_timing flips[4];
u64 fallback_flip, ambiguous_until;
u32 fallback_period, fallback_pipe;
bool fallback_late;

/* The parts of the kernel's pending screen event read here. */
struct drm_event___tachi {
	u32 type;
} __attribute__((preserve_access_index));

struct drm_pending_event___tachi {
	struct drm_event___tachi *event;
	void *file_priv;
} __attribute__((preserve_access_index));

struct drm_event_vblank___tachi {
	u32 sequence;
} __attribute__((preserve_access_index));

struct drm_pending_vblank_event___tachi {
	struct drm_pending_event___tachi base;
	unsigned int pipe;
	union {
		struct drm_event_vblank___tachi vbl;
	} event;
} __attribute__((preserve_access_index));

/*
 * Every finished frame passes here, whichever driver shows it. Apple's sends
 * its events itself, past drm_crtc_send_vblank_event() and the kernel's
 * drm_vblank_event_delivered tracepoint.
 */
SEC("kprobe/drm_send_event_timestamp_locked")
int tachi_flip(struct pt_regs *ctx)
{
	struct drm_pending_vblank_event___tachi *e = (void *)ctx->regs[1];
	struct drm_event___tachi *event = BPF_CORE_READ(e, base.event);
	u32 pipe, seq;
	struct flip_timing *f;
	u64 now, delta;
	u32 period;

	/* 2 is DRM_EVENT_FLIP_COMPLETE. Other events are of other types. */
	if (!event || !BPF_CORE_READ(e, base.file_priv) || BPF_CORE_READ(event, type) != 2)
		return 0;
	pipe = BPF_CORE_READ(e, pipe);
	seq = BPF_CORE_READ(e, event.vbl.sequence);
	if (pipe >= ARRAY_SIZE(flips))
		return 0;
	f = &flips[pipe];
	now = bpf_ktime_get_ns();
	delta = now - f->last_ns;
	/* The same number again is the same frame. Drivers that do not count
	 * their frames number every one 0. */
	if (delta < 3000000 || (seq && seq == f->seq && delta < 40000000))
		return 0;
	f->seq = seq;
	period = f->period_ns;
	if (delta > 40000000) {
		f->period_ns = f->stable = f->late = 0;
	} else if (period && delta >= period * 7 / 8 && delta <= period * 9 / 8) {
		f->period_ns = (period * 7 + delta) / 8;
		f->stable = MIN(f->stable + 1, 4);
		f->late = 0;
	} else if (f->stable >= 3 && !f->late && delta > period * 3 / 2) {
		f->late = 1;
	} else {
		f->period_ns = delta;
		f->stable = f->late = 0;
	}
	WRITE_ONCE(f->last_ns, now);
	if (f->stable >= 3) {
		if (fallback_pipe != pipe && now - fallback_flip < 42000000)
			ambiguous_until = now + 100000000;
		fallback_pipe = pipe;
		fallback_period = f->period_ns;
		fallback_late = f->late;
		fallback_flip = now;
		have_flips = true;
	}
	return 0;
}

/* Stay in the monotonic clock domain here. scx_bpf_now() is a runqueue
 * clock and must not be subtracted from DRM timestamps. */
static __noinline bool near_flip(const task_ctx_t *tctx)
{
	u64 now = bpf_ktime_get_ns(), last = READ_ONCE(display_at);
	u32 period = READ_ONCE(display_period);
	u32 lead = READ_ONCE(submit_lead);

	if (display_generation != READ_ONCE(game_epoch) || now - last > 51000000 ||
	    now < READ_ONCE(conflict_until)) {
		if (now < READ_ONCE(ambiguous_until))
			return false;
		last = READ_ONCE(fallback_flip);
		period = READ_ONCE(fallback_period);
		lead = 0;
		if (READ_ONCE(fallback_late) && now - last < 1000000)
			return true;
	}
	u64 elapsed = now - last;
	if (period >= 3000000 && period <= 50000000 && elapsed <= period + 500000) {
		/* Estimate the remaining CPU burst, queue delay and display lead.
		 * Limit urgency to the last third of a frame even under overload. */
		u64 expected = tctx->typical_ns ? tctx->typical_ns : period / 6;
		u64 need = expected + (u64)tctx->queue_us * 1024 + lead;
		return elapsed + CLAMP(need, 500000ULL, period / 3) >= period;
	}
	return false;
}
