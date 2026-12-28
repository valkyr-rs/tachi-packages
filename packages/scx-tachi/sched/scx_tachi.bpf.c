/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2024 Andrea Righi <andrea.righi@linux.dev>
 * Copyright (c) 2026 The Tachi project
 *
 * scx_tachi is based on scx_bpfland 1.1.6 (sched-ext/scx 4c41df558).
 * Tachi's placement and priority policies follow the upstream notes.
 *
 * scx_bpfland: one queue per CPU, in which the task that runs next is the
 * one with the earliest virtual deadline among those that are owed service,
 * as in EEVDF.
 *
 * Each CPU has a virtual clock, which advances as its tasks run, by the time
 * they run over the weight of all the tasks runnable there at the time, see
 * advance(): it is the virtual time a task would be at had it received
 * exactly its share. A task's own virtual time advances by the time it ran
 * over its weight. The difference is its lag. A task behind the clock is
 * owed service and is eligible to run, and one ahead of it has had more than
 * its share.
 *
 * A task is queued with a deadline past its virtual time by what it asks
 * for, see task_request(). A CPU runs the eligible task with the earliest
 * deadline, so a task that used little of its share runs soon, and none can
 * run ahead of its share for long. The task whose slice ends is part of that
 * pick, and keeps the CPU while it wins it, see keep_running().
 *
 * The queues are EDQs in the arena (lib/edq): they keep the tasks in
 * deadline order and find the first eligible one, which a DSQ cannot. A
 * queued task is in the scheduler's custody, with its queue node in its task
 * context, until a CPU moves it to its local DSQ or the kernel takes it back
 * in ops.dequeue().
 *
 * Tasks are placed as the kernel's fair class places them, in outline. A
 * waking task looks for an idle CPU in the LLC of its last one, where its
 * cache is: a core that is idle as a whole first, then any idle CPU, and its
 * last CPU first either way. A forked task has no cache yet, and with
 * nothing idle in the LLC it starts on an idle CPU of the node or of the
 * machine.
 *
 * Two simple load balancers move tasks after that, both toward idle CPUs. A
 * pull balancer in ops.dispatch(): a CPU whose queue is empty steals from
 * the closest queue that has a task, in its LLC, then its node, then the
 * whole machine, see steal(). And an active balancer at the tick, for a task
 * that never sleeps and so is never placed again: its CPU moves it to a
 * whole idle core while its SMT sibling is busy, or to an idle CPU of a
 * better rank, in the LLC, see balance_target(). Neither balancer compares
 * loads, so nothing moves a task between two CPUs that both stay busy.
 *
 * A task that moves keeps its lag: its virtual time is restated in the clock
 * of the CPU it moved to. A task that sleeps keeps it too: it wakes as far
 * from the clock as it was when it went to sleep, so sleeping neither earns
 * service nor pays off what the task ran beyond its share.
 *
 * A task's deadline is its virtual time plus what it asks for, which is how
 * long it runs between two sleeps. A task that works for a moment and sleeps
 * again has an early deadline and, when it wakes beside a task that asks for
 * more, takes the CPU from it.
 *
 * A waking task is also let to borrow virtual time, which puts it ahead of
 * the tasks that stayed runnable, see borrow(). --no-vtime-borrowing turns
 * that off.
 *
 * Tachi Focus marks foreground and hidden app units with weights 200
 * and 25. Foreground, display/audio and their short wakeup chains get
 * earlier deadlines. Hidden status takes precedence over inherited urgency.
 * On battery or in a game, reserve the fastest cores for visible work
 * whenever a hidden task can legally run on a slower online CPU.
 *
 * Speed is independent of the power profile's placement order. Prefer
 * active clusters on remote idle searches. Charge service and virtual
 * clocks in units of work at the fastest CPU's capacity. --no-focus
 * disables these policies. Shared CPU state uses 128-byte cache lines.
 *
 * Each CPU asks the governor for the speed its work needs, see speed.h. The
 * kernel's own default for a scheduler that never asks is full speed.
 */
#include <scx/common.bpf.h>
#include <scx/percpu.bpf.h>
#include <lib/arena_map.h>
#include <lib/edq.h>
#include <lib/sdt_alloc.h>
#include "intf.h"
#include "bounds.h"
#include "speed.h"

#ifndef __BPF_FEATURE_ADDR_SPACE_CAST
#error "scx_bpfland requires a compiler with bpf_addr_space_cast support"
#endif

char _license[] SEC("license") = "GPL";

UEI_DEFINE(uei);

/* Tachi: wakes the loader when the scheduler ends, so it need not keep looking. */
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 65536);
} ended SEC(".maps");

/*
 * The verifier only associates a program with the arena if the program
 * loads the map itself. Reaching the arena through a pointer kept in a
 * global does not, so every program that touches arena memory says so.
 */
#define TOUCH_ARENA()	do { asm volatile("" :: "r"(&arena)); } while (0)

/* Tachi: the line size of Apple's caches, see the notes at the top. */
#define CACHE_LINE	128

/* The weight of a task at nice 0: virtual time is real time at it. */
#define NICE_0_WEIGHT	1024ULL
#define WEIGHT_IDLEPRIO	3ULL

#define SCHED_IDLE	5
#define MAX_RT_PRIO	100
#ifndef U32_MAX
#define U32_MAX		((u32)~0U)
#endif

/*
 * The tunables, one for each option of the loader, a time in microseconds
 * as _ns.
 */
const volatile u64 slice_ns = 1600ULL * NSEC_PER_USEC;
const volatile u64 lag_bound_ns = 10ULL * NSEC_PER_MSEC;
const volatile u64 min_granularity_ns = 100ULL * NSEC_PER_USEC;
const volatile u64 vtime_borrowing_ns = 20ULL * NSEC_PER_MSEC;
/*
 * How long a task may run on CPUs of a worse tier before it swaps places
 * with one on a CPU of the best tier, see rotate_due(); 0 for never.
 */
const volatile u64 rotate_ns;
const volatile bool no_asym_packing;
const volatile bool no_preempt;
const volatile bool no_eligibility;
const volatile bool no_vlag;
const volatile bool no_vtime_borrowing;
/* Tachi: no focus placement (for comparisons with BPFLand). */
const volatile bool no_focus;
/* Tachi: the loader ranked the slowest cores first (--powersave). */
const volatile bool tiers_reversed;
/* Online CPUs have a positive capacity, with 1024 for the fastest. */
const volatile u32 cpu_capacity[MAX_CPUS];
const volatile u32 slowest_capacity;
/* Tachi: how many LLCs, the groups of cores that sleep together. */
const volatile u32 nr_llcs;
/* Tachi: updated by the loader on power and game events. */
bool on_battery;
bool gaming;
bool live_saver, gpu_busy, heat_limited;
const volatile bool fixed_slice, fixed_granularity, fixed_credit;
u32 focus_epoch, game_epoch;

static bool saving(void)
{
	return tiers_reversed || READ_ONCE(live_saver);
}

/*
 * Whether the kernel finds a task by its scx tid, the loader set
 * SCX_OPS_TID_TO_TASK: a lookup that takes no reference. Without it a task
 * is found by its pid, which does.
 */
const volatile bool tid_lookup;

/*
 * Count for the statistics: the loader sets it with --stats or --monitor. It
 * is a constant once the scheduler is loaded, so without them the counting
 * is not in the program at all.
 */
const volatile bool stats_enabled;

/*
 * The topology, from the loader. The CPUs of each LLC, node and core are
 * listed in @llc_cpus, @node_cpus and @core_cpus, from the base of the
 * domain for its length.
 */
const volatile bool smt_enabled;
const volatile bool primary_all = true;
const volatile bool primary_cpus[MAX_CPUS];
const volatile u32 nr_cpus = 1;
const volatile s32 cpu_llc[MAX_CPUS];
const volatile s32 cpu_node[MAX_CPUS];
const volatile s32 cpu_core[MAX_CPUS];
const volatile u32 llc_base[MAX_CPUS];
const volatile u32 llc_len[MAX_CPUS];
const volatile u32 node_base[MAX_CPUS];
const volatile u32 node_len[MAX_CPUS];
const volatile u32 core_base[MAX_CPUS];
const volatile u32 core_len[MAX_CPUS];
const volatile u16 llc_cpus[MAX_CPUS];
const volatile u16 node_cpus[MAX_CPUS];
const volatile u16 core_cpus[MAX_CPUS];
/* The bit of each CPU in the queued mask, see queued_mask. */
const volatile u32 cpu_queued_bit[MAX_CPUS];

/*
 * The CPUs' ranks, as the loader set them between load and attach: the lower
 * the tier, the more a task is better off on the CPU. They come from the
 * kernel's packing priorities where it ranks the CPUs, SD_ASYM_PACKING, else
 * from the CPUs' capacities where those differ, as on a machine with big and
 * little cores. @llc_place_tier is the best tier of each LLC. @cpus_ranked
 * says whether the CPUs rank at all.
 */
u32 place_tier[MAX_CPUS];
u32 llc_place_tier[MAX_CPUS];
u32 nr_place_tiers;
/* How many CPUs fastest_core() is true for. */
u32 fast_count;
bool cpus_ranked;

/* The most packing tiers the ranked pick tells apart. */
#define MAX_TIERS	8

/*
 * What the scheduler keeps per CPU, in the arena.
 */
struct cpu_ctx {
	/* The CPU's queue. */
	struct scx_edq edq;
	/* When to look for a task that has waited too long, see move_overdue(). */
	u32 look_at;
	/*
	 * The CPU's virtual clock, on a cache line of its own: the queue's
	 * lock is written by every CPU that steals from it or queues on it.
	 */
	u64 clock __attribute__((aligned(CACHE_LINE)));
	/*
	 * When the clock was last brought up to date, and whether a task
	 * has been running here since, see advance().
	 */
	u64 clock_at;
	/* The weights of the runnable tasks whose home this is. */
	u64 load;
	/*
	 * The request and the virtual deadline of the task running here:
	 * what a waking task has to beat to take the CPU.
	 */
	u64 running_request;
	u64 running_deadline;
	/* From when the task running here may be preempted. */
	u64 preempt_after;
	bool busy;
	/* The task running here asks for a whole slice, see long_running(). */
	bool long_run;
	bool protected_run;
	/* The task running here is the last to interrupt, see goes_first(). */
	bool first;
	bool parallel;
	/* Is the task running here worth a faster core, see worth_a_call()? */
	u8 climbs;
	/* Tachi: the CPU's capacity, see the notes at the top. */
	u16 cap;
	/*
	 * A task is queued here to take the CPU at the end of the running
	 * task's slice, see rotation_target().
	 */
	u32 rotate_pending;
	/* The idle fast CPU that calls for that task, plus 1, see call_up(). */
	u32 called_by;
	/*
	 * Since when the task running here has run on CPUs of the best tier
	 * without sleeping, 0 for none: when it may swap places with a task
	 * on a worse CPU, see rotation_target().
	 */
	u64 running_upper_at;
	/* Where a steal of this CPU's is in the queue it scans, see steal_from(). */
	struct scx_edq_cursor cursor;
	/* When the task running here should be done by itself, 0 if it won't be
	 * within its slice, which ends at a tick and up to one late. */
	u64 finish_at;
	u64 reserved_until;
	/*
	 * Tachi: the speed asked for here, when work last needed it, the share
	 * of its time the CPU works and since when that is counted, and
	 * whether it is idle. Times are in units of 1024 ns.
	 */
	u32 perf_at;
	u32 used_at;
	union {
		struct {
			u16 used;
			u16 perf;
		};
		u32 used_perf; /* both at once, for speed_rest() */
	};
	bool resting;
	/* A real-time task took the CPU from what ran here: nothing can interrupt it. */
	bool held;
	/* The slow CPU that left a task in this queue, plus 1, see better_left(). */
	u16 left_by;
} __attribute__((aligned(CACHE_LINE)));

_Static_assert(sizeof(struct cpu_ctx) == 2 * CACHE_LINE, "a queue's line and a clock's line");

typedef struct cpu_ctx __arena cpu_ctx_t;

static cpu_ctx_t *cpu_ctxs;

/*
 * Custody of a queued task: whether its node is in an EDQ, being moved to a
 * local DSQ by a CPU, or neither.
 */
enum task_state {
	TASK_NONE,
	TASK_ENQUEUED,
	TASK_DISPATCHING,
};

/*
 * What the scheduler keeps per task, in the arena. The EDQ node comes first,
 * so that a node popped from a queue is the task's context.
 */
struct task_ctx {
	struct scx_edq_task node;
	/* The task's scx tid or pid, for the CPU that pops its node. */
	u64 id;
	/* The CPU whose queue the node is in, see enum task_state. */
	s16 queued_on;
	/* It wakes in a frame with time to spare: it interrupts nobody, see on_time(). */
	bool patient;
	/* How many frames in a row it had time to spare. */
	u8 paced;
	/*
	 * The affinity of the task when it was queued: whether only its CPU
	 * can run it, or every CPU can. A steal decides on these without
	 * looking the task up.
	 */
	bool pinned;
	bool all_cpus;
	u16 last_cpu;
	u32 state;
	/* What the task is dispatched with once popped. */
	u32 slice; /* --slice-us allows at most one second. */
	u32 moved_us;
	/* When it last woke another task, or, while it sleeps, went to sleep. */
	u32 woke_us;
	u64 enq_flags;
	/* The task's virtual time, in the clock of its home CPU. */
	u64 vtime;
	/*
	 * The CPU whose clock @vtime is in, and whose load counts the task
	 * while it is runnable.
	 */
	s16 home;
	/*
	 * The idle CPU ops.tick() found the task better off on, plus 1, for
	 * its next enqueue to move it to; 0 for none.
	 */
	s16 target;
	/* When the task began its frame, see on_time(). */
	u32 frame_us;
	/* The weight the home's load counts the task with, 0 while not runnable. */
	u32 counted; /* nice weights fit in 17 bits */
	u32 class_epoch;
	/*
	 * The task's lag when it stopped being runnable, how far behind its
	 * home's clock it was, negative if ahead: where it is put back when
	 * it is runnable again.
	 */
	u64 vlag;
	/* When the task last got a CPU. */
	u64 started_at;
	/*
	 * What the task has run since it last slept, and the average of that
	 * over its past sleeps: how long it runs at a time.
	 */
	u64 burst;
	u32 burst_avg; /* at most a slice */
	/*
	 * How many times in a row it slept right after it woke another task,
	 * whether it left its CPU to one since it got it, and whether it was
	 * left one itself. See left_to().
	 */
	u8 gives;
	bool gave, given;
	/* It is queued to swap onto a better CPU: worse ones leave it. */
	bool rotating;
	u8 role;
	u8 traits;
	u8 short_runs;
	/* How long it slept before its frame, in units of 131072 ns. */
	u8 spare;
	u32 work_ns; /* a whole burst's capacity-scaled service, averaged */
	/*
	 * Tachi: the task's app in front, hidden or neither, and whether it
	 * draws the screen or plays sound, as of @class_at; and until when a
	 * wakeup by an urgent task makes it urgent too.
	 */
	u64 class_at;
	u64 chain_until;
	u8 focus;
	bool urgent;
	bool frame;
	u8 depth;
	/* Elapsed runtime is independent of capacity-scaled service. */
	u32 elapsed_ns, typical_ns, queue_us, wake_us;
	u32 producer_us, peer, last_wake;
	u16 near_cpu;
	/* The fast CPU it is to take over, plus 1; 0 for none. See outranked(). */
	u16 takes;
	u8 producer, cadence, fanout, frame_hits;
	/*
	 * The rest is only used for statistics or with --rotate-us, so it is
	 * kept off the lines above.
	 */
	/* Confirm a tick migration only when the task reaches its destination. */
	u16 move_to;
	u16 move_from;
	/*
	 * Since when the task has run on CPUs of a worse tier than the best
	 * of their LLC, 0 if it is on one of the best: when it is due to
	 * swap places with a task there, see rotate_due().
	 */
	u64 lower_at;
	/*
	 * Since when the task has run on CPUs of the best tier of their LLC
	 * without sleeping, 0 if it is on a worse one or slept since.
	 */
	u64 upper_at;
	/* The CPU of the best tier it swaps onto, plus 1; 0 for none. */
	s32 rotate_to;
};

_Static_assert(__builtin_offsetof(struct task_ctx, move_to) <= 2 * CACHE_LINE,
	       "the fields used at every switch fit in two cache lines");

/*
 * What changes at nearly every switch in a game, on a cache line of its own:
 * beside the core ranking and the settings, each change would make every CPU
 * fetch those again.
 */
struct {
	u32 parallel; /* game workers running on the fastest cores */
	u64 backlog_until; /* scheduler clock, separate from display timestamps */
} __attribute__((aligned(CACHE_LINE))) game_line;
#define active_parallel (game_line.parallel)
#define backlog_until (game_line.backlog_until)
u32 energy_cost[MAX_CPUS]; /* relative cost per work unit at the sampled OPP */
u32 work_rate[MAX_CPUS];

typedef struct task_ctx __arena task_ctx_t;

static struct scx_allocator task_ctx_allocator;

struct task_ctx_ref {
	task_ctx_t *tctx;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx_ref);
} task_ctx_stor SEC(".maps");

/*
 * The cpumasks of the LLCs and nodes, for the kernel's idle CPU picks, and
 * a scratch mask per CPU for a pick restricted by a task's affinity.
 */
struct mask_slot {
	struct bpf_cpumask __kptr *mask;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__type(key, u32);
	__type(value, struct mask_slot);
	__uint(max_entries, 1);
} primary_masks SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__type(key, u32);
	__type(value, struct mask_slot);
	__uint(max_entries, MAX_CPUS);
} llc_masks SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__type(key, u32);
	__type(value, struct mask_slot);
	__uint(max_entries, MAX_CPUS);
} node_masks SEC(".maps");

/* The CPUs of each packing tier of each LLC, at LLC * MAX_TIERS + tier. */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__type(key, u32);
	__type(value, struct mask_slot);
	__uint(max_entries, MAX_CPUS * MAX_TIERS);
} tier_masks SEC(".maps");

/* Tachi: the CPUs of each packing tier across the whole machine. */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__type(key, u32);
	__type(value, struct mask_slot);
	/* Last entry holds all online CPUs below the fastest tier. */
	__uint(max_entries, MAX_TIERS + 1);
} all_tier_masks SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__type(key, u32);
	__type(value, struct mask_slot);
	__uint(max_entries, 1);
} scratch_masks SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__type(key, u32);
	__type(value, struct counters);
	__uint(max_entries, 1);
} counters_stor SEC(".maps");

/*
 * One bit per CPU whose queue holds at least one task, so that a CPU looking
 * for work to steal looks at the queues worth a look only. It is a hint: a
 * bit left set is cleared by the first CPU that finds the queue empty.
 *
 * The bits change whenever a queue fills or empties, and every change costs
 * a cache miss to the CPUs that read the line. So the bits of each LLC begin
 * on a cache line of their own, which nothing else shares, where the loader
 * finds lines enough for that.
 */
static u64 queued_mask[QUEUED_WORDS] __attribute__((aligned(CACHE_LINE)));

/*
 * Whether each LLC may have a core idle as a whole: set when a core goes
 * idle, cleared by a search that finds none, see pick_idle(). Away from the
 * read-mostly globals, as the queued mask is.
 */
static u8 llc_idle_cores[MAX_CPUS] __attribute__((aligned(CACHE_LINE)));

/*
 * How many CPUs run a task that asks for a whole slice, one that does not
 * sleep. The search for a CPU to take has something to find only when one
 * does, and reads this first, see preempt_target(). Only a CPU that runs
 * such a task writes it, when the task starts and when it stops. It has a
 * cache line of its own, as the queued mask does.
 */
static struct {
	u64 nr;
} __attribute__((aligned(CACHE_LINE))) long_line;
#define nr_long (long_line.nr)

/* fair.c's sched_prio_to_weight[]. */
static const u32 prio_to_weight[40] = {
	88761, 71755, 56483, 46273, 36291,
	29154, 23254, 18705, 14949, 11916,
	9548, 7620, 6100, 4904, 3906,
	3121, 2501, 1991, 1586, 1277,
	1024, 820, 655, 526, 423,
	335, 272, 215, 172, 137,
	110, 87, 70, 56, 45,
	36, 29, 23, 18, 15,
};

#define COUNT(field) do {						\
	if (stats_enabled) {						\
		u32 __key = 0;						\
		struct counters *__c =					\
			bpf_map_lookup_elem(&counters_stor, &__key);	\
		if (__c)						\
			__c->field++;					\
	}								\
} while (0)

static __always_inline bool cpu_valid(s32 cpu)
{
	return cpu >= 0 && (u32)cpu < nr_cpus;
}

/*
 * The context of @cpu. The index is masked, not only compared: the verifier
 * loses the bounds of a compared index that the compiler spills and
 * reloads.
 */
static __always_inline cpu_ctx_t *cpu_ctx(s32 cpu)
{
	TOUCH_ARENA();
	if (!cpu_valid(cpu) || !cpu_ctxs)
		return NULL;
	return &cpu_ctxs[(u32)cpu & (MAX_CPUS - 1)];
}

static __always_inline u32 idx(s32 v)
{
	return (u32)v & (MAX_CPUS - 1);
}

/*
 * The context of a task. ops.enable() caches its address in the task's
 * dsq_vtime, which no DSQ of the scheduler orders by, and the kernel clears
 * it before ops.exit_task(). Task storage covers the windows before enable
 * and after disable.
 */
static __always_inline task_ctx_t *try_lookup_task_ctx(const struct task_struct *p)
{
	struct task_ctx_ref *ref;
	u64 ptr;

	TOUCH_ARENA();
	ptr = p->scx.dsq_vtime;
	if (likely(ptr))
		return (task_ctx_t *)ptr;
	ref = bpf_task_storage_get(&task_ctx_stor, (struct task_struct *)p, 0, 0);
	return ref ? ref->tctx : NULL;
}

/*
 * The id a task is found by, see find_task(): its scx tid where the kernel
 * looks tasks up by it, its pid otherwise.
 */
static u64 task_id(const struct task_struct *p)
{
	if (tid_lookup && bpf_core_field_exists(p->scx.tid))
		return p->scx.tid;
	return p->pid;
}

/*
 * The task of @id, which put_task() lets go of. With the tid the pointer
 * holds for the RCU read section the callback runs in, and takes no
 * reference: a pid lookup takes one, two atomics on the task.
 */
static struct task_struct *find_task(u64 id)
{
	if (tid_lookup && bpf_ksym_exists(scx_bpf_tid_to_task))
		return scx_bpf_tid_to_task(id);
	return bpf_task_from_pid(id);
}

static void put_task(struct task_struct *p)
{
	if (!tid_lookup || !bpf_ksym_exists(scx_bpf_tid_to_task))
		bpf_task_release(p);
}

/* The task's weight, as fair.c's: sched_prio_to_weight[] by static priority. */
static u64 task_weight(const struct task_struct *p)
{
	s32 prio;

	if (p->policy == SCHED_IDLE)
		return WEIGHT_IDLEPRIO;
	prio = p->static_prio - MAX_RT_PRIO;
	if (prio < 0 || prio >= 40)
		return NICE_0_WEIGHT;
	return prio_to_weight[prio];
}

/* @value of service at nice 0, in the task's virtual time. */
static u64 scale_inverse(const struct task_struct *p, u64 value)
{
	u64 weight = task_weight(p);

	return weight ? value * NICE_0_WEIGHT / weight : value;
}

static bool is_pinned(const struct task_struct *p)
{
	return p->nr_cpus_allowed == 1 || is_migration_disabled(p);
}

static bool is_restricted(const struct task_struct *p)
{
	return p->nr_cpus_allowed < nr_cpus;
}

static const struct cpumask *primary_mask(void)
{
	u32 key = 0;
	struct mask_slot *slot = bpf_map_lookup_elem(&primary_masks, &key);

	return slot ? (const struct cpumask *)slot->mask : NULL;
}

/* Affinity and migration constraints take precedence over the primary domain. */
static bool uses_primary(const struct task_struct *p)
{
	const struct cpumask *mask;

	if (primary_all || is_pinned(p))
		return false;
	mask = primary_mask();
	return mask && bpf_cpumask_intersects(p->cpus_ptr, mask);
}

/*
 * May @p run on @cpu, under its affinity and the primary domain? A task
 * allowed everywhere needs no look at its mask. One whose migration is
 * disabled may run on its own CPU only, whatever its mask says.
 */
static bool allowed(const struct task_struct *p, s32 cpu)
{
	if (is_migration_disabled(p))
		return cpu == scx_bpf_task_cpu(p);
	if (is_restricted(p) && !bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
		return false;
	return primary_all || primary_cpus[idx(cpu)] || !uses_primary(p);
}

/* Pick a queue home without claiming an idle CPU: primary CPUs may be busy. */
static s32 queue_home(const struct task_struct *p, s32 prev)
{
	const struct cpumask *mask;
	s32 cpu;

	if (primary_all || allowed(p, prev))
		return prev;
	mask = primary_mask();
	if (mask && uses_primary(p)) {
		cpu = bpf_cpumask_any_and_distribute(p->cpus_ptr, mask);
		if (cpu_valid(cpu))
			return cpu;
	}
	cpu = bpf_cpumask_any_distribute(p->cpus_ptr);
	if (cpu_valid(cpu))
		return cpu;
	return prev;
}

/*
 * The shortest request a task is given: tasks that run for less at a time
 * are all served alike, and none of them preempts another.
 */
static u64 min_request(void)
{
	return slice_ns / 8;
}

/*
 * What the task asks for at a time: how long it runs between two sleeps, by
 * its average over the past ones and by what it has run since the last, no
 * less than the shortest request and no more than a slice.
 */
static u64 task_request(const task_ctx_t *tctx)
{
	u64 burst = MAX(tctx->burst, tctx->burst_avg);

	return CLAMP(burst, min_request(), slice_ns);
}

/* Sample once at dispatch. Both virtual clocks use the same scale until
 * stopping, including intermediate updates while a task is running. */
static u32 work_scale(s32 cpu)
{
	u32 cap = cpu_capacity[idx(cpu)];

	if (!cap || !bpf_ksym_exists(scx_bpf_cpuperf_cur))
		return cap;
	u32 freq = scx_bpf_cpuperf_cur(cpu);
	if (!freq || freq >= 1024)
		return cap;
	return MAX(1U, cap * freq / 1024);
}

/*
 * Tachi: the speed each CPU asks the governor for, see speed.h. The governor
 * follows the highest of a cluster, its idle CPUs' included. So a CPU asks for
 * more as soon as a task that needs it starts, and for less at the tick or,
 * once idle, from a timer, which only runs while an idle CPU still asks.
 */
struct speed_timer {
	struct bpf_timer timer;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__type(key, u32);
	__type(value, struct speed_timer);
	__uint(max_entries, 1);
} speed_timers SEC(".maps");

static u32 speed_timer_set;

static bool speed_known(void)
{
	return !no_focus && bpf_ksym_exists(scx_bpf_cpuperf_set);
}

/* The governor counts in parts of the fastest CPU of the machine. */
static void speed_send(s32 cpu, u32 perf)
{
	u32 cap = cpu_capacity[idx(cpu)];

	scx_bpf_cpuperf_set(cpu, MIN(perf * (cap ? cap : 1024) / 1024, SPEED_FULL));
}

static u32 speed_hold(void)
{
	return READ_ONCE(gaming) && !saving() && !READ_ONCE(heat_limited) ?
	       SPEED_HOLD_GAME : SPEED_HOLD;
}

static void speed_timer_start(void)
{
	u32 key = 0;
	struct speed_timer *t;

	if (READ_ONCE(speed_timer_set) || __sync_val_compare_and_swap(&speed_timer_set, 0, 1))
		return;
	t = bpf_map_lookup_elem(&speed_timers, &key);
	if (!t || bpf_timer_start(&t->timer, (u64)(speed_hold() + SPEED_HOLD) << 10, 0))
		WRITE_ONCE(speed_timer_set, 0);
}

/* The idle CPUs whose work ended a while ago ask for nothing any more. */
static int speed_rest(void *map, int *key, struct bpf_timer *timer)
{
	u32 stamp = scx_bpf_now() >> 10, hold = speed_hold();
	bool again = false;
	s32 cpu;

	TOUCH_ARENA();
	WRITE_ONCE(speed_timer_set, 0);
	bpf_for(cpu, 0, nr_cpus) {
		cpu_ctx_t *c = cpu_ctx(cpu);
		u32 old, asked;

		if (!c || !cpu_capacity[idx(cpu)] || !READ_ONCE(c->resting))
			continue;
		old = READ_ONCE(c->used_perf);
		asked = old & ~0xffffU; /* the speed, in the upper half */
		if (!asked)
			continue;
		if ((s32)(stamp - READ_ONCE(c->perf_at)) <= (s32)hold) {
			again = true;
			continue;
		}
		/* It started to work in between: what it asked for stands, and so
		 * does what it did not ask for again as it had it already. */
		if (__sync_val_compare_and_swap(&c->used_perf, old, old & 0xffff) != old)
			continue;
		speed_send(cpu, 0);
		if (!READ_ONCE(c->resting)) {
			old = READ_ONCE(c->used_perf);
			if (!(old >> 16))
				__sync_val_compare_and_swap(&c->used_perf, old, old | asked);
			speed_send(cpu, READ_ONCE(c->perf));
			again = true; /* it may rest again by now */
		}
	}
	if (again)
		speed_timer_start();
	return 0;
}

static void speed_count(cpu_ctx_t *c, u32 stamp, bool worked)
{
	if ((s32)(stamp - c->used_at) <= 0)
		return;
	c->used = speed_used(c->used, stamp - c->used_at, worked);
	c->used_at = stamp;
}

/*
 * Make @to the task's home, keeping its lag: its virtual time is as far from
 * the new clock as it was from the old, and its weight moves to the new
 * load.
 */
static void rehome(task_ctx_t *tctx, s32 to)
{
	cpu_ctx_t *old, *new;
	u64 lag, weight;

	if (tctx->home == to)
		return;
	old = cpu_ctx(tctx->home);
	new = cpu_ctx(to);
	if (!old || !new)
		return;
	lag = old->clock - tctx->vtime;
	tctx->vtime = new->clock - lag;
	weight = tctx->counted;
	if (weight) {
		__sync_fetch_and_sub(&old->load, weight);
		__sync_fetch_and_add(&new->load, weight);
	}
	tctx->home = to;
}

/*
 * Topology.
 */
static s32 llc_of(s32 cpu)
{
	return cpu_valid(cpu) ? cpu_llc[idx(cpu)] : 0;
}

static s32 node_of(s32 cpu)
{
	return cpu_valid(cpu) ? cpu_node[idx(cpu)] : 0;
}

static u32 tier_of(s32 cpu)
{
	return cpu_valid(cpu) ? place_tier[idx(cpu)] : 0;
}

static u32 llc_tier_of(s32 cpu)
{
	return llc_place_tier[idx(llc_of(cpu))];
}

/* Does the node of @cpu hold CPUs its LLC does not? */
static bool node_widens(s32 cpu)
{
	return llc_len[idx(llc_of(cpu))] != node_len[idx(node_of(cpu))];
}

/* Does the machine hold CPUs the node of @cpu does not? */
static bool all_widens(s32 cpu)
{
	return node_len[idx(node_of(cpu))] != nr_cpus;
}

static const struct cpumask *llc_mask(s32 cpu)
{
	u32 key = idx(llc_of(cpu));
	struct mask_slot *slot = bpf_map_lookup_elem(&llc_masks, &key);

	return slot ? cast_mask(slot->mask) : NULL;
}

static const struct cpumask *node_mask(s32 cpu)
{
	u32 key = idx(node_of(cpu));
	struct mask_slot *slot = bpf_map_lookup_elem(&node_masks, &key);

	return slot ? cast_mask(slot->mask) : NULL;
}

/*
 * Does placement follow a ranking of the CPUs? There is one where the kernel
 * ranks them, SD_ASYM_PACKING, as on a hybrid x86 machine with performance
 * and efficiency cores, or where their capacities differ, as on a machine
 * with big and little cores.
 */
static bool packing(void)
{
	return !no_asym_packing && cpus_ranked;
}

/*
 * Idle CPUs.
 *
 * A pick claims the CPU it returns: it clears its idle state, so that no
 * other CPU picks it too.
 */
static bool claim(s32 cpu)
{
	return scx_bpf_test_and_clear_cpu_idle(cpu);
}

/* Is the core of @cpu idle as a whole? */
static bool core_idle(s32 cpu)
{
	const struct cpumask *smt;
	bool ret;

	if (!smt_enabled)
		return true;
	smt = scx_bpf_get_idle_smtmask();
	ret = bpf_cpumask_test_cpu(cpu, smt);
	scx_bpf_put_idle_cpumask(smt);

	return ret;
}

/* Claim an idle CPU of @scope that @p may run on, of a whole idle core if @whole. */
static s32 pick_in(const struct task_struct *p, const struct cpumask *scope,
		   bool whole)
{
	u64 flags = whole ? SCX_PICK_IDLE_CORE : 0;
	struct mask_slot *slot;
	struct bpf_cpumask *tmp;
	u32 key = 0;
	bool primary = uses_primary(p);

	if (!scope)
		return -EBUSY;
	if (!is_restricted(p) && !is_pinned(p) && !primary)
		return scx_bpf_pick_idle_cpu(scope, flags);

	slot = bpf_map_lookup_elem(&scratch_masks, &key);
	if (!slot)
		return -EBUSY;
	tmp = slot->mask;
	if (!tmp)
		return -EBUSY;
	bpf_cpumask_and(tmp, scope, p->cpus_ptr);
	if (primary) {
		const struct cpumask *mask = primary_mask();

		if (!mask)
			return -EBUSY;
		bpf_cpumask_and(tmp, cast_mask(tmp), mask);
	}

	return scx_bpf_pick_idle_cpu(cast_mask(tmp), flags);
}

/*
 * Claim an idle CPU of a whole idle core if @whole, any idle CPU otherwise,
 * for @p in the LLC of @prev: @prev itself if it will do, where the task's
 * cache is, then its SMT siblings, then the rest of the LLC.
 */
static s32 pick_near(const struct task_struct *p, s32 prev, bool whole)
{
	u32 i, base, len;

	if (allowed(p, prev) && (!whole || core_idle(prev)) && claim(prev))
		return prev;

	if (!whole && smt_enabled && cpu_valid(prev)) {
		base = core_base[idx(cpu_core[idx(prev)])];
		len = core_len[idx(cpu_core[idx(prev)])];
		bpf_for(i, 0, len) {
			s32 cpu = core_cpus[idx(base + i)];

			if (cpu != prev && allowed(p, cpu) && claim(cpu))
				return cpu;
		}
	}

	return pick_in(p, llc_mask(prev), whole);
}

/*
 * Is @cpu an idle CPU that @p may run on, with its core idle as a whole if
 * @whole? @idle and @smt are the kernel's idle masks.
 */
static bool fits(const struct task_struct *p, s32 cpu, bool whole,
		 const struct cpumask *idle, const struct cpumask *smt)
{
	return bpf_cpumask_test_cpu(cpu, idle) &&
	       (!whole || bpf_cpumask_test_cpu(cpu, smt)) && allowed(p, cpu);
}

static const struct cpumask *tier_mask(s32 cpu, u32 tier)
{
	u32 key = idx(llc_of(cpu)) * MAX_TIERS + (tier & (MAX_TIERS - 1));
	struct mask_slot *slot = bpf_map_lookup_elem(&tier_masks, &key);

	return slot ? cast_mask(slot->mask) : NULL;
}

/*
 * pick_near() where the CPUs rank: claim an idle CPU of the LLC of @prev of
 * the tier the kernel prefers most, one tier at a time, @prev first within
 * its own tier, since that is where the task's cache is. A task that sleeps
 * often takes @prev before any tier when it is idle.
 */
static __noinline s32 pick_ranked(const struct task_struct *p, s32 prev, bool whole)
{
	u32 t, own = tier_of(prev), nr = CLAMP(nr_place_tiers, 1, MAX_TIERS);
	task_ctx_t *tctx = try_lookup_task_ctx(p);
	s32 cpu;

	/*
	 * A task that sleeps often fits any tier: its last CPU, if idle, has
	 * just gone idle and wakes up at once, where one idle for longer may
	 * be in a deep state.
	 */
	if (tctx && task_request(tctx) < slice_ns && allowed(p, prev) &&
	    (!whole || core_idle(prev)) && claim(prev))
		return prev;

	bpf_for(t, 0, nr) {
		if (t == own && allowed(p, prev) &&
		    (!whole || core_idle(prev)) && claim(prev))
			return prev;
		cpu = pick_in(p, tier_mask(prev, t), whole);
		if (cpu >= 0)
			return cpu;
	}

	return -EBUSY;
}

/*
 * Tachi: focus placement, see the notes at the top.
 */
enum focus {
	FOCUS_NORMAL,
	FOCUS_FRONT,
	FOCUS_HIDDEN,
};

/* The CPU weights tachi-focusd gives an app's unit. */
#define FOCUS_WEIGHT_FRONT	200
#define FOCUS_WEIGHT_HIDDEN	25
/*
 * How far up from a task's own cgroup to look for its app's unit: an app's
 * own sub-groups (a browser's) sit below it. The unit is at depth 5 of the
 * hierarchy, so 8 levels reach it from 3 levels of sub-groups and more.
 */
#define FOCUS_DEPTH		8
#define APP_SLICE		"app.slice"

/* Is @tg's cgroup named app.slice? */
static bool is_app_slice(struct task_group *tg)
{
	/* One byte more, so that a longer name reads as longer. */
	char name[sizeof(APP_SLICE) + 1] = {};
	const char *kn_name;
	u32 i;

	kn_name = BPF_CORE_READ(tg, css.cgroup, kn, name);
	if (!kn_name ||
	    bpf_probe_read_kernel_str(name, sizeof(name), kn_name) != sizeof(APP_SLICE))
		return false;
	bpf_for(i, 0, sizeof(APP_SLICE)) {
		if (name[i] != APP_SLICE[i])
			return false;
	}

	return true;
}

/*
 * The app @p belongs to: in front, hidden or neither. That is the weight of
 * its app's unit, the first cgroup on the way up whose parent is the user's
 * app.slice, where tachi-focusd sets it: 200 or 25, the default otherwise.
 * Nothing else counts, so a service or an app's own sub-group with another
 * weight is placed as BPFLand places it. A cgroup is looked at by name only
 * where its weight is one tachi-focusd sets.
 */
static int focus_of(const struct task_struct *p)
{
	struct task_group *tg, *parent;
	u32 i, weight;

	if (!bpf_core_field_exists(((struct task_group *)0)->scx))
		return FOCUS_NORMAL;
	tg = BPF_CORE_READ(p, sched_task_group);
	bpf_for(i, 0, FOCUS_DEPTH) {
		if (!tg)
			break;
		parent = BPF_CORE_READ(tg, parent);
		if (!parent)
			break;
		weight = BPF_CORE_READ(tg, scx.weight);
		if ((weight == FOCUS_WEIGHT_FRONT || weight == FOCUS_WEIGHT_HIDDEN) &&
		    is_app_slice(parent))
			return weight == FOCUS_WEIGHT_FRONT ? FOCUS_FRONT : FOCUS_HIDDEN;
		tg = parent;
	}

	return FOCUS_NORMAL;
}

static const struct cpumask *all_tier_mask(u32 tier)
{
	u32 key = tier & (MAX_TIERS - 1);
	struct mask_slot *slot = bpf_map_lookup_elem(&all_tier_masks, &key);

	return slot ? cast_mask(slot->mask) : NULL;
}

/*
 * The rank (place tier) of the @speed-th fastest tier, 0 the fastest: the
 * loader ranks the slowest first in power saving.
 */
static u32 tier_by_speed(u32 speed, u32 nr)
{
	return tiers_reversed ? nr - 1 - speed : speed;
}

/* The speed rank of place tier @t, 0 the fastest. */
static u32 speed_of_tier(u32 t, u32 nr)
{
	return tiers_reversed ? nr - 1 - t : t;
}

static const struct cpumask *llc_tier_mask(u32 llc, u32 tier)
{
	u32 key = idx(llc) * MAX_TIERS + (tier & (MAX_TIERS - 1));
	struct mask_slot *slot = bpf_map_lookup_elem(&tier_masks, &key);

	return slot ? cast_mask(slot->mask) : NULL;
}

static const struct cpumask *llc_mask_of(u32 llc)
{
	u32 key = idx(llc);
	struct mask_slot *slot = bpf_map_lookup_elem(&llc_masks, &key);

	return slot ? cast_mask(slot->mask) : NULL;
}

/* The most LLCs the search that keeps sleeping groups asleep tells apart. */
#define AWAKE_LLCS	64

/*
 * Claim an idle CPU of tier @t for @p: @prev, the LLC of @prev, then the
 * other LLCs, those with a CPU at work first, so that a group of cores that
 * is asleep stays asleep while an awake one has room; then anywhere.
 */
static s32 pick_in_tier(const struct task_struct *p, s32 prev, u32 t)
{
	const struct cpumask *idle, *m;
	u64 asleep = 0, candidates = 0;
	u32 l, pass, own = idx(llc_of(prev)), n = MIN(nr_llcs, AWAKE_LLCS);
	s32 cpu;

	if (tier_of(prev) == t && allowed(p, prev) && claim(prev))
		return prev;
	cpu = pick_in(p, tier_mask(prev, t), false);
	if (cpu >= 0)
		return cpu;

	if (n > 1) {
		idle = scx_bpf_get_idle_cpumask();
		bpf_for(l, 0, n) {
			if (l == own)
				continue;
			m = llc_tier_mask(l, t);
			if (!m || !bpf_cpumask_intersects(m, idle))
				continue;
			candidates |= 1ULL << l;
			m = llc_mask_of(l);
			if (m && bpf_cpumask_subset(m, idle))
				asleep |= 1ULL << l;
		}
		scx_bpf_put_idle_cpumask(idle);
		if (!candidates && n == nr_llcs)
			return -EBUSY;
		bpf_for(pass, 0, 2) {
			bpf_for(l, 0, n) {
				if (!(candidates & (1ULL << l)) ||
				    !!(asleep & (1ULL << l)) != (pass == 1))
					continue;
				cpu = pick_in(p, llc_tier_mask(l, t), false);
				if (cpu >= 0)
					return cpu;
			}
		}
	}

	/* All covered clusters were already searched. */
	if (n == nr_llcs)
		return -EBUSY;
	return pick_in(p, all_tier_mask(t), false);
}

/* May a hidden app take the fastest cores when the slower ones are busy? */
static bool hidden_spills(void)
{
	return !READ_ONCE(on_battery) && !READ_ONCE(gaming);
}

/* Is @cpu one of the fastest cores, where the CPUs rank? */
static bool fastest_core(s32 cpu)
{
	u32 nr = CLAMP(nr_place_tiers, 1, MAX_TIERS);

	return packing() && nr > 1 && speed_of_tier(tier_of(cpu), nr) == 0;
}

/* A background restriction is a preference subordinate to affinity.
 * Only consult the extra mask for hidden tasks in the restricted modes.
 * Tachi uses the entire machine as its primary domain. */
static __always_inline const struct cpumask *hidden_scope(const struct task_struct *p,
							 const task_ctx_t *tctx)
{
	u32 key = MAX_TIERS;
	struct mask_slot *slot;
	const struct cpumask *mask;

	if (no_focus || !tctx || tctx->focus != FOCUS_HIDDEN || hidden_spills() ||
	    !packing() || nr_place_tiers < 2 || is_pinned(p))
		return NULL;
	slot = bpf_map_lookup_elem(&all_tier_masks, &key);
	mask = slot ? cast_mask(slot->mask) : NULL;
	if (!mask || (is_restricted(p) && !bpf_cpumask_intersects(mask, p->cpus_ptr)))
		return NULL;
	return mask;
}

/* A busy slower core is a legal queue home even when none is idle. */
static s32 hidden_home(const struct task_struct *p, const struct cpumask *scope, s32 cpu)
{
	s32 dst;

	if (!scope || !fastest_core(cpu))
		return cpu;
	dst = bpf_cpumask_any_and_distribute(scope, p->cpus_ptr);
	return cpu_valid(dst) && allowed(p, dst) ? dst : cpu;
}

/*
 * Claim an idle CPU for an urgent task, fastest tier first, or for a hidden
 * app, slowest tier first and the fastest last, on mains power and outside
 * games only. The search covers every tier it may use, the whole machine,
 * so a miss means no such CPU is idle.
 */
static __noinline s32 pick_focus(const struct task_struct *p, s32 prev, int focus)
{
	u32 i, nr = CLAMP(nr_place_tiers, 1, MAX_TIERS);
	s32 cpu;

	bpf_for(i, 0, nr) {
		u32 speed = focus == FOCUS_FRONT ? i : nr - 1 - i;

		if (focus == FOCUS_HIDDEN && speed == 0 && !hidden_spills())
			break;
		cpu = pick_in_tier(p, prev, tier_by_speed(speed, nr));
		if (cpu >= 0)
			return cpu;
	}

	return -EBUSY;
}

/*
 * Tachi: what goes first, see the notes at the top.
 */
#define CLASS_REFRESH_NS	(32ULL * NSEC_PER_MSEC)
#define GAME_REFRESH_NS		(8ULL * NSEC_PER_MSEC)
#define CHAIN_NS		(4ULL * NSEC_PER_MSEC)
#define COMM_LEN		16
/* From how long a run on it is a fast core worth taking from other work? */
#define TAKES_NS		(250ULL * NSEC_PER_USEC)
/* From how long a run on is an idle core of another cluster worth going to? */
#define SPREADS_NS		(100ULL * NSEC_PER_USEC)
/* A task that sleeps within this many microseconds of waking another, this
 * many times in a row, will do so again, see left_to(). */
#define GIVES_US		20
#define GIVES			4
/* A sleep this long is time to spare in a frame, and for so long is the frame
 * early, in units of 1024 ns, see on_time(). */
#define SPARE_US		3000
#define PATIENT_US		2000
#define PACED			8
/* For how long a CPU is kept for a waking task that is to take it. */
#define RESERVE_NS		(60ULL * NSEC_PER_USEC)
#define NR_URGENT		7
#define NR_SCREEN		4 /* the first of them draw the screen */

/* The processes that draw the screen and play sound, by the name of their
 * first thread. Gamescope renames its own to gamescope-wl once it runs. */
static const char urgent_names[NR_URGENT][COMM_LEN] = {
	"kwin_wayland", "Xwayland", "gamescope", "gamescope-wl",
	"pipewire", "pipewire-pulse", "wireplumber",
};

/* Is @p a thread of a process that draws the screen or plays sound? Its place
 * among the names, from 1; 0 if not. */
static u32 urgent_process(const struct task_struct *p)
{
	char comm[COMM_LEN] = {};
	u32 n, i;

	if (BPF_CORE_READ_STR_INTO(&comm, p, group_leader, comm) <= 0)
		return 0;
	bpf_for(n, 0, NR_URGENT) {
		bool same = true;

		bpf_for(i, 0, COMM_LEN) {
			char c = urgent_names[n][i];

			if (comm[i] != c) {
				same = false;
				break;
			}
			if (!c)
				break;
		}
		if (same)
			return n + 1;
	}

	return 0;
}

#include "policy.bpf.h"

static __always_inline u32 class_generation(void)
{
	return READ_ONCE(focus_epoch) + READ_ONCE(game_epoch);
}

/* Refresh in wakeup and tick paths even on a saturated system. Keep the
 * expensive group walk and process-name reads off most callbacks. */
static __noinline void read_class(const struct task_struct *p, task_ctx_t *tctx, u64 now)
{
	u32 epoch = class_generation();
	if (epoch != tctx->class_epoch) {
		tctx->role = ORDINARY;
		tctx->traits &= ~NAMED;
		tctx->near_cpu = 0;
	}
	tctx->class_epoch = epoch;
	/* Kernel helpers may inherit a frame deadline but cannot own a window. */
	if (p->flags & PF_KTHREAD) {
		tctx->focus = FOCUS_NORMAL;
		tctx->urgent = false;
		tctx->class_at = now;
		return;
	}
	u8 previous = tctx->focus;
	tctx->focus = cached_focus(p, now, tctx->class_epoch);
	if (tctx->focus == FOCUS_HIDDEN) {
		if (previous != FOCUS_HIDDEN && READ_ONCE(gaming)) {
			u32 group = p->tgid;
			struct process_info *info = bpf_map_lookup_elem(&processes, &group);
			if (info)
				info->hidden = true;
		}
		tctx->urgent = false;
		tctx->chain_until = 0;
		tctx->traits = tctx->role = tctx->short_runs = 0;
		tctx->producer = tctx->cadence = tctx->frame_hits = tctx->depth = 0;
		tctx->peer = tctx->near_cpu = 0;
		tctx->frame = false;
	} else {
		identify(p, tctx, now);
		if (READ_ONCE(gaming) && p->pid == READ_ONCE(presenter_tid) &&
		    READ_ONCE(present_period) &&
		    READ_ONCE(present_generation) == READ_ONCE(game_epoch) &&
		    bpf_ktime_get_ns() - READ_ONCE(present_at) < 100000000)
			tctx->role = RENDER;
	}
	tctx->class_at = now;
}

static __always_inline bool fresh_class(const task_ctx_t *tctx, u64 now)
{
	u64 at = READ_ONCE(tctx->class_at);

	return at && READ_ONCE(tctx->class_epoch) == class_generation() &&
	       now - at < (READ_ONCE(gaming) ? GAME_REFRESH_NS : CLASS_REFRESH_NS);
}

static __always_inline void refresh_class(const struct task_struct *p, task_ctx_t *tctx, u64 now)
{
	if (!fresh_class(tctx, now))
		read_class(p, tctx, now);
}

static bool in_game(const task_ctx_t *t)
{
	return READ_ONCE(gaming) && t->focus != FOCUS_HIDDEN &&
	       ((t->traits & GAME_TREE) || t->focus == FOCUS_FRONT);
}

static bool leader(const task_ctx_t *t)
{
	return t->role == MAIN || t->role == RENDER || t->role == AUDIO || t->role == INPUT;
}

/* Keep class hints separate from observed importance. A worker repeatedly
 * unblocking the renderer can earn priority regardless of its name. */
static bool critical(const task_ctx_t *t)
{
	if (no_focus || t->focus == FOCUS_HIDDEN)
		return false;
	if (t->urgent)
		return true;
	if (!in_game(t))
		return false;
	if (leader(t) || t->producer >= 3)
		return true;
	return t->role != BACKGROUND && t->elapsed_ns < slice_ns &&
	       (t->frame_hits >= 3 || (t->cadence >= 3 && t->short_runs >= 3 && t->fanout <= 2));
}

static bool parallel_work(const task_ctx_t *t)
{
	return in_game(t) && !t->urgent && !leader(t) && t->producer < 3 &&
	       (t->role == WORKER || t->role == BACKGROUND || t->fanout > 2 ||
		t->typical_ns >= slice_ns || t->elapsed_ns >= slice_ns);
}

static bool gpu_limited(u64 now)
{
	return READ_ONCE(gpu_busy) && !time_before(now, READ_ONCE(backlog_until));
}

static bool crowded(const task_ctx_t *t, u64 now)
{
	if (!parallel_work(t) || fast_count < 2)
		return false;
	u32 slots = fast_count - 1;
	if (gpu_limited(now) || READ_ONCE(heat_limited) || saving())
		slots = MAX(1U, slots / 2);
	else if (t->queue_us > 800)
		slots = fast_count;
	return READ_ONCE(active_parallel) >= slots;
}

static bool urgent(const task_ctx_t *t, u64 now)
{
	if (no_focus || t->focus == FOCUS_HIDDEN)
		return false;
	if (critical(t) || time_before(now, t->chain_until))
		return true;
	return t->focus == FOCUS_FRONT &&
	       (!READ_ONCE(gaming) || (!parallel_work(t) && t->role != BACKGROUND));
}

/* Is other work to be interrupted before this? See preempt_target(). */
static bool goes_first(const task_ctx_t *t, u64 now)
{
	return !no_focus && (urgent(t, now) || (in_game(t) && t->role != BACKGROUND));
}

static bool goes_fast(const task_ctx_t *tctx, u64 now)
{
	if (tctx->role == BACKGROUND && !critical(tctx) && !time_before(now, tctx->chain_until))
		return false;
	return urgent(tctx, now) && (tctx->urgent || !saving());
}

static bool conserving(u64 now)
{
	return saving() || READ_ONCE(heat_limited) || gpu_limited(now);
}

static bool batch(const task_ctx_t *tctx, u64 now)
{
	return tctx->focus == FOCUS_HIDDEN ||
	       (tctx->role == BACKGROUND && !critical(tctx) &&
		!time_before(now, tctx->chain_until));
}

/*
 * The speed the task running here needs: all there is for the app in front,
 * the screen, sound and a game's threads, unless the machine saves power or
 * is hot, or the game waits for the GPU anyway and not for this thread.
 */
static u32 task_speed(const cpu_ctx_t *here, const task_ctx_t *tctx, u32 ran, u64 now)
{
	bool first = urgent(tctx, now);
	bool full = !saving() && !READ_ONCE(heat_limited) &&
		    (first || (in_game(tctx) && !batch(tctx, now) && !gpu_limited(now)));

	return speed_wanted(here->used, MAX(ran, tctx->typical_ns), full, first);
}

/* A task starts here: more speed at once, less only at the tick. */
static void speed_running(s32 cpu, cpu_ctx_t *here, const task_ctx_t *tctx, u64 now)
{
	u32 want = task_speed(here, tctx, tctx->elapsed_ns, now);

	if (want + 64 >= here->perf)
		here->perf_at = now >> 10;
	if (want > here->perf) {
		here->perf = want;
		speed_send(cpu, want);
	}
}

/* Send it at every tick: the governor drops requests that come too close
 * together, and adds what real-time tasks and interrupts use. */
static void speed_tick(s32 cpu, cpu_ctx_t *here, const task_ctx_t *tctx, u64 now)
{
	u32 stamp = now >> 10, want;
	u64 ran = tctx->elapsed_ns + (now - tctx->started_at);

	speed_count(here, stamp, true);
	want = task_speed(here, tctx, MIN(ran, (u64)U32_MAX), now);
	if (want + 64 >= here->perf)
		here->perf_at = stamp;
	if (want > here->perf || (s32)(stamp - here->perf_at) > (s32)SPEED_HOLD)
		here->perf = want;
	speed_send(cpu, here->perf);
}

static __noinline void frame_wake(task_ctx_t *t, u64 now)
{
	bool game = in_game(t);
	if (game) {
		u32 stamp = now >> 10;
		u32 gap = stamp - t->last_wake;
		t->last_wake = stamp;
		if (gap > 100000) {
			t->cadence = t->producer = t->frame_hits = 0;
			t->near_cpu = 0;
		} else if (gap >= 250 && gap <= 40000) {
			t->cadence = MIN(6, t->cadence + 1);
		} else if (t->cadence)
			t->cadence--;
		if (stamp - t->producer_us > 50000 && t->producer)
			t->producer--;
	}
	bool candidate = t->urgent || time_before(now, t->chain_until) ||
			 (game && (leader(t) || t->producer >= 2 || t->short_runs >= 2));
	bool near = candidate && READ_ONCE(have_flips) && near_flip(t);
	if (game && candidate) {
		if (near)
			t->frame_hits = MIN(t->frame_hits + 1, 6);
		else if (t->frame_hits)
			t->frame_hits--;
	}
	t->frame = near && t->focus != FOCUS_HIDDEN &&
		(critical(t) || time_before(now, t->chain_until));
	if (t->frame)
		COUNT(frame_wakes);
}

/* A batch can amortise switches on a quiet machine. A short worker
 * can yield sooner when competing with the frame pipeline. */
static __always_inline u64 run_slice(const task_ctx_t *tctx, u64 now)
{
	if (fixed_slice || no_focus || !tctx)
		return slice_ns;
	if (batch(tctx, now))
		return saving() ? 4000000 :
		       (conserving(now) || READ_ONCE(on_battery)) ? 2400000 : slice_ns;
	if (tctx->short_runs >= 3 && tctx->elapsed_ns < slice_ns && urgent(tctx, now))
		return tctx->frame ? 500000 : 800000;
	return slice_ns;
}

static u64 granularity(const task_ctx_t *tctx, u64 now)
{
	if (fixed_granularity || no_focus)
		return min_granularity_ns;
	if (tctx->frame)
		return CLAMP(tctx->typical_ns / 2, 100000U, 300000U);
	if (batch(tctx, now) && READ_ONCE(gaming))
		return 50000;
	if (conserving(now) && !urgent(tctx, now))
		return saving() ? 300000 : 150000;
	return min_granularity_ns;
}

static bool just_moved(const task_ctx_t *tctx, u64 now)
{
	/* A critical thread never waits longer than the ordinary cooldown. */
	u32 cooldown = tctx->frame || tctx->queue_us > 800 ? 400 :
		       critical(tctx) ? 1500 :
		       (conserving(now) || tctx->typical_ns > slice_ns) ? 3000 : 1500;
	return tctx->moved_us && (u32)((now >> 10) - tctx->moved_us) < cooldown;
}

/*
 * What the task asks for, for its deadline and for preemption: half its
 * request for an urgent task, twice it for a hidden app on battery or in a
 * game, no more than a slice.
 */
static u64 effective_request(const task_ctx_t *tctx, u64 now)
{
	u64 request = task_request(tctx);
	bool first;

	if (no_focus)
		return request;
	first = urgent(tctx, now);
	if (tctx->frame && first)
		return MAX(request / 4, 1);
	if (tctx->role == BACKGROUND && batch(tctx, now))
		return request;
	if (first)
		return MAX(request / 2, 1);
	if (tctx->focus == FOCUS_HIDDEN && !hidden_spills())
		return MIN(request * 2, slice_ns);
	return request;
}

/*
 * Is this an interrupt, rather than the task running here? The bits of the
 * kernel's preemption count for serving softirqs, hard interrupts and NMIs.
 * Kernels that count nested interrupt disabling, which this variable is for,
 * keep that count where the last two were and have them 8 bits higher.
 */
extern const unsigned long local_interrupt_disable_state __ksym __weak;

static bool in_interrupt(void)
{
	u32 count = bpf_get_current_task_btf()->thread_info.preempt.count;

	return count & (bpf_ksym_exists(&local_interrupt_disable_state) ? 0xff000100 : 0x00ff0100);
}

/*
 * A game's thread woke the program that draws the screen: it hands over a
 * frame. Every game does, whichever way it reaches the graphics driver, also
 * through Wine and FEX, where the Vulkan loader's entry point sees nothing.
 * What else it has to say within a frame is not told apart: one thread counts,
 * for as long as it goes on, and the first thing it says.
 */
static __noinline void frame_handed(u64 now)
{
	struct task_struct *waker;
	task_ctx_t *wctx;
	u64 at, gap;

	if (in_interrupt())
		return;
	at = bpf_ktime_get_ns();
	gap = at - READ_ONCE(present_at);
	/* Signed: another CPU may have seen one since. */
	if ((s64)gap < 3000000 || time_before(at, READ_ONCE(loader_at) + 100000000))
		return;
	waker = bpf_get_current_task_btf();
	wctx = try_lookup_task_ctx(waker);
	if (!wctx)
		return;
	/* A frame missed here would pass for a longer one. */
	refresh_class(waker, wctx, now);
	if (wctx->urgent || !in_game(wctx) ||
	    (gap < 100000000 && READ_ONCE(present_generation) == READ_ONCE(game_epoch) &&
	     READ_ONCE(presenter_tid) != (u32)waker->pid))
		return;
	presented(waker->pid, READ_ONCE(game_epoch), at);
	COUNT(handed);
}

/*
 * A wakeup by an urgent task makes the woken task urgent for CHAIN_NS: the
 * chain behind a frame. One woken by a task urgent only by such a chain
 * stays so no longer than that task does, so a chain ends. A chain with
 * less than half its time left is renewed, so that a helper woken every few
 * milliseconds does not lose its place in between.
 */
static void chain_wakeup(task_ctx_t *wakee, u64 wake_flags, u64 now)
{
	struct task_struct *waker;
	task_ctx_t *wctx;
	u64 until, span = CHAIN_NS;

	if ((wakee->traits & SCREEN) && READ_ONCE(gaming) && (wake_flags & SCX_WAKE_TTWU))
		frame_handed(now);

	if (no_focus || !(wake_flags & SCX_WAKE_TTWU) || wakee->focus == FOCUS_HIDDEN ||
	    wakee->urgent || (wakee->focus == FOCUS_FRONT && !READ_ONCE(gaming)))
		return;
	/* Preserve the 4 ms renewal for ordinary and frame-dependent
	 * helpers. Narrow speculative boosts for sustained batch work. */
	if (wakee->role == BACKGROUND)
		span = 500000;
	else if (conserving(now) && !wakee->short_runs && !critical(wakee) &&
		 !(wakee->traits & TRANSLATED))
		span = 2000000;
	if (!READ_ONCE(gaming) && time_before(now + span / 2, wakee->chain_until))
		return;
	/* A timer or a device woke the task: what runs here had no part in it. */
	if (in_interrupt())
		return;
	waker = bpf_get_current_task_btf();
	wctx = try_lookup_task_ctx(waker);
	if (!wctx || wctx == wakee || wctx->focus == FOCUS_HIDDEN)
		return;
	bool fresh = fresh_class(wctx, now);
	bool game = fresh && in_game(wctx) && in_game(wakee);
	if (game) {
		/* Backward inheritance only from independent producers to named
		 * consumers. Repeated wakeups of the same peer are evidence of a
		 * dependency. A learned score cannot recursively seed another. */
		wctx->fanout = MIN(15, wctx->fanout + 1);
		if ((leader(wakee) || (wakee->frame_hits >= 3 && wakee->cadence >= 3)) &&
		    !leader(wctx) && wctx->fanout <= 2) {
			u32 peer = (u32)wakee->id;
			u32 age = (u32)(now >> 10) - wctx->producer_us;
			wctx->producer = wctx->peer == peer && age <= 50000 ?
				MIN(6, wctx->producer + 1) : 1;
			if (wctx->producer == 3)
				COUNT(learned);
			wctx->peer = peer;
			wctx->producer_us = now >> 10;
			wctx->near_cpu = wakee->last_cpu;
		}
		if (leader(wctx) && wctx->fanout <= 2)
			wakee->near_cpu = wctx->last_cpu;
		if (wctx->fanout > 2 && !critical(wakee))
			return;
	}
	if (time_before(now + span / 2, wakee->chain_until))
		return;
	u8 depth = 1;
	if (fresh && (wctx->urgent || (in_game(wctx) && leader(wctx)) ||
	    (!in_game(wctx) && wctx->focus == FOCUS_FRONT)))
		until = now + span;
	else if (time_before(now, wctx->chain_until) && wctx->depth < 3) {
		depth = wctx->depth + 1;
		until = now + MIN(span, (wctx->chain_until - now) * 3 / 4);
	} else
		return;
	if (time_before(wakee->chain_until, until)) {
		wakee->chain_until = until;
		wakee->depth = depth;
		COUNT(chained);
	}
}

/* Intersect affinity BEFORE selecting a destination. A single disallowed
 * candidate must not hide other eligible idle CPUs. The enqueue claims it. */
static s32 idle_candidate(const struct task_struct *p, const struct cpumask *m,
			  const struct cpumask *idle)
{
	u32 key = 0;
	struct mask_slot *slot;
	struct bpf_cpumask *tmp;
	s32 dst;

	if (is_restricted(p)) {
		slot = bpf_map_lookup_elem(&scratch_masks, &key);
		if (!slot || !(tmp = slot->mask) || !bpf_cpumask_and(tmp, m, p->cpus_ptr))
			return -1;
		m = cast_mask(tmp);
	}
	dst = bpf_cpumask_any_and_distribute(m, idle);
	return cpu_valid(dst) && allowed(p, dst) ? dst : -1;
}

/* Live Power Saver: work that is not urgent belongs on the slowest cores. */
static bool sinks(const task_ctx_t *tctx, u64 now)
{
	return !no_focus && READ_ONCE(live_saver) && tctx->focus != FOCUS_HIDDEN &&
	       !goes_fast(tctx, now);
}

/*
 * Work on a slower core that never sleeps, and is neither hidden nor in the
 * background: it is worth a faster core that has nothing to do, unless the
 * machine saves power or a game wants those cores.
 */
static bool climbs(const task_ctx_t *tctx, s32 cpu, u64 now)
{
	return !no_focus && !fastest_core(cpu) && !conserving(now) && !READ_ONCE(on_battery) &&
	       !batch(tctx, now) && !crowded(tctx, now) &&
	       (!READ_ONCE(gaming) || in_game(tctx));
}

/*
 * Is the task running on @cpu worth a faster core that has nothing to do: 0 if
 * not, 2 for the app in front, the screen, sound and a game, when they run long
 * enough for it, 1 for other work that never sleeps. See call_up().
 */
static u8 worth_a_call(const struct task_struct *p, const task_ctx_t *tctx, s32 cpu, u64 now)
{
	/* The tick looks after tasks that may not run everywhere. */
	if (no_focus || !packing() || fastest_core(cpu) || is_pinned(p) || is_restricted(p))
		return 0;
	if (goes_fast(tctx, now) && tctx->typical_ns >= TAKES_NS)
		return 2;
	return task_request(tctx) >= slice_ns && climbs(tctx, cpu, now);
}

static __noinline s32 focus_tick_target(const struct task_struct *p, task_ctx_t *tctx,
					s32 cpu, u64 now)
{
	const struct cpumask *idle, *m;
	u32 i, nr = CLAMP(nr_place_tiers, 1, MAX_TIERS), here;
	s32 found = -1;
	bool up;

	if (no_focus || !packing() || nr < 2 || is_pinned(p))
		return -1;
	here = speed_of_tier(tier_of(cpu), nr);
	if (here && just_moved(tctx, now) && !tctx->frame)
		return -1;
	/* A task that never sleeps has no wakeup to be placed at again. */
	up = here > 0 && (goes_fast(tctx, now) || climbs(tctx, cpu, now));
	if (!up && !(tctx->focus == FOCUS_HIDDEN && here == 0) &&
	    !(here < nr - 1 && sinks(tctx, now)))
		return -1;
	idle = scx_bpf_get_idle_cpumask();
	bpf_for(i, 0, nr) {
		u32 speed = up ? i : nr - 1 - i;

		if (up ? i >= here : speed <= here)
			break;
		m = all_tier_mask(tier_by_speed(speed, nr));
		if (m && (found = idle_candidate(p, m, idle)) >= 0)
			break;
	}
	scx_bpf_put_idle_cpumask(idle);

	return found;
}

/* Is @cpu idle, as far as is known? */
static bool is_idle(s32 cpu)
{
	const struct cpumask *idle = scx_bpf_get_idle_cpumask();
	bool yes = cpu_valid(cpu) && bpf_cpumask_test_cpu(cpu, idle);

	scx_bpf_put_idle_cpumask(idle);
	return yes;
}

/* Is any CPU of the machine idle? */
static bool any_idle(void)
{
	const struct cpumask *idle = scx_bpf_get_idle_cpumask();
	bool ret = !bpf_cpumask_empty(idle);

	scx_bpf_put_idle_cpumask(idle);

	return ret;
}

/* Is any CPU of the LLC of @cpu idle? */
static bool llc_has_idle(s32 cpu)
{
	const struct cpumask *llc = llc_mask(cpu), *idle;
	bool ret;

	if (!llc)
		return true;
	idle = scx_bpf_get_idle_cpumask();
	ret = bpf_cpumask_intersects(llc, idle);
	scx_bpf_put_idle_cpumask(idle);

	return ret;
}

static bool llc_has_idle_cores(s32 cpu)
{
	return READ_ONCE(llc_idle_cores[idx(llc_of(cpu))]);
}

static void clear_idle_cores(s32 cpu)
{
	u32 llc = idx(llc_of(cpu));

	if (READ_ONCE(llc_idle_cores[llc]))
		WRITE_ONCE(llc_idle_cores[llc], 0);
}

/*
 * Claim an idle CPU for a waking task, starting in the LLC of @prev. A core
 * whose SMT siblings are all idle comes first, since a task there shares the core
 * with nobody. Only with no such core left in the LLC does the task take any
 * idle CPU, and shares a core. Either way @prev is tried first.
 *
 * Where the CPUs rank, the same two searches take the CPU the kernel prefers
 * most rather than the nearest: work packs on the fast cores and spills to
 * the others as those fill, asymmetric packing.
 *
 * The search for a whole idle core is made only while the LLC's hint says it
 * has one, and a search that finds none clears the hint: a busy machine,
 * which has none, then makes one search per wakeup, not two.
 */
static s32 pick_idle(const struct task_struct *p, s32 prev)
{
	s32 cpu;

	/*
	 * Under load nothing is idle, and one look at the LLC says so: the
	 * ranked search would otherwise scan the idle masks once per tier.
	 */
	if (!llc_has_idle(prev))
		return -EBUSY;
	if (smt_enabled && llc_has_idle_cores(prev)) {
		cpu = packing() ? pick_ranked(p, prev, true) :
				  pick_near(p, prev, true);
		if (cpu >= 0)
			return cpu;
		clear_idle_cores(prev);
	}
	if (packing())
		return pick_ranked(p, prev, false);

	return pick_near(p, prev, false);
}

/* Choose among idle siblings of one representative per cache domain.
 * Require enough throughput for the estimated CPU burst before spending
 * energy on locality. A cold cluster and a cache move both carry a premium.
 * Unknown costs always leave the existing ranked search intact. */
static __noinline s32 economic_cpu(const struct task_struct *p, s32 prev,
				  task_ctx_t *t, u64 now)
{
	const struct cpumask *idle;
	s32 dst = -1;
	u64 best = ~0ULL;
	u32 domain, period = READ_ONCE(display_period);

	if (t->frame || critical(t) || !READ_ONCE(gaming) || !t->typical_ns ||
	    !READ_ONCE(energy_cost[idx(prev)]) || just_moved(t, now))
		return -1;
	if (period < 3000000 || period > 50000000 ||
	    bpf_ktime_get_ns() - READ_ONCE(display_at) > 51000000)
		period = 0;
	/* This work is not critical: nothing was seen waiting for it. It has a
	 * whole frame to finish in. A shorter budget only ever fits the fastest
	 * cores, which is what this search is here to avoid. */
	u64 budget = period ? period : 8333333;
	budget = budget > (u64)t->queue_us * 1024 ? budget - (u64)t->queue_us * 1024 : 0;
	if (!budget)
		return -1;
	idle = scx_bpf_get_idle_cpumask();
	bpf_for(domain, 0, MIN(nr_llcs, 16U)) {
		const struct cpumask *mask = llc_mask_of(domain);
		if (!mask || !bpf_cpumask_intersects(mask, idle))
			continue;
		s32 cpu = idle_candidate(p, mask, idle);
		if (!cpu_valid(cpu))
			continue;
		u32 rate = READ_ONCE(work_rate[idx(cpu)]);
		u64 score = READ_ONCE(energy_cost[idx(cpu)]);
		if (!rate || !score || (u64)t->work_ns * 1024 > budget * rate)
			continue;
		if (llc_of(prev) != domain)
			score += score / 8;
		if (bpf_cpumask_subset(mask, idle))
			score += score / 2;
		if (score < best) {
			best = score;
			dst = cpu;
		}
	}
	scx_bpf_put_idle_cpumask(idle);
	if (dst >= 0 && claim(dst)) {
		COUNT(redirected);
		return dst;
	}
	return -1;
}

static __noinline s32 outranked(const struct task_struct *p, s32 prev,
				const task_ctx_t *tctx, u64 now);

/*
 * A program that draws at a steady rate, below what the machine could do,
 * sleeps for a good part of every frame until a clock or the screen wakes it.
 * Its helpers then need not take a core from other work: a little later is
 * still in time, and the other work gets on. PACED such frames in a row show
 * it, one without that sleep ends it, and a frame that is not done after
 * PATIENT_US is no longer early. The sleep has to cover what a helper loses at
 * most: a slice it waits for, and its work on the slowest core.
 */
static __noinline void frame_begins(task_ctx_t *tctx, u32 now)
{
	u32 slept = now - tctx->woke_us;

	/* From here on, when it last woke another task: not yet. */
	tctx->woke_us = 0;
	if (slept < SPARE_US || slept > 40000 || now - tctx->frame_us > 40000)
		tctx->paced = 0;
	else if (tctx->paced < PACED)
		tctx->paced++;
	tctx->spare = MIN(slept >> 7, 255U);
	tctx->frame_us = now;
}

static bool on_time(const task_ctx_t *tctx, const task_ctx_t *wctx, u32 now)
{
	u32 cap = slowest_capacity;
	u64 loss = slice_ns;

	if (wctx->paced < PACED || now - wctx->frame_us >= PATIENT_US ||
	    tctx->typical_ns < TAKES_NS || tctx->urgent || leader(tctx) || tctx->frame)
		return false;
	if (cap && cap < 1024)
		loss += (u64)tctx->typical_ns * (1024 - cap) / cap;
	return loss < (u64)wctx->spare << 17;
}

/*
 * The CPU of the task that wakes @p, if that task is about to sleep: two
 * programs that send each other messages, or a thread that hands its work to
 * the next one. @p is there as soon as the waker is gone, which takes less
 * than to wake an idle CPU or to interrupt one, and leaves those alone. A
 * task shows that it does so by having done it GIVES times in a row, see
 * ops.quiescent(). It leaves its CPU to one task only, and if it goes on
 * running after all, the tick makes it give way.
 */
static __noinline s32 left_to(const struct task_struct *p, s32 prev, task_ctx_t *tctx,
			      u64 wake_flags, u64 now)
{
	task_ctx_t *wctx;
	cpu_ctx_t *here;
	s32 cpu;

	if (!(wake_flags & SCX_WAKE_TTWU))
		return -1;
	if (in_interrupt()) {
		frame_begins(tctx, now >> 10);
		return -1;
	}
	wctx = try_lookup_task_ctx(bpf_get_current_task_btf());
	if (!wctx || wctx == tctx)
		return -1;
	if (wctx->urgent)
		frame_begins(tctx, now >> 10);
	else
		tctx->woke_us = 0;
	wctx->woke_us = now >> 10;
	tctx->patient = on_time(tctx, wctx, now >> 10);
	if (wctx->gives < GIVES || wctx->gave || tctx->focus == FOCUS_HIDDEN || is_pinned(p))
		return -1;
	cpu = bpf_get_smp_processor_id();
	here = cpu_ctx(cpu);
	/* Whoever waits there already comes first, unless this is urgent. */
	if (!here || !READ_ONCE(here->busy) || !allowed(p, cpu) ||
	    scx_edq_nr_queued(&here->edq) > (goes_first(tctx, now) ? 1 : 0) ||
	    scx_bpf_dsq_nr_queued(SCX_DSQ_LOCAL_ON | cpu))
		return -1;
	/* Where it is put otherwise: the app in front on a fast core, and with
	 * Power Saver other work on a slow one. A game keeps the fast ones. */
	if (packing() && (fastest_core(cpu) ?
			  sinks(tctx, now) || (READ_ONCE(gaming) && !in_game(tctx) && !goes_fast(tctx, now)) :
			  goes_fast(tctx, now)))
		return -1;
	/* Not to a slower core, unless it is done in no time, nor away from its
	 * cache for a long run: what it is handed is in the cache here. */
	if ((tctx->typical_ns >= SPREADS_NS && tier_of(cpu) > tier_of(prev)) ||
	    (tctx->typical_ns >= TAKES_NS && llc_of(cpu) != llc_of(prev)))
		return -1;
	wctx->gave = true;
	tctx->given = true;
	COUNT(given);
	return cpu;
}

/* Classification is updated by the caller before the idle check. */
static __noinline s32 pick_idle_focus(const struct task_struct *p, s32 prev,
				      task_ctx_t *tctx, u64 now)
{
	bool fast;
	s32 cpu;

	if (no_focus || !tctx || !packing())
		return pick_idle(p, prev);
	tctx->takes = 0;
	fast = goes_fast(tctx, now);
	if (tctx->focus != FOCUS_HIDDEN && !is_pinned(p)) {
		if (in_game(tctx) && !tctx->urgent && !tctx->frame) {
			if (tctx->near_cpu && critical(tctx) && !just_moved(tctx, now)) {
				s32 peer = tctx->near_cpu - 1;
				if (cpu_valid(peer) && fastest_core(peer) && !saving() &&
				    (llc_of(peer) != llc_of(prev) || !fastest_core(prev))) {
					cpu = pick_in(p, tier_mask(peer, tier_of(peer)), false);
					if (cpu >= 0)
						return cpu;
				}
			}
			if (crowded(tctx, now) && !critical(tctx) && !time_before(now, tctx->chain_until))
				return any_idle() ? pick_focus(p, prev, FOCUS_NORMAL) : -EBUSY;
			if ((conserving(now) || READ_ONCE(on_battery)) && !saving() &&
			    !urgent(tctx, now) && (cpu = economic_cpu(p, prev, tctx, now)) >= 0)
				return cpu;
		}
		/* Live saver changes preferences without relabelling physical
		 * tiers. Only soft placement applies to game batch workers. */
		if (!tctx->urgent && (READ_ONCE(live_saver) ||
		    (batch(tctx, now) && (conserving(now) || READ_ONCE(on_battery)))))
			return any_idle() ? pick_focus(p, prev, FOCUS_NORMAL) : -EBUSY;
		if (fast && !tctx->frame && just_moved(tctx, now) &&
		    allowed(p, prev) && claim(prev))
			return prev;
	}
	if (!fast && tctx->focus != FOCUS_HIDDEN) {
		cpu = pick_idle(p, prev);
		/*
		 * Its own cluster is busy, another is not: a colder cache costs
		 * less than to interrupt somebody or to wait. A game keeps the
		 * fast cores for itself as long as there are others.
		 */
		if (cpu < 0 && nr_llcs > 1 && tctx->typical_ns >= SPREADS_NS && !is_pinned(p) &&
		    !conserving(now) && !READ_ONCE(on_battery) && any_idle())
			cpu = pick_focus(p, prev, READ_ONCE(gaming) && !in_game(tctx) ?
						  FOCUS_NORMAL : FOCUS_FRONT);
		return cpu;
	}
	if (!any_idle())
		return -EBUSY;
	if (!fast && !hidden_spills() && !hidden_scope(p, tctx))
		return pick_idle(p, prev);

	cpu = -EBUSY;
	if (fast && nr_place_tiers > 1) {
		/* Better a fast core that is busy with less than a slow idle one. */
		cpu = pick_in_tier(p, prev, tier_by_speed(0, CLAMP(nr_place_tiers, 1, MAX_TIERS)));
		if (cpu < 0) {
			s32 victim = outranked(p, prev, tctx, now);

			if (cpu_valid(victim)) {
				tctx->takes = victim + 1;
				return -EBUSY;
			}
		}
	}
	if (cpu < 0)
		cpu = pick_focus(p, prev, fast ? FOCUS_FRONT : FOCUS_HIDDEN);
	if (cpu >= 0) {
		if (fast)
			COUNT(front);
		else
			COUNT(hidden);
	}
	return cpu;
}

/*
 * Claim an idle CPU for @p outside the LLC of @anchor, the closest there is:
 * in its node, then anywhere. Used for forks and CPUs that are to come and
 * take a task from the queue of @anchor, which the steal reaches that far for.
 */
static s32 pick_beyond(const struct task_struct *p, s32 anchor)
{
	s32 cpu;

	if (node_widens(anchor)) {
		cpu = pick_in(p, node_mask(anchor), false);
		if (cpu >= 0)
			return cpu;
	}
	if (all_widens(anchor))
		return pick_in(p, p->cpus_ptr, false);

	return -EBUSY;
}

/*
 * Claim an idle CPU that is to come and take @p from the queue of @anchor:
 * any of the LLC, the one the kernel prefers where the CPUs rank, or the
 * closest outside it.
 */
static s32 pick_stealer(const struct task_struct *p, s32 anchor)
{
	s32 cpu = -EBUSY;

	if (packing()) {
		/*
		 * A whole idle core of a lower rank is worth more than a
		 * thread beside a busy one of a higher rank, as for a wakeup.
		 */
		if (smt_enabled && llc_has_idle_cores(anchor)) {
			cpu = pick_ranked(p, anchor, true);
			if (cpu < 0)
				clear_idle_cores(anchor);
		}
		if (cpu < 0)
			cpu = pick_ranked(p, anchor, false);
	} else {
		cpu = pick_in(p, llc_mask(anchor), false);
	}
	if (cpu >= 0)
		return cpu;

	return pick_beyond(p, anchor);
}

/*
 * Queues.
 */
static u32 queued_word(s32 cpu)
{
	return (cpu_queued_bit[idx(cpu)] / 64) & (QUEUED_WORDS - 1);
}

static u64 queued_bit(s32 cpu)
{
	return 1ULL << (cpu_queued_bit[idx(cpu)] & 63);
}

static void queued_set(s32 cpu)
{
	u64 bit = queued_bit(cpu);
	u32 word = queued_word(cpu);

	if (!(READ_ONCE(queued_mask[word]) & bit))
		__sync_fetch_and_or(&queued_mask[word], bit);
}

static bool queued_test(s32 cpu)
{
	return READ_ONCE(queued_mask[queued_word(cpu)]) & queued_bit(cpu);
}

/*
 * Clear the queued bit of @cpu if its queue is empty, looking again after
 * the clear for a task queued in the meantime.
 */
static void queued_check(s32 cpu)
{
	cpu_ctx_t *cctx = cpu_ctx(cpu);
	u64 bit = queued_bit(cpu);
	u32 word = queued_word(cpu);

	if (!cctx || scx_edq_nr_queued(&cctx->edq) || !queued_test(cpu))
		return;
	__sync_fetch_and_and(&queued_mask[word], ~bit);
	if (scx_edq_nr_queued(&cctx->edq))
		queued_set(cpu);
}

/*
 * Tachi: a task that can run elsewhere comes back to ops.enqueue() when a
 * real-time task takes its CPU, instead of waiting there until that ends.
 * One that can run nowhere else would come back again and again.
 */
static u64 returns(const struct task_struct *p)
{
	return no_focus || is_pinned(p) ? 0 : SCX_ENQ_IMMED;
}

/*
 * The running @p would not come back so: it was pinned when it got the CPU,
 * or went on there after a real-time task. Only a new enqueue changes that,
 * and a task that never sleeps and keeps its CPU has none.
 */
static bool stays(const struct task_struct *p)
{
	return returns(p) && !(p->scx.flags & SCX_TASK_IMMED);
}

/*
 * Move the task of a popped or held node to the local DSQ of @dst, the CPU
 * ops.dispatch() runs for. False if the task is no longer the scheduler's to
 * move, because the kernel took it back with ops.dequeue() in the meantime
 * or it is gone, or if it went to the CPU it is on instead.
 *
 * A task that cannot run on @dst, one whose migration is disabled on
 * another CPU, or whose affinity changed, is still in the scheduler's
 * custody: nothing would enqueue it again if it were let go. It goes to the
 * local DSQ of the CPU it is on.
 *
 * The kernel ignores a dispatch of a task that was dequeued and queued
 * again since, so the custody state only has to keep this from dispatching
 * a task whose node is queued again.
 */
static __noinline bool dispatch_popped(task_ctx_t *tctx, s32 dst)
{
	struct task_struct *p;
	bool moved = false;

	TOUCH_ARENA();
	if (!tctx)
		return false;
	if (__sync_val_compare_and_swap(&tctx->state, TASK_ENQUEUED,
					TASK_DISPATCHING) != TASK_ENQUEUED)
		goto drop;

	p = find_task(tctx->id);
	if (!p)
		goto drop;
	if (!(p->scx.flags & SCX_TASK_QUEUED) ||
	    READ_ONCE(tctx->state) != TASK_DISPATCHING)
		goto release;
	/*
	 * A hidden app's task may be here on a fast core still: a game started or
	 * the charger was unplugged after it was queued. It has its turn, one
	 * slice, and goes to a slower core's queue then, see keep_running(). Sent
	 * there from here it would pass everything that waits in that queue.
	 */
	if (!allowed(p, dst) ||
	    (is_migration_disabled(p) && scx_bpf_task_cpu(p) != dst)) {
		s32 home = queue_home(p, scx_bpf_task_cpu(p));

		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL_ON | home,
				   tctx->slice, tctx->enq_flags);
		if (home != scx_bpf_task_cpu(p))
			scx_bpf_kick_cpu(home, SCX_KICK_IDLE);
		goto release;
	}

	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, tctx->slice, tctx->enq_flags | returns(p));
	moved = true;
release:
	put_task(p);
drop:
	scx_edq_task_drop(&tctx->node);
	return moved;
}

/*
 * Queue @p on the queue of @cpu with @deadline, eligible from @vtime. False
 * if it went to the local DSQ of @cpu instead.
 */
static bool queue_insert(struct task_struct *p, task_ctx_t *tctx, s32 cpu,
			 u64 slice, u64 deadline, u64 vtime, u64 enq_flags)
{
	cpu_ctx_t *cctx = cpu_ctx(cpu);
	int ret;

	if (!cctx)
		goto local;
	/*
	 * A held node was popped by an older enqueue that a property change
	 * ended, and its CPU has not let go of it yet. The one node cannot
	 * stand for both: dispatch this one directly, and the stale pop fails
	 * its state check.
	 */
	if (READ_ONCE(tctx->node.holdcnt))
		goto local;

	tctx->slice = slice;
	tctx->enq_flags = enq_flags;
	tctx->queued_on = cpu;
	tctx->pinned = is_pinned(p);
	tctx->all_cpus = !is_restricted(p);
	/* Publish custody before the node becomes visible to another CPU's pop. */
	WRITE_ONCE(tctx->state, TASK_ENQUEUED);
	ret = scx_edq_insert(&cctx->edq, &tctx->node, deadline, vtime, slice);
	if (ret) {
		__sync_val_compare_and_swap(&tctx->state, TASK_ENQUEUED, TASK_NONE);
		if (ret != -ECANCELED)
			scx_bpf_error("EDQ insert failed for pid %d: %d", p->pid, ret);
		goto local;
	}
	/* Only its CPU can run a pinned task: no other needs to look. */
	if (!tctx->pinned)
		queued_set(cpu);
	return true;

local:
	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL_ON | cpu, slice, enq_flags);
	return false;
}

/*
 * Move the eligible task with the earliest deadline from the queue of @cpu
 * to its local DSQ, or the one with the earliest deadline of all with none
 * eligible or eligibility not asked for. A pop whose task the kernel took
 * back in the meantime has still removed its node, so pop again.
 */
static __noinline bool move_own(s32 cpu, u64 clock)
{
	cpu_ctx_t *cctx = cpu_ctx(cpu);
	task_ctx_t *tctx;

	if (!cctx)
		return false;
	/*
	 * A task sent to another CPU takes one of the kernel's dispatch slots
	 * too, and one too many ends the scheduler. Stop before the pop, or
	 * the task would be lost.
	 */
	while (can_loop && scx_bpf_dispatch_nr_slots()) {
		if (no_eligibility)
			tctx = (task_ctx_t *)scx_edq_pop(&cctx->edq, true);
		else
			tctx = (task_ctx_t *)scx_edq_pop_first_eligible_or_first(
					&cctx->edq, clock, true);
		if (!tctx)
			return false;
		if (dispatch_popped(tctx, cpu))
			return true;
	}
	return false;
}

/*
 * Move the task that has waited longest in the queue of @cpu to its local DSQ,
 * if that is too long: the kernel ends the scheduler for everybody when one
 * task waits as long as timeout_ms. See bounds.h.
 */
static __noinline bool move_overdue(s32 cpu)
{
	cpu_ctx_t *cctx = cpu_ctx(cpu);
	task_ctx_t *tctx;
	u32 now;

	if (!cctx || !scx_edq_nr_queued(&cctx->edq))
		return false;
	now = scx_bpf_now() >> OVERDUE_SHIFT;
	if (look_later(cctx->look_at, now) || !scx_bpf_dispatch_nr_slots())
		return false;
	tctx = (task_ctx_t *)scx_edq_pop_oldest(&cctx->edq, now, OVERDUE, true);
	if (!tctx) {
		cctx->look_at = now + OVERDUE_LOOK;
		return false;
	}
	cctx->look_at = now + OVERDUE_AGAIN;
	return dispatch_popped(tctx, cpu);
}

/* How many queued tasks a steal looks at, from the head of the queue. */
#define STEAL_SCAN	8

static u64 slower_by(const task_ctx_t *tctx, s32 slow, s32 fast);

/*
 * Is the next task of the fast core @src done sooner waiting for it than
 * going to the idle slow core @dst now? Only the app in front, the screen,
 * sound and a game's key threads are weighed like this. @dst is called back
 * when what runs on @src takes longer than expected, see look_again(). The
 * idea is that of LAVD's comp_time_gain, the code is not.
 */
static bool better_left(const task_ctx_t *tctx, cpu_ctx_t *cctx, s32 src, s32 dst)
{
	u64 now, end;

	if (no_focus || !cctx || fastest_core(dst) || !fastest_core(src) ||
	    tctx->focus == FOCUS_HIDDEN || scx_edq_nr_queued(&cctx->edq) > 1)
		return false;
	now = scx_bpf_now();
	if (conserving(now) || READ_ONCE(on_battery) || !goes_fast(tctx, now))
		return false;
	end = READ_ONCE(cctx->finish_at);
	if (!READ_ONCE(cctx->busy) || !time_before(now, end) ||
	    end - now >= slower_by(tctx, dst, src))
		return false;
	WRITE_ONCE(cctx->left_by, dst + 1);
	return true;
}

/* The slow core that left a task in the queue of @here should look again. */
static void look_again(cpu_ctx_t *here)
{
	u16 by = READ_ONCE(here->left_by);

	if (!by)
		return;
	WRITE_ONCE(here->left_by, 0);
	scx_bpf_kick_cpu(by - 1, SCX_KICK_IDLE);
}

/*
 * Take a task for @dst from the queue of @src: the first of the few at its
 * head that may run on @dst. A queue another CPU is working on is passed
 * over. A queue found empty has its queued bit cleared.
 */
static __noinline bool steal_from(s32 src, s32 dst)
{
	cpu_ctx_t *cctx = cpu_ctx(src), *here = cpu_ctx(dst);
	struct task_struct *p;
	task_ctx_t *tctx;
	bool busy = false;
	u64 node;
	u32 n;
	int ret;

	if (!cctx || !here)
		return false;
	if (!scx_edq_nr_queued(&cctx->edq)) {
		queued_check(src);
		return false;
	}
	scx_edq_cursor_reset(&here->cursor);
	bpf_for(n, 0, STEAL_SCAN) {
		bool ok;

		ret = scx_edq_try_peek_next_hold(&cctx->edq, &here->cursor, &node);
		if (ret) {
			busy = ret == -EBUSY;
			break;
		}
		if (!node)
			break;
		tctx = (task_ctx_t *)node;
		/*
		 * Tachi: on battery and in games, a hidden app waits for a
		 * slower core rather than being taken by one of the fastest.
		 */
		if (READ_ONCE(tctx->state) != TASK_ENQUEUED ||
		    (tctx->rotating && tier_of(dst) > tier_of(src)) ||
		    /* What runs there is about to sleep, see left_to(). */
		    (tctx->given && (u32)(scx_bpf_now() >> 10) - tctx->wake_us < GIVES_US) ||
		    (!no_focus && tctx->all_cpus && tctx->focus == FOCUS_HIDDEN &&
		     !hidden_spills() && fastest_core(dst)) ||
		    better_left(tctx, cctx, src, dst)) {
			scx_edq_task_drop(&tctx->node);
			continue;
		}

		/*
		 * The task's affinity as it was queued: a change since makes
		 * the kernel dequeue it, and dispatch_popped() checks again.
		 */
		if (tctx->pinned) {
			ok = false;
		} else if (tctx->all_cpus) {
			ok = primary_all || primary_cpus[idx(dst)];
		} else {
			p = find_task(tctx->id);
			ok = p && allowed(p, dst) &&
			     (no_focus || tctx->focus != FOCUS_HIDDEN ||
			      !fastest_core(dst) || !hidden_scope(p, tctx));
			if (p)
				put_task(p);
		}
		if (!ok) {
			scx_edq_task_drop(&tctx->node);
			continue;
		}

		/* Claim the exact node the scan looked at. -EINVAL: it is gone. */
		ret = scx_edq_try_remove(&cctx->edq, &tctx->node);
		if (ret) {
			scx_edq_task_drop(&tctx->node);
			if (ret == -EINVAL)
				continue;
			busy = true;
			break;
		}
		if (dispatch_popped(tctx, dst))
			return true;
		if (!scx_bpf_dispatch_nr_slots())
			return false;
	}
	if (!busy)
		queued_check(src);

	return false;
}

/*
 * Take a task for @cpu from another queue of the domain listed in @cpus from
 * @base for @len. The queued bits name the queues worth a look.
 */
static bool steal_in(s32 cpu, const volatile u16 *cpus, u32 base, u32 len)
{
	u32 i;

	bpf_for(i, 0, len) {
		s32 peer = cpus[idx(base + i)];

		if (peer == cpu || !queued_test(peer))
			continue;
		if (steal_from(peer, cpu))
			return true;
	}
	return false;
}

/*
 * The pull balancer, from ops.dispatch() when the queue of @cpu is empty:
 * take a task for @cpu from another queue, the closest that has one it may
 * run: in its LLC, then in its node, then anywhere.
 */
static __noinline bool steal(s32 cpu)
{
	s32 llc, node;

	if (!cpu_valid(cpu))
		return false;
	llc = llc_of(cpu);
	node = node_of(cpu);

	if (steal_in(cpu, llc_cpus, llc_base[idx(llc)], llc_len[idx(llc)]))
		return true;
	if (node_widens(cpu) &&
	    steal_in(cpu, node_cpus, node_base[idx(node)], node_len[idx(node)]))
		return true;
	if (all_widens(cpu)) {
		u32 i;

		bpf_for(i, 0, nr_cpus) {
			s32 peer = (cpu + 1 + i) % nr_cpus;

			if (peer == cpu || !queued_test(peer))
				continue;
			if (steal_from(peer, cpu))
				return true;
		}
	}
	return false;
}

/*
 * The fast core @cpu has nothing to do and nothing is queued: it calls for the
 * work a slower one runs, if that never sleeps and is worth it, see climbs().
 * The tick finds the idle core too, but up to a tick later, and between two
 * frames of a game it is gone by then. The slower core sends the task over,
 * see ops.dispatch(). There is no rest between two such moves: with one of a
 * tick, less got done even where they came thousands a second.
 */
static __noinline void call_up(s32 cpu)
{
	u32 i, n = nr_cpus, start;
	cpu_ctx_t *there;
	s32 from = -1;
	u8 best = 0;
	u64 now;

	if (no_focus || !packing() || !n || !cpu_valid(cpu) || !fastest_core(cpu) ||
	    (!primary_all && !primary_cpus[idx(cpu)]))
		return;
	now = scx_bpf_now();
	start = (u32)(now >> 10) % n;
	bpf_for(i, 0, MIN(n, 64U)) {
		s32 slow = (start + i) % n;
		u64 end;
		u8 worth;

		if (fastest_core(slow))
			continue;
		there = cpu_ctx(slow);
		if (!there || !READ_ONCE(there->busy) || READ_ONCE(there->called_by))
			continue;
		worth = READ_ONCE(there->climbs);
		end = READ_ONCE(there->finish_at);
		/* It has only just started, or is done before the move would pay,
		 * or should be by now: moving those cost a game 3% of its frames. */
		if (worth <= best || (worth < 2 && time_before(now, READ_ONCE(there->preempt_after))) ||
		    (end && time_before(end, now + TAKES_NS)))
			continue;
		best = worth;
		from = slow;
		if (best > 1)
			break;
	}
	there = cpu_ctx(from);
	if (from >= 0 && there && __sync_val_compare_and_swap(&there->called_by, 0, cpu + 1) == 0)
		scx_bpf_kick_cpu(from, SCX_KICK_PREEMPT);
}

/*
 * The active balancer, at the tick.
 *
 * A task that does not sleep is never placed again once it runs: no wakeup
 * goes through ops.select_cpu() for it, and alone on its CPU it keeps the
 * CPU at the end of every slice, out of the reach of a steal. Started beside
 * a busy SMT sibling, or on a slow core while the fast ones were busy, it
 * would stay there with better CPUs idle.
 *
 * So the tick of the CPU it runs on looks for a better idle CPU in the LLC,
 * ends the slice when it finds one, and the enqueue that follows moves the
 * task there, as fair.c's active balance does for SMT and asymmetric
 * packing. Only the task's own CPU moves it, and the claim of the idle CPU
 * at the enqueue keeps two from going to the same one.
 */

/* Are the SMT siblings of @cpu all idle? */
static bool siblings_idle(s32 cpu, const struct cpumask *idle)
{
	u32 i, base, len;

	if (!cpu_valid(cpu))
		return true;
	base = core_base[idx(cpu_core[idx(cpu)])];
	len = core_len[idx(cpu_core[idx(cpu)])];
	bpf_for(i, 0, len) {
		s32 sib = core_cpus[idx(base + i)];

		if (sib != cpu && !bpf_cpumask_test_cpu(sib, idle))
			return false;
	}
	return true;
}

/*
 * An idle CPU of the LLC of @src that the running @p is better off on: a
 * whole idle core while a sibling of @src is busy, or one of a better packing
 * tier where the CPUs rank, a whole core on SMT, so that a move never lands
 * beside a busy sibling. The best tier there is, the first of it.
 */
static __noinline s32 balance_target(const struct task_struct *p, s32 src)
{
	const struct cpumask *idle, *smt;
	bool shared, pack = packing();
	u32 i, base, len, best, rank;
	s32 found = -1;

	if (!cpu_valid(src))
		return -1;

	idle = scx_bpf_get_idle_cpumask();
	smt = scx_bpf_get_idle_smtmask();

	shared = smt_enabled && !siblings_idle(src, idle) && llc_has_idle_cores(src);
	best = llc_tier_of(src);
	if (!shared && !(pack && tier_of(src) > best))
		goto out;

	/* Any whole idle core is better than a shared one, else only a better tier is. */
	rank = shared ? U32_MAX : tier_of(src);
	base = llc_base[idx(llc_of(src))];
	len = llc_len[idx(llc_of(src))];
	bpf_for(i, 0, len) {
		s32 cpu = llc_cpus[idx(base + i)];
		u32 tier;

		if (rank <= best)
			break;
		tier = pack ? tier_of(cpu) : best;
		if (tier < rank && fits(p, cpu, smt_enabled, idle, smt)) {
			found = cpu;
			rank = tier;
		}
	}
out:
	scx_bpf_put_idle_cpumask(smt);
	scx_bpf_put_idle_cpumask(idle);

	return found;
}

/* Is no CPU idle? Under load nothing is, and one look says so. */
static bool idle_empty(void)
{
	const struct cpumask *idle = scx_bpf_get_idle_cpumask();
	bool ret = bpf_cpumask_empty(idle);

	scx_bpf_put_idle_cpumask(idle);

	return ret;
}

/*
 * Virtual-time borrowing, which --no-vtime-borrowing turns off.
 *
 * The idea is that of the Borrowed Virtual Time scheduler of Duda and
 * Cheriton, "Borrowed-virtual-time (BVT) scheduling: supporting
 * latency-sensitive threads in a general-purpose scheduler", SOSP '99,
 * applied at wakeup only.
 *
 * A task that used up its share before it slept wakes at the clock or ahead
 * of it, and waits for the tasks that stayed runnable, although it would run
 * for a moment and sleep again. With the credit a waking task is placed at
 * least that far behind the clock instead, which makes it eligible with a
 * deadline ahead of theirs, and it preempts the task that is running. What
 * the task then runs is charged as ever.
 *
 * A waking task is also credited part of the run it interrupts, see
 * advance_wakeup(), which gives tasks that wake often more than their
 * weight's share beside tasks that never sleep, at most twice.
 *
 * And a waking task that found nothing idle is queued where it can take the
 * CPU: on a CPU whose running task asks for more than it does, which is what
 * the preemption test of ops.enqueue() wants, see preempt_target().
 */

/* A task asking for @request starts running on the CPU of @here. */
static void long_running(cpu_ctx_t *here, u64 request)
{
	if (!no_vtime_borrowing && request >= slice_ns && !here->long_run) {
		here->long_run = true;
		__sync_fetch_and_add(&nr_long, 1);
	}
}

/* The task running on the CPU of @here stops. */
static void long_stopping(cpu_ctx_t *here)
{
	if (here->long_run) {
		here->long_run = false;
		__sync_fetch_and_sub(&nr_long, 1);
	}
}

/*
 * Where a waking task goes in its CPU's virtual time, given where its lag
 * puts it and the CPU's clock: at least a credit behind the clock. A task
 * whose own lag carries it that far borrows nothing.
 */
static u64 borrow(const struct task_struct *p, u64 clock, u64 vtime,
		  const task_ctx_t *tctx, u64 now)
{
	u64 borrowed, credit = vtime_borrowing_ns;

	if (no_vtime_borrowing)
		return vtime;
	if (!no_focus && !fixed_credit) {
		if (batch(tctx, now))
			credit = MIN(credit, slice_ns);
		else if (!urgent(tctx, now) && conserving(now))
			credit = MIN(credit, slice_ns * 2);
		else if (tctx->role == WORKER && !tctx->frame)
			credit = MIN(credit, slice_ns * 4);
	}
	borrowed = clock - scale_inverse(p, credit);

	return time_before(borrowed, vtime) ? borrowed : vtime;
}

/*
 * Would a task asking for @request take @cpu from what runs there: does that
 * task ask for more, is it past the time it is left alone for, and may @p
 * run there? With @first the time does not count for work that matters less,
 * see goes_first(): what waits for it there waits for a whole slice. Not
 * where a real-time task runs: what is noted there is about the task before.
 */
static bool wins(const struct task_struct *p, s32 cpu, u64 request, u64 now,
		 bool restricted, bool first)
{
	cpu_ctx_t *there = cpu_ctx(cpu);

	return there && !READ_ONCE(there->held) && there->running_request > request &&
	       (no_focus || (!there->protected_run && !time_before(now, there->reserved_until) &&
		(!time_before(now, there->finish_at) || there->finish_at - now > 80000))) &&
	       ((first && !READ_ONCE(there->first)) ||
		!time_before(now, there->preempt_after)) &&
	       (!restricted || allowed(p, cpu));
}

/*
 * Keep other waking tasks away from @cpu until this one is there. Tasks that
 * wake at the same moment would choose the same CPU, and all but one wait
 * there with others to take. False if another was first.
 */
static bool reserve(s32 cpu, u64 now)
{
	cpu_ctx_t *there = cpu_ctx(cpu);
	u64 old;

	if (no_focus || !there)
		return true;
	old = READ_ONCE(there->reserved_until);
	if (!time_before(now, old) &&
	    __sync_val_compare_and_swap(&there->reserved_until, old, now + RESERVE_NS) == old)
		return true;
	COUNT(avoided);
	return false;
}

/* Does @cpu run the app in front, the screen, sound or a game? */
static bool runs_first(s32 cpu)
{
	cpu_ctx_t *there = cpu_ctx(cpu);

	return there && READ_ONCE(there->first);
}

/*
 * How much longer the slow core @slow needs than the fast one @fast for what
 * @tctx usually runs at a time.
 */
static u64 slower_by(const task_ctx_t *tctx, s32 slow, s32 fast)
{
	u32 cs = cpu_capacity[idx(slow)], cf = cpu_capacity[idx(fast)];

	return cs && cf > cs ? (u64)tctx->typical_ns * (cf - cs) / cs : 0;
}

/*
 * The fast core @p is to take from work that matters less, when only slower
 * ones are idle. The work it interrupts moves to one of those. Not for a task
 * that is done before the difference shows, and not to save power.
 */
static __noinline s32 outranked(const struct task_struct *p, s32 prev,
				const task_ctx_t *tctx, u64 now)
{
	u32 i, n = nr_cpus, start;
	bool restricted;
	u64 request;

	if (no_preempt || no_vtime_borrowing || !n || !cpu_valid(prev) || is_pinned(p) ||
	    tctx->typical_ns < TAKES_NS || tctx->patient || conserving(now) || READ_ONCE(on_battery))
		return -1;
	request = effective_request(tctx, now);
	restricted = is_restricted(p) || uses_primary(p);
	/* Its own core and cluster first, where its cache is. */
	start = fastest_core(prev) ? prev : (u32)(now >> 14) % n;
	bpf_for(i, 0, MIN(n, 64U)) {
		s32 cpu = (start + i) % n;
		cpu_ctx_t *c = cpu_ctx(cpu);

		if (!c || !fastest_core(cpu) || !READ_ONCE(c->busy) ||
		    READ_ONCE(c->first) || scx_edq_nr_queued(&c->edq) ||
		    !wins(p, cpu, request, now, restricted, true) || !reserve(cpu, now))
			continue;
		return cpu;
	}
	return -1;
}

/* A last resort for a blocked frame producer or the app in front. Inspect at most 16 CPUs,
 * avoid other producers and discount queued work and migration costs.
 * The enqueue path still checks eligibility and the actual virtual deadline. */
static __noinline s32 remote_target(const struct task_struct *p, s32 prev,
				     task_ctx_t *tctx, u64 request, u64 now)
{
	u32 i, n = nr_cpus;
	u64 best = 0;
	s32 dst = prev;

	if (no_focus || no_preempt || !packing() || nr_llcs < 2 || !n ||
	    !goes_fast(tctx, now) || just_moved(tctx, now) ||
	    (!tctx->frame && (conserving(now) || READ_ONCE(on_battery))))
		return prev;
	bpf_for(i, 0, MIN(n, 16U)) {
		s32 cpu = ((now >> 14) + i) % n;
		cpu_ctx_t *c;

		if (!cpu_capacity[idx(cpu)] || llc_of(cpu) == llc_of(prev) ||
		    !fastest_core(cpu) || !allowed(p, cpu))
			continue;
		c = cpu_ctx(cpu);
		if (!c || !READ_ONCE(c->busy) || READ_ONCE(c->protected_run) ||
		    READ_ONCE(c->first) || time_before(now, READ_ONCE(c->preempt_after)) ||
		    READ_ONCE(c->rotate_pending))
			continue;
		u64 other = READ_ONCE(c->running_request);
		u64 end = READ_ONCE(c->finish_at);
		u64 remaining = time_before(now, end) ? end - now : other;
		if (other <= request || time_before(now, READ_ONCE(c->reserved_until)))
			continue;
		u64 delay = MIN(scx_edq_nr_queued(&c->edq), 8ULL) * 100000;
		u64 toll = tctx->frame || tctx->queue_us > 500 ? 60000 : 180000;
		if (remaining > best + delay + toll) {
			best = remaining - delay - toll;
			dst = cpu;
		}
	}
	if (dst != prev) {
		if (!reserve(dst, now))
			return prev;
		COUNT(cross_llc);
		COUNT(moved);
	}
	return dst;
}

/*
 * A CPU with a shorter queue for @p than @cpu, or @cpu. A CPU without work
 * comes and takes some, see steal(), but with every CPU busy nothing would
 * even out queues of different length, and a task in a long one got a third
 * of the share of one in a short one. So a task about to queue looks at two
 * CPUs picked at random and takes the better one, if it is better by the
 * task's own weight: enough to level the queues, without a look at them all
 * (M. Mitzenmacher, "The Power of Two Choices in Randomized Load
 * Balancing"; LAVD looks for tasks to preempt that way).
 */
static __noinline s32 shorter_queue(const struct task_struct *p, const task_ctx_t *tctx, s32 cpu)
{
	cpu_ctx_t *here = cpu_ctx(cpu);
	u64 weight = task_weight(p), own, best;
	u32 i, n = nr_cpus, seed;
	s32 dst = cpu;

	if (no_focus || !here || !n || is_pinned(p) || !scx_edq_nr_queued(&here->edq))
		return cpu;
	own = READ_ONCE(here->load);
	/* A waking task is not counted yet, one whose slice has ended is. */
	if (tctx->home != cpu || !tctx->counted)
		own += weight;
	best = own * 1024 / MAX(cpu_capacity[idx(cpu)], 1U);
	seed = bpf_get_prandom_u32();
	bpf_for(i, 0, 2) {
		s32 other = (i ? seed >> 16 : seed & 0xffff) % n;
		cpu_ctx_t *there = cpu_ctx(other);
		u64 load;

		/* Not busy: a real-time task has it, or it is about to look for work. */
		if (!there || other == cpu || !READ_ONCE(there->busy) ||
		    !cpu_capacity[idx(other)] || !allowed(p, other))
			continue;
		load = (READ_ONCE(there->load) + weight) * 1024 / cpu_capacity[idx(other)];
		if (load < best) {
			best = load;
			dst = other;
		}
	}
	if (dst != cpu)
		COUNT(levelled);
	return dst;
}

/*
 * The CPU a waking task is queued on when no CPU was idle: @prev if the task
 * can take it, where its cache is, or the first CPU of the LLC of @prev that
 * it can take, or @prev after all.
 *
 * The search begins at a different CPU each time, by the clock, so that tasks
 * waking together do not all go for the same CPU. It reads the state of every
 * CPU of the LLC at worst. Only a long runner or an imminent frame
 * justifies the search, followed by a bounded remote search if needed.
 *
 * Of the CPUs it can take, those that run other work come before those that
 * run the app in front, the screen, sound or a game. A game's
 * helpers all wake at once, and took the core of the thread that draws,
 * while the programs building behind the game kept theirs.
 */
static __noinline s32 preempt_target(const struct task_struct *p, s32 prev)
{
	u64 request, now;
	task_ctx_t *tctx;
	u32 i, base, len, start;
	bool restricted, first;
	s32 spare = -1;

	if (no_vtime_borrowing || is_pinned(p) || !cpu_valid(prev))
		return prev;
	tctx = try_lookup_task_ctx(p);
	if (!tctx)
		return prev;

	if (tctx->takes) {
		COUNT(moved);
		return tctx->takes - 1;
	}
	if (tctx->patient)
		return shorter_queue(p, tctx, prev);
	now = scx_bpf_now();
	request = effective_request(tctx, now);
	restricted = is_restricted(p) || uses_primary(p);
	first = goes_first(tctx, now);
	if (wins(p, prev, request, now, restricted, first)) {
		if (runs_first(prev))
			spare = prev;
		else if (reserve(prev, now))
			return prev;
	} else if (!READ_ONCE(nr_long) && !tctx->frame) {
		return prev;
	}

	base = llc_base[idx(llc_of(prev))];
	len = llc_len[idx(llc_of(prev))];
	if (!len)
		return prev;
	start = (now >> 10) % len;
	bpf_for(i, 0, len) {
		u32 j = start + i;
		s32 cpu;

		if (j >= len)
			j -= len;
		cpu = llc_cpus[idx(base + j)];

		if (wins(p, cpu, request, now, restricted, first)) {
			if (runs_first(cpu)) {
				if (spare < 0)
					spare = cpu;
			} else if (reserve(cpu, now)) {
				COUNT(moved);
				return cpu;
			}
		}
	}
	s32 dst = remote_target(p, prev, tctx, request, now);
	if (dst == prev && spare >= 0)
		return spare;
	if (dst == prev) {
		COUNT(missed);
		dst = shorter_queue(p, tctx, prev);
	}
	return dst;
}

/*
 * Bring the clock of the CPU of @here up to @now, with the time since the
 * last update counted at the load and @extra more weight, and return it.
 * While a task runs there the clock advances by the time over the weight of
 * every runnable task there, the running one among them.
 *
 * This is done before every change of the load, as fair.c's update_curr() is
 * before an entity is enqueued or dequeued, so that each stretch of time
 * counts at the load it ran with.
 */
static u64 advance_by(cpu_ctx_t *here, u64 now, u64 extra)
{
	u64 last = here->clock_at, load, delta;

	if (time_before(now, last))
		return here->clock;
	here->clock_at = now;
	if (!here->busy)
		return here->clock;
	load = MAX(here->load + extra, 1);
	delta = now - last;
	/* Tachi: the clock counts work, as a task's virtual time does. */
	if (here->cap && here->cap < 1024)
		delta = delta * here->cap / 1024;
	delta = delta * NICE_0_WEIGHT / load;
	here->clock += delta;

	return here->clock;
}

static u64 advance(cpu_ctx_t *here, u64 now)
{
	return advance_by(here, now, 0);
}

/*
 * Bring the clock of the CPU of @here up to @now for @p, which wakes there,
 * and return it.
 *
 * A task that wakes on a busy CPU is credited part of the run it interrupts,
 * the other half of virtual-time borrowing (see borrow()): the time since the
 * clock was last brought up to date counts as if the waking task had been
 * runnable for it too. The clock then advances less than the running task's
 * virtual time does, and a task that never sleeps falls behind the tasks that
 * wake beside it. That is what keeps a frame pipeline running beside CPU
 * hogs, whose threads barely sleep and would otherwise get no more than their
 * weight's share.
 *
 * The waking task counts for no more weight than is runnable there already,
 * so the clock advances at least half as fast as it should and every task
 * keeps at least half its share.
 */
static u64 advance_wakeup(cpu_ctx_t *here, const struct task_struct *p, u64 now)
{
	if (no_vtime_borrowing)
		return advance(here, now);

	return advance_by(here, now, MIN(task_weight(p), here->load));
}

/*
 * Charge the task of @tctx for what it ran since it last got the CPU, or
 * since the last charge: its virtual time and its burst advance as they do
 * when it stops, and its home's clock is brought up to date.
 */
static cpu_ctx_t *charge(const struct task_struct *p, task_ctx_t *tctx, u64 now)
{
	u64 ran = now - tctx->started_at;
	cpu_ctx_t *home;

	home = cpu_ctx(tctx->home);
	if (!no_focus)
		tctx->elapsed_ns = MIN((u64)tctx->elapsed_ns + ran, (u64)U32_MAX);
	if (home && home->cap && home->cap < 1024)
		ran = ran * home->cap / 1024;
	tctx->started_at = now;
	tctx->vtime += scale_inverse(p, ran);
	tctx->burst += ran;
	if (home)
		advance(home, now);

	return home;
}

/*
 * The deadline of the task ops.dispatch() of @cpu would pick, eligible from
 * @clock unless eligibility is not asked for. False for none.
 */
static bool head_deadline(s32 cpu, u64 clock, u64 *deadline)
{
	cpu_ctx_t *cctx = cpu_ctx(cpu);
	u64 min_slice;
	int ret;

	if (!cctx || !scx_edq_nr_queued(&cctx->edq))
		return false;
	if (!no_eligibility) {
		ret = scx_edq_try_first_eligible_deadline(&cctx->edq, clock,
							  deadline, &min_slice);
		if (ret != -EBUSY)
			return !ret;
	}
	/* Never wait for a CPU that is working on the queue: take the first. */
	return !scx_edq_first_deadline(&cctx->edq, deadline);
}

/*
 * Tier rotation, which --rotate-us enables where the CPUs rank.
 *
 * A task that never sleeps keeps its CPU slice after slice, see
 * keep_running(), and the tick moves it only to an idle CPU, see
 * balance_target(). With more CPU-bound tasks than CPUs of the best tier,
 * none of the best is ever idle: the tasks that started on worse CPUs stay
 * there, and a workload that splits its work evenly among its threads waits
 * for them.
 *
 * So a task that has run on worse CPUs for @rotate_ns swaps places with one
 * that has run on CPUs of the best tier of its LLC for as long without
 * sleeping, see rotation_target(). At the end of its slice its CPU lets it
 * go and it is queued on that CPU, see ops.enqueue(), which hands itself
 * over at the end of the slice of the task running there, see
 * ops.dispatch(). That task, put back in the queue, kicks an idle CPU to
 * come and take it, the one the rotation left: the two have swapped. A
 * rotating task is not taken by a worse CPU, which would undo the swap.
 */

/* Is @p, whose slice has ended on @cpu, due to move to a better CPU? */
static bool rotate_due(const struct task_struct *p, task_ctx_t *tctx, s32 cpu, u64 now)
{
	return rotate_ns && packing() && tctx->lower_at &&
	       tier_of(cpu) > llc_tier_of(cpu) &&
	       !time_before(now, tctx->lower_at + rotate_ns) &&
	       task_request(tctx) >= slice_ns && !is_pinned(p);
}

/*
 * Claim a CPU of the best tier of the LLC of @src that @p may run on and
 * whose task has run on the best tier for @rotate_ns without sleeping, for
 * @p to swap onto. A task that sleeps more often, such as a render thread
 * that waits for every frame, keeps its CPU, and so does one that has just
 * swapped there. The search begins at a different CPU each time, as in
 * preempt_target().
 */
static __noinline s32 rotation_target(const struct task_struct *p, s32 src, u64 now)
{
	u32 i, base, len, start, best;
	cpu_ctx_t *cctx;
	u64 upper_at;

	if (!cpu_valid(src))
		return -1;
	base = llc_base[idx(llc_of(src))];
	len = llc_len[idx(llc_of(src))];
	best = llc_tier_of(src);
	if (!len)
		return -1;
	start = (scx_bpf_now() >> 10) % len;
	bpf_for(i, 0, len) {
		u32 j = start + i;
		s32 cpu;

		if (j >= len)
			j -= len;
		cpu = llc_cpus[idx(base + j)];
		cctx = cpu_ctx(cpu);
		if (!cctx || tier_of(cpu) != best)
			continue;
		upper_at = READ_ONCE(cctx->running_upper_at);
		if (!upper_at || time_before(now, upper_at + rotate_ns) ||
		    READ_ONCE(cctx->rotate_pending) || !allowed(p, cpu))
			continue;
		if (__sync_val_compare_and_swap(&cctx->rotate_pending, 0, 1) == 0)
			return cpu;
	}

	return -1;
}

/*
 * Does @prev, whose slice has ended on @cpu and which is still runnable, keep
 * the CPU for another slice?
 *
 * The kernel calls ops.dispatch() before it puts @prev back through
 * ops.enqueue(), so @prev is in no queue when the pick is made. Taking the
 * head of the queue then hands the CPU over in strict rotation, and a nice 19
 * task got as much of it as a nice 0 one. As pick_eevdf() does with curr,
 * @prev is charged for what it ran and keeps the CPU while it is eligible and
 * nothing eligible queued has an earlier deadline. A task the tick is moving,
 * see balance_target(), goes through its enqueue instead.
 */
/* It left its CPU to a task it woke, which still waits here, see left_to(). */
static bool gives_way(const task_ctx_t *tctx, s32 cpu)
{
	cpu_ctx_t *here = cpu_ctx(cpu);

	return tctx->gave && here && scx_edq_nr_queued(&here->edq);
}

static bool keep_running(struct task_struct *prev, s32 cpu, u64 *next_slice)
{
	u64 clock, vtime, request, deadline, head, now;
	task_ctx_t *tctx;
	cpu_ctx_t *home;
	bool keep;

	if (!(prev->scx.flags & SCX_TASK_QUEUED) ||
	    (!primary_all && !allowed(prev, cpu)))
		return false;
	tctx = try_lookup_task_ctx(prev);
	if (!tctx || tctx->target || stays(prev) || gives_way(tctx, cpu) ||
	    (!no_focus && tctx->focus == FOCUS_HIDDEN && fastest_core(cpu) &&
	     hidden_scope(prev, tctx)))
		return false;
	now = scx_bpf_now();
	tctx->frame = false;
	home = charge(prev, tctx, now);
	if (!home)
		return false;

	/* Its turn on a CPU of the best tier, see rotate_due(). */
	if (rotate_due(prev, tctx, cpu, now) && !hidden_scope(prev, tctx)) {
		s32 dst = rotation_target(prev, cpu, now);

		if (dst >= 0) {
			tctx->rotate_to = dst + 1;
			return false;
		}
	}

	clock = home->clock;
	vtime = tctx->vtime;
	if (!no_eligibility && time_before(clock, vtime))
		return false;
	request = effective_request(tctx, now);
	deadline = vtime + scale_inverse(prev, request);

	/* A tie is kept: giving the CPU up costs a switch. */
	keep = !head_deadline(cpu, clock, &head) || !time_before(head, deadline);
	if (keep) {
		/* What a waking task has to beat from now on, see ops.enqueue(). */
		home->running_request = request;
		home->running_deadline = deadline;
		home->protected_run = critical(tctx);
		home->first = goes_first(tctx, now);
		home->finish_at = 0;
		if (!no_focus)
			home->cap = work_scale(cpu);
		*next_slice = run_slice(tctx, now);
	}

	return keep;
}

s32 BPF_STRUCT_OPS(bpfland_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	task_ctx_t *tctx = NULL;
	u64 now = 0;
	s32 cpu;

	if (!no_focus) {
		tctx = try_lookup_task_ctx(p);
		if (tctx) {
			now = scx_bpf_now();
			refresh_class(p, tctx, now);
			chain_wakeup(tctx, wake_flags, now);
			frame_wake(tctx, now);
		}
	}

	prev_cpu = queue_home(p, prev_cpu);
	if (tctx && !no_focus) {
		tctx->given = tctx->patient = false;
		cpu = left_to(p, prev_cpu, tctx, wake_flags, now);
		if (cpu >= 0)
			return cpu;
	}
	cpu = pick_idle_focus(p, prev_cpu, tctx, now);
	if (cpu < 0) {
		const struct cpumask *scope = hidden_scope(p, tctx);

		/* Do not fall back to a fast CPU for a fork or a preemption. */
		if (scope)
			return hidden_home(p, scope, prev_cpu);
		if (wake_flags & SCX_WAKE_FORK)
			cpu = pick_beyond(p, prev_cpu);
	}
	if (cpu >= 0) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, run_slice(tctx, now), returns(p));
		COUNT(direct);
		return cpu;
	}

	/*
	 * Nothing idle: the task is queued, on @prev_cpu unless it borrows
	 * virtual time and can take another CPU.
	 */
	return preempt_target(p, prev_cpu);
}

void BPF_STRUCT_OPS(bpfland_enqueue, struct task_struct *p, u64 enq_flags)
{
	s32 cpu = scx_bpf_task_cpu(p), idle;
	u64 bound, clock, floor, ceiling, vtime, request, deadline, now;
	bool wakeup = enq_flags & SCX_ENQ_WAKEUP, rotating = false;
	/* A real-time task took the CPU from @p in the middle of its slice. */
	bool cut = !no_focus && (enq_flags & SCX_ENQ_REENQ) && scx_bpf_task_running(p);
	task_ctx_t *tctx;
	cpu_ctx_t *here;
	const struct cpumask *scope;

	tctx = try_lookup_task_ctx(p);
	now = no_focus ? 0 : scx_bpf_now();
	if (tctx && !no_focus) {
		refresh_class(p, tctx, now);
		if (!wakeup && !(enq_flags & SCX_ENQ_REENQ))
			tctx->frame = false;
		else if (wakeup && !__COMPAT_is_enq_cpu_selected(enq_flags)) {
			frame_wake(tctx, now);
			tctx->given = tctx->patient = false;
		}
	}
	u64 slice = run_slice(tctx, now);
	scope = hidden_scope(p, tctx);
	cpu = queue_home(p, cpu);

	/*
	 * A task whose slice ops.tick() ended to move it: it goes to the CPU
	 * found then if that is still idle, and the claim keeps another CPU
	 * from sending a task there too. A task that slept in between is
	 * placed by its wakeup instead.
	 */
	if (tctx && tctx->target) {
		s32 dst = tctx->target - 1;

		tctx->target = 0;
		if (!wakeup && !is_pinned(p) && cpu_valid(dst) &&
		    allowed(p, dst) && (!scope || !fastest_core(dst)) && claim(dst)) {
			if (stats_enabled) {
				tctx->move_from = cpu;
				tctx->move_to = dst + 1;
			}
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL_ON | dst, slice, enq_flags | returns(p));
			scx_bpf_kick_cpu(dst, SCX_KICK_IDLE);
			return;
		}
		if (!wakeup)
			COUNT(move_failed);
	}

	/*
	 * A task that is to swap onto a better CPU is queued there, see
	 * rotate_due(), and none of the placements below apply to it. Look
	 * only with rotation on: the field is on a line nothing else here uses.
	 */
	if (rotate_ns && tctx && tctx->rotate_to) {
		s32 dst = tctx->rotate_to - 1;
		cpu_ctx_t *dctx = cpu_ctx(dst);

		tctx->rotate_to = 0;
		if (!wakeup && !scope && dctx && allowed(p, dst)) {
			cpu = dst;
			rotating = true;
		} else if (dctx) {
			WRITE_ONCE(dctx->rotate_pending, 0);
		}
	}

	/* Cover wakeups that bypassed select_cpu as well as expired slices. */
	cpu = hidden_home(p, scope, cpu);

	/*
	 * With ENQ_LAST the kernel hands over the last task of a CPU that
	 * found nothing else to run, instead of keeping it running. The task
	 * keeps its queue home: on a queue, the first CPU to run out of work would
	 * take it, and a task alone on its CPU would move at every slice. The
	 * CPU has made its pick by now and may be going idle, so it is told
	 * to look again. One that has to go to another CPU waits its turn in the
	 * queue there, as below.
	 */
	if ((enq_flags & SCX_ENQ_LAST) && !rotating && cpu == scx_bpf_task_cpu(p)) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice, enq_flags | returns(p));
		scx_bpf_kick_cpu(cpu, SCX_KICK_IDLE);
		return;
	}

	here = cpu_ctx(cpu);
	if (!tctx || !here) {
		if (!primary_all) {
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL_ON | cpu, slice_ns, enq_flags);
			scx_bpf_kick_cpu(cpu, SCX_KICK_IDLE);
		} else {
			scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, slice_ns, enq_flags);
		}
		return;
	}

	/*
	 * A wakeup the kernel queued to the task's CPU did not go through
	 * ops.select_cpu(). Give the task the same chance of an idle CPU
	 * here, and of running there at once.
	 */
	if (!__COMPAT_is_enq_cpu_selected(enq_flags) && (cut || !scx_bpf_task_running(p)) &&
	    !rotating && !is_pinned(p)) {
		idle = pick_idle_focus(p, cpu, tctx, now);
		/* Better a colder cache than to wait for a real-time task. */
		if (idle < 0 && cut && !scope)
			idle = pick_beyond(p, cpu);
		if (cut) {
			/* Nor is this the time to pass over a slow idle core. */
			if (idle < 0 && tctx->takes)
				idle = pick_focus(p, cpu, FOCUS_FRONT);
			tctx->takes = 0;
			look_again(here);
		}
		if (idle >= 0) {
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL_ON | idle, slice, enq_flags | returns(p));
			scx_bpf_kick_cpu(idle, SCX_KICK_IDLE);
			COUNT(direct);
			if (cut)
				COUNT(rescued);
			return;
		}
		/*
		 * Nothing idle: it may take another CPU, as from
		 * ops.select_cpu(), unless its own is about to go idle. The
		 * kernel queues a wakeup in the LLC only to a CPU left with
		 * nothing to run, which the idle search cannot see yet, or to
		 * one that a real-time task has.
		 */
		if (!scope && wakeup && (READ_ONCE(here->busy) || READ_ONCE(here->held) ||
					 scx_edq_nr_queued(&here->edq))) {
			cpu = preempt_target(p, cpu);
			here = cpu_ctx(cpu);
			if (!here) {
				scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, slice_ns, enq_flags);
				return;
			}
		} else if (tctx->takes) {
			/* It stays, and others may take the CPU it had claimed. */
			cpu_ctx_t *claimed = cpu_ctx(tctx->takes - 1);

			tctx->takes = 0;
			if (claimed)
				__sync_val_compare_and_swap(&claimed->reserved_until,
							    now + RESERVE_NS, 0);
		}
	}

	/* Every CPU is busy: go on here with the rest of the slice, first in line. */
	if (cut && cpu == scx_bpf_task_cpu(p)) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, p->scx.slice, enq_flags | SCX_ENQ_HEAD);
		return;
	}

	/* A slice is over, or the task is new. A waking one has chosen already. */
	if (!wakeup && !rotating && !scope && !(enq_flags & SCX_ENQ_REENQ)) {
		s32 dst = shorter_queue(p, tctx, cpu);

		if (dst != cpu && cpu_ctx(dst)) {
			cpu = dst;
			here = cpu_ctx(dst);
			if (!here)
				return;
			/* The time run there so far counts without this task. */
			advance(here, scx_bpf_now());
		}
	}

	rehome(tctx, cpu);

	/*
	 * The lag bound: a task is at most this far behind the clock, however
	 * long it slept, and at most this far ahead of it. It is less virtual
	 * time for a heavier task, as a slice is.
	 */
	now = scx_bpf_now();
	bound = scale_inverse(p, lag_bound_ns);
	clock = advance(here, now);
	floor = clock - bound;
	ceiling = clock + bound;
	vtime = tctx->vtime;
	if (time_before(vtime, floor))
		vtime = floor;
	else if (time_before(ceiling, vtime))
		vtime = ceiling;

	/*
	 * The app in front or a game, before other work, see below. It is picked
	 * before what was queued here for long, too, unless it had more than
	 * its share and what it may borrow: what draws and plays sound first, and
	 * among its like the one that asks for less. A game's workers are
	 * many, and take their turn with other work.
	 */
	bool first = wakeup && !no_focus && goes_first(tctx, now);
	bool over = first && !READ_ONCE(here->first);
	bool leads = first && (critical(tctx) || tctx->frame);
	bool owed = first && !tctx->patient && (leads || tctx->role != WORKER) &&
		    !time_before(clock, vtime);

	/* A waking task may borrow virtual time, see borrow(). */
	if (wakeup) {
		u64 placed = borrow(p, clock, vtime, tctx, now);

		if (placed != vtime)
			COUNT(borrowed);
		vtime = placed;
	}

	/*
	 * The deadline is where the task's virtual time is after what it asks
	 * for, see task_request(). Tachi: but no further than the CPU gets in
	 * two seconds, and the task is eligible by then.
	 */
	request = effective_request(tctx, now);
	deadline = bound_deadline(clock, vtime + scale_inverse(p, request),
				  here->load, here->cap);
	if (time_before(deadline, vtime))
		vtime = deadline;
	tctx->vtime = vtime;
	if (owed) {
		u64 early = clock - (leads ? 3 : 2) * lag_bound_ns + scale_inverse(p, request);

		if (time_before(early, deadline))
			deadline = early;
	}
	/* Set before the node is visible: worse CPUs leave it, see steal_from(). */
	tctx->rotating = rotating;
	if (rotating)
		COUNT(rotated);
	/* Snapshot before publishing the task to competing dispatchers. */
	u64 guard = granularity(tctx, now);
	bool takes = tctx->takes, given = tctx->given;
	tctx->takes = 0;
	bool pressing = !no_focus && (tctx->frame || critical(tctx) || tctx->queue_us > 500);
	queue_insert(p, tctx, cpu, slice, deadline, vtime, enq_flags);
	/* That CPU may have found its queue empty a moment ago. */
	if (cpu != scx_bpf_task_cpu(p))
		scx_bpf_kick_cpu(cpu, SCX_KICK_IDLE);
	/* What runs there is about to sleep, or @p has time. */
	if (given && wakeup)
		return;
	if (tctx->patient && wakeup) {
		COUNT(early);
		return;
	}

	/*
	 * Wakeup preemption. The task running here was the eligible one with
	 * the earliest deadline when it was picked, and keeps the CPU for its
	 * slice. A task that wakes eligible, if eligibility is asked for,
	 * asking for less than the running one and with an earlier deadline,
	 * takes the CPU now: the running task goes back in the queue, charged
	 * for what it ran. Two tasks that ask for the same do not preempt
	 * each other, which keeps a load of tasks that all sleep from
	 * switching at every wakeup.
	 *
	 * A CPU is also left alone for a while after a task starts running on
	 * it, and after it is preempted. A task that takes the CPU gets to do
	 * some work before the next one takes it, however many wake up in a
	 * row, and the one waking waits for that long at most. Not so the
	 * app in front or a game before other work.
	 */
	if (!no_preempt && wakeup && !READ_ONCE(here->held) &&
	    request < here->running_request &&
	    (no_eligibility || !time_before(clock, vtime)) &&
	    time_before(deadline, here->running_deadline) &&
	    (over || !time_before(now, here->preempt_after))) {
		u64 old = READ_ONCE(here->preempt_after);
		u64 end = READ_ONCE(here->finish_at);
		if ((!no_focus && ((here->protected_run && !pressing) ||
		    (time_before(now, end) && end - now < (pressing ? 20000 : 80000)))) ||
		    (time_before(now, old) && !over) ||
		    __sync_val_compare_and_swap(&here->preempt_after, old, now + guard) != old) {
			COUNT(avoided);
			if (!takes)
				return;
		} else {
			COUNT(preempts);
			if (takes)
				COUNT(taken);
			scx_bpf_kick_cpu(cpu, SCX_KICK_PREEMPT);
			return;
		}
	}

	/*
	 * An idle CPU can take it from here. Not for a wakeup: the idle search
	 * of ops.select_cpu(), or the one above for a wakeup that skipped it,
	 * has just found nothing idle. A task put back at the end of its slice
	 * or after a preemption had no search, and a CPU left idle in the
	 * meantime would sleep through it: that is what the kick is for, as
	 * nothing balances otherwise. Nor had a task that passed over a slow idle
	 * core for a fast one it then did not get.
	 */
	if ((!wakeup || takes) && !rotating) {
		idle = scope ? pick_in(p, scope, false) : pick_stealer(p, cpu);
		if (idle >= 0)
			scx_bpf_kick_cpu(idle, SCX_KICK_IDLE);
	}
}

void BPF_STRUCT_OPS(bpfland_dispatch, s32 cpu, struct task_struct *prev)
{
	cpu_ctx_t *here = cpu_ctx(cpu);
	bool handover = false;

	/* The real-time task that had the CPU is done. */
	if (here && here->held)
		here->held = false;

	/*
	 * A task is queued here to swap places with the one whose slice has
	 * ended, see rotation_target(): that one does not keep the CPU.
	 */
	if (here && READ_ONCE(here->rotate_pending)) {
		WRITE_ONCE(here->rotate_pending, 0);
		handover = true;
	}

	/* An idle fast core called for the task that ran here, see call_up(). */
	if (here && READ_ONCE(here->called_by)) {
		s32 dst = here->called_by - 1;
		task_ctx_t *tctx = prev ? try_lookup_task_ctx(prev) : NULL;

		WRITE_ONCE(here->called_by, 0);
		if (tctx && (prev->scx.flags & SCX_TASK_QUEUED) && !tctx->target &&
		    allowed(prev, dst) && is_idle(dst) && worth_a_call(prev, tctx, cpu, scx_bpf_now())) {
			tctx->target = dst + 1;
			COUNT(called);
		}
	}

	/* Before the one that ran here may go on: it could do so forever. */
	if (!handover && move_overdue(cpu))
		return;

	u64 next_slice;
	if (prev && !handover && keep_running(prev, cpu, &next_slice)) {
		scx_bpf_task_set_slice(prev, next_slice);
		return;
	}

	/*
	 * The eligible task with the earliest deadline, or the one with the
	 * earliest deadline of all if eligibility is not asked for.
	 */
	if (move_own(cpu, here ? here->clock : 0))
		return;
	/* No slot left: the kernel hands over what there is and calls again. */
	if (!scx_bpf_dispatch_nr_slots())
		return;
	/*
	 * The queue is empty. The task that ran here, if still runnable, is
	 * queued back as soon as this returns: clearing the queued bit now
	 * and setting it again then is two atomic writes per switch to a word
	 * other CPUs share. Leave the bit to the next CPU that finds the queue
	 * empty.
	 */
	if (!prev || !(prev->scx.flags & SCX_TASK_QUEUED))
		queued_check(cpu);

	if (steal(cpu)) {
		COUNT(steals);
		return;
	}
	if (!scx_bpf_dispatch_nr_slots())
		return;
	if (!prev || !(prev->scx.flags & SCX_TASK_QUEUED)) {
		call_up(cpu);
		return;
	}
	/* With no alternative, keep runnable work even if it is ahead of the clock. */
	if (prev && !handover && (prev->scx.flags & SCX_TASK_QUEUED) &&
	    (primary_all || allowed(prev, cpu))) {
		task_ctx_t *tctx = try_lookup_task_ctx(prev);

		if (tctx && !tctx->target && !(rotate_ns && tctx->rotate_to) && !stays(prev) &&
		    (no_focus || tctx->focus != FOCUS_HIDDEN || !fastest_core(cpu) ||
		     !hidden_scope(prev, tctx)))
			scx_bpf_task_set_slice(prev, run_slice(tctx, scx_bpf_now()));
	}
}

void BPF_STRUCT_OPS(bpfland_tick, struct task_struct *p)
{
	task_ctx_t *tctx;
	s32 dst, cpu = scx_bpf_task_cpu(p);
	u64 now;

	/* Move existing CPU-bound work into the primary domain even when it is full. */
	if (!primary_all && !primary_cpus[idx(scx_bpf_task_cpu(p))] && uses_primary(p)) {
		scx_bpf_task_set_slice(p, 0);
		return;
	}
	tctx = try_lookup_task_ctx(p);
	if (!tctx)
		return;
	now = scx_bpf_now();
	if (!no_focus)
		refresh_class(p, tctx, now);
	cpu_ctx_t *here = cpu_ctx(cpu);
	if (here && speed_known())
		speed_tick(cpu, here, tctx, now);
	if (here && !time_before(now, here->finish_at))
		look_again(here);
	/*
	 * What a waking task has to beat is what this one would be put back
	 * with now. With the deadline it started with, a task alone on its CPU
	 * for some 20 ms could not be interrupted: the app in front waited for
	 * the end of its slice.
	 */
	if (here && !no_focus) {
		u64 ran = now - tctx->started_at;

		if (here->cap && here->cap < 1024)
			ran = ran * here->cap / 1024;
		here->running_deadline = tctx->vtime +
			scale_inverse(p, ran + here->running_request);
	}
	/* What the task is, and what the machine saves, change while it runs. */
	if (here)
		here->climbs = worth_a_call(p, tctx, cpu, now);
	/* It did not sleep after all: the other one's turn, and an idle CPU is
	 * told to come for this one. */
	if (gives_way(tctx, cpu)) {
		tctx->gives = 0;
		scx_bpf_task_set_slice(p, 0);
		return;
	}
	/*
	 * Only a task that does not sleep is moved: one that does is placed
	 * again at its next wakeup, and chasing it would cost its cache for
	 * nothing.
	 */
	if (task_request(tctx) < slice_ns || is_pinned(p))
		return;
	/* A uniform, non-SMT cluster has no local improvement to search for.
	 * Avoid querying idle masks at every tick for ordinary work there. */
	if (!smt_enabled && (!packing() || tier_of(cpu) <= llc_tier_of(cpu))) {
		if (no_focus || !packing() ||
		    (tctx->focus != FOCUS_HIDDEN && !goes_fast(tctx, now) &&
		     !sinks(tctx, now) && !climbs(tctx, cpu, now)))
			return;
	} else if (idle_empty()) {
		return;
	}
	dst = focus_tick_target(p, tctx, cpu, now);
	if (dst >= 0) {
		tctx->target = dst + 1;
		scx_bpf_task_set_slice(p, 0);
		return;
	}
	/* BPFLand's balancer would take these up to a better tier again. */
	if ((!no_focus && (tctx->focus == FOCUS_HIDDEN || sinks(tctx, now))) ||
	    (!smt_enabled && tier_of(cpu) <= llc_tier_of(cpu)))
		return;
	dst = balance_target(p, cpu);
	if (dst >= 0) {
		tctx->target = dst + 1;
		scx_bpf_task_set_slice(p, 0);
	}
}

void BPF_STRUCT_OPS(bpfland_runnable, struct task_struct *p, u64 enq_flags)
{
	s32 cpu = scx_bpf_task_cpu(p);
	task_ctx_t *tctx;
	cpu_ctx_t *home;
	u64 now, clock, weight;

	tctx = try_lookup_task_ctx(p);
	home = cpu_ctx(cpu);
	if (!tctx || !home)
		return;

	/*
	 * The time run here so far counts at the load without this task, or,
	 * for a wakeup, with it, see advance_wakeup().
	 */
	now = scx_bpf_now();
	if (!no_focus && (enq_flags & SCX_ENQ_WAKEUP))
		tctx->wake_us = (u32)(now >> 10);
	if (enq_flags & SCX_ENQ_WAKEUP)
		clock = advance_wakeup(home, p, now);
	else
		clock = advance(home, now);

	if (!no_vlag) {
		/*
		 * The task comes back with the lag it left with, against the
		 * clock of the CPU it comes back on: what the clock did in the
		 * meantime is neither owed to the task nor forgiven.
		 */
		tctx->vtime = clock - tctx->vlag;
		tctx->home = cpu;
	} else {
		rehome(tctx, cpu);
	}
	weight = task_weight(p);
	tctx->counted = weight;
	__sync_fetch_and_add(&home->load, weight);
}

void BPF_STRUCT_OPS(bpfland_running, struct task_struct *p)
{
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now, request;
	task_ctx_t *tctx;
	cpu_ctx_t *here;

	tctx = try_lookup_task_ctx(p);
	if (!tctx)
		return;
	WRITE_ONCE(tctx->state, TASK_NONE);
	/* Its wait is over, see move_overdue(). */
	WRITE_ONCE(tctx->node.node.since, 0);

	now = scx_bpf_now();
	if (!no_focus)
		refresh_class(p, tctx, now);
	if (stats_enabled && tctx->move_to) {
		if (tctx->move_to == cpu + 1) {
			u32 nr = CLAMP(nr_place_tiers, 1, MAX_TIERS);
			u32 from = speed_of_tier(tier_of(tctx->move_from), nr);
			u32 to = speed_of_tier(tier_of(cpu), nr);

			COUNT(balanced);
			if (to < from)
				COUNT(promoted);
			else if (to > from)
				COUNT(demoted);
		} else {
			COUNT(move_failed);
		}
		tctx->move_to = 0;
	}
	if (!no_focus) {
		if (tctx->wake_us) {
			u32 waited = (u32)(now >> 10) - tctx->wake_us;
			tctx->queue_us = (3 * tctx->queue_us + MIN(waited, 16000U)) / 4;
			/* A late producer overrides the slow GPU sample immediately.
			 * Never cancel thermal protection or an explicit saver mode. */
			if (READ_ONCE(gpu_busy) && in_game(tctx) && critical(tctx) &&
			    (waited > 800 || (tctx->frame && waited > 250)))
				WRITE_ONCE(backlog_until, now + 2 * (u64)CLAMP(
					    READ_ONCE(display_period), 8000000U, 33000000U));
			tctx->wake_us = 0;
		}
		if (tctx->last_cpu && llc_of(tctx->last_cpu - 1) != llc_of(cpu))
			tctx->moved_us = now >> 10;
		tctx->last_cpu = cpu + 1;
	}
	/* The CPU the task runs on is not always the one it was queued on. */
	rehome(tctx, cpu);
	tctx->started_at = now;
	tctx->gave = false;

	/* How long it has run on worse CPUs, see rotate_due(). */
	tctx->rotating = false;
	if (rotate_ns) {
		if (tier_of(cpu) <= llc_tier_of(cpu)) {
			tctx->lower_at = 0;
			if (!tctx->upper_at)
				tctx->upper_at = now;
		} else {
			tctx->upper_at = 0;
			if (!tctx->lower_at)
				tctx->lower_at = now;
		}
	}

	/* What a waking task has to beat to take the CPU, see ops.enqueue(). */
	here = cpu_ctx(cpu);
	if (here) {
		/* The clock runs from here on, see advance(). */
		advance(here, now);
		if (!no_focus)
			here->cap = work_scale(cpu);
		here->busy = true;
		here->held = false;
		/* What a slow core left here has its turn: no need to look again. */
		if (READ_ONCE(here->left_by) && !scx_edq_nr_queued(&here->edq))
			WRITE_ONCE(here->left_by, 0);
		request = effective_request(tctx, now);
		here->preempt_after = now + granularity(tctx, now);
		here->protected_run = critical(tctx) || tctx->frame;
		here->first = goes_first(tctx, now);
		here->finish_at = tctx->typical_ns > tctx->elapsed_ns &&
				  tctx->typical_ns - tctx->elapsed_ns < run_slice(tctx, now) ?
				  now + tctx->typical_ns - tctx->elapsed_ns : 0;
		here->climbs = worth_a_call(p, tctx, cpu, now);
		here->parallel = !no_focus && parallel_work(tctx) && fastest_core(cpu);
		if (here->parallel)
			__sync_fetch_and_add(&active_parallel, 1);
		here->running_request = request;
		here->running_deadline = tctx->vtime + scale_inverse(p, request);
		if (rotate_ns)
			WRITE_ONCE(here->running_upper_at, tctx->upper_at);
		long_running(here, task_request(tctx));
		if (speed_known())
			speed_running(cpu, here, tctx, now);
	}
}

void BPF_STRUCT_OPS(bpfland_stopping, struct task_struct *p, bool runnable)
{
	task_ctx_t *tctx;
	cpu_ctx_t *home;

	tctx = try_lookup_task_ctx(p);
	if (!tctx)
		return;
	home = charge(p, tctx, scx_bpf_now());
	if (home) {
		home->busy = false;
		/* Stopped with some of its slice left: only a real-time task does that. */
		home->held = runnable && p->scx.slice;
		if (home->parallel) {
			home->parallel = false;
			__sync_fetch_and_sub(&active_parallel, 1);
		}
		if (rotate_ns)
			WRITE_ONCE(home->running_upper_at, 0);
		long_stopping(home);
	}
}

void BPF_STRUCT_OPS(bpfland_quiescent, struct task_struct *p, u64 deq_flags)
{
	task_ctx_t *tctx;
	cpu_ctx_t *home;
	u64 clock, weight;

	tctx = try_lookup_task_ctx(p);
	if (!tctx)
		return;

	/*
	 * The task sleeps: what it ran since the last sleep goes into its
	 * average, a quarter of it at a time, and a new burst begins.
	 */
	if (deq_flags & SCX_DEQ_SLEEP) {
		u64 burst = MIN(tctx->burst, slice_ns);

		/* The CPU its last tick found is out of date when it wakes. */
		tctx->target = 0;

		if (!no_focus) {
			/* Did it sleep right after it woke another? See left_to(). */
			if (tctx->woke_us) {
				if ((u32)(scx_bpf_now() >> 10) - tctx->woke_us <= GIVES_US)
					tctx->gives = MIN(tctx->gives + 1, GIVES);
				else
					tctx->gives = 0;
			}
			tctx->woke_us = scx_bpf_now() >> 10;
			u32 elapsed = MIN(tctx->elapsed_ns, 16000000U);
			u32 work = MIN(tctx->burst, 16000000ULL);
			if (work)
				tctx->work_ns = tctx->work_ns ? (3 * tctx->work_ns + work) / 4 : work;
			if (elapsed)
				tctx->typical_ns = tctx->typical_ns ?
					(3 * tctx->typical_ns + elapsed) / 4 : elapsed;
			if (elapsed && elapsed < slice_ns / 4)
				tctx->short_runs = MIN(tctx->short_runs + 1, 4);
			else if (tctx->short_runs)
				tctx->short_runs--;
			tctx->elapsed_ns = tctx->fanout = 0;
			tctx->frame = false;
		}
		tctx->burst_avg = (tctx->burst_avg * 3ULL + burst) / 4;
		tctx->burst = 0;
		if (rotate_ns)
			tctx->upper_at = 0;
	}

	home = cpu_ctx(tctx->home);
	if (!home)
		return;
	/* The time run here so far counts at the load with this task. */
	clock = advance(home, scx_bpf_now());
	tctx->vlag = clock - tctx->vtime;
	weight = tctx->counted;
	if (weight) {
		__sync_fetch_and_sub(&home->load, weight);
		tctx->counted = 0;
	}
}

/*
 * The kernel takes a task the scheduler holds back: out of the queue it waits
 * in, or away from the CPU that is moving it to its local DSQ, which then
 * finds the state changed and lets go.
 */
void BPF_STRUCT_OPS(bpfland_dequeue, struct task_struct *p, u64 deq_flags)
{
	task_ctx_t *tctx;
	cpu_ctx_t *cctx;
	u32 state;

	tctx = try_lookup_task_ctx(p);
	if (!tctx)
		return;
	state = __sync_lock_test_and_set(&tctx->state, TASK_NONE);
	if (state != TASK_ENQUEUED)
		return;
	cctx = cpu_ctx(tctx->queued_on);
	if (!cctx)
		return;
	/* -EINVAL: a CPU popped the node first, and will find the state changed. */
	scx_edq_remove(&cctx->edq, &tctx->node);
}

void BPF_STRUCT_OPS(bpfland_set_weight, struct task_struct *p, u32 weight)
{
	u64 old, new, clock, lag, size;
	task_ctx_t *tctx;
	cpu_ctx_t *home;
	bool ahead;

	/*
	 * A runnable task whose weight changes: the load follows it at once,
	 * and the task keeps its lag in real time, as fair.c's
	 * reweight_entity() keeps it.
	 */
	tctx = try_lookup_task_ctx(p);
	if (!tctx)
		return;
	old = tctx->counted;
	new = task_weight(p);
	if (!old || !new || old == new)
		return;
	home = cpu_ctx(tctx->home);
	if (!home)
		return;

	clock = advance(home, scx_bpf_now());
	__sync_fetch_and_add(&home->load, new - old);
	tctx->counted = new;

	/* The lag is signed, and BPF divides only unsigned: scale its magnitude. */
	lag = clock - tctx->vtime;
	ahead = (s64)lag < 0;
	size = ahead ? -lag : lag;
	size = size * old / new;
	lag = ahead ? -size : size;
	tctx->vtime = clock - lag;
}

void BPF_STRUCT_OPS(bpfland_update_idle, s32 cpu, bool idle)
{
	u32 llc;

	TOUCH_ARENA();
	if (speed_known()) {
		cpu_ctx_t *c = cpu_ctx(cpu);

		if (c) {
			speed_count(c, scx_bpf_now() >> 10, !c->resting);
			WRITE_ONCE(c->resting, idle);
			if (idle && c->perf)
				speed_timer_start();
		}
	}

	/* A core that goes idle as a whole sets the hint of its LLC. */
	if (!idle || !smt_enabled || !cpu_valid(cpu))
		return;
	llc = idx(llc_of(cpu));
	if (READ_ONCE(llc_idle_cores[llc]) || !core_idle(cpu))
		return;
	WRITE_ONCE(llc_idle_cores[llc], 1);
}

void BPF_STRUCT_OPS(bpfland_dump_cpu, struct scx_dump_ctx *dctx, s32 cpu, bool idle)
{
	cpu_ctx_t *cctx = cpu_ctx(cpu);

	if (!cctx)
		return;
	scx_bpf_dump("bpfland queued=%llu clock=%llu load=%llu running_request=%llu queued_bit=%d",
		     scx_edq_nr_queued(&cctx->edq), cctx->clock, cctx->load,
		     cctx->running_request, queued_test(cpu));
}

void BPF_STRUCT_OPS(bpfland_dump_task, struct scx_dump_ctx *dctx, struct task_struct *p)
{
	task_ctx_t *tctx = try_lookup_task_ctx(p);

	if (!tctx)
		return;
	scx_bpf_dump("bpfland state=%u queued_on=%d hold=%d vtime=%llu home=%d request=%llu",
		     tctx->state, tctx->queued_on, tctx->node.holdcnt, tctx->vtime,
		     tctx->home, task_request(tctx));
}

void BPF_STRUCT_OPS(bpfland_enable, struct task_struct *p)
{
	s32 cpu = scx_bpf_task_cpu(p);
	task_ctx_t *tctx;
	cpu_ctx_t *here;

	tctx = try_lookup_task_ctx(p);
	if (!tctx)
		return;
	/*
	 * A new task starts on the clock, owed nothing and owing nothing, and
	 * asking for a whole slice until it has shown that it sleeps.
	 */
	tctx->burst_avg = slice_ns;
	tctx->vlag = 0;
	/* It may have been woken long ago and run as a real-time task since. */
	tctx->wake_us = 0;
	WRITE_ONCE(tctx->node.node.since, 0);
	tctx->home = cpu;
	here = cpu_ctx(cpu);
	if (here)
		tctx->vtime = here->clock;
	scx_bpf_task_set_dsq_vtime(p, (u64)tctx);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(bpfland_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	struct task_ctx_ref *ref;
	task_ctx_t *tctx;

	ref = bpf_task_storage_get(&task_ctx_stor, p, 0,
				   BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!ref)
		return -ENOMEM;
	tctx = scx_alloc(&task_ctx_allocator);
	if (!tctx)
		return -ENOMEM;
	/*
	 * No memset: LLVM 19 expands one on arena memory through the uncast
	 * pointer and the verifier rejects the program, see
	 * scx_edq_task_init(). Adjacent zero stores can be folded into the
	 * same thing, hence WRITE_ONCE for those.
	 */
	scx_edq_task_init(&tctx->node);
	tctx->id = task_id(p);
	tctx->queued_on = -1;
	WRITE_ONCE(tctx->state, TASK_NONE);
	WRITE_ONCE(tctx->slice, 0);
	WRITE_ONCE(tctx->enq_flags, 0);
	WRITE_ONCE(tctx->vtime, 0);
	tctx->home = scx_bpf_task_cpu(p);
	tctx->target = 0;
	tctx->rotate_to = 0;
	tctx->rotating = false;
	WRITE_ONCE(tctx->lower_at, 0);
	WRITE_ONCE(tctx->upper_at, 0);
	WRITE_ONCE(tctx->counted, 0);
	WRITE_ONCE(tctx->vlag, 0);
	WRITE_ONCE(tctx->started_at, 0);
	WRITE_ONCE(tctx->burst, 0);
	WRITE_ONCE(tctx->burst_avg, slice_ns);
	WRITE_ONCE(tctx->class_at, 0);
	WRITE_ONCE(tctx->chain_until, 0);
	tctx->focus = FOCUS_NORMAL;
	tctx->urgent = false;
	tctx->move_to = 0;
	tctx->move_from = 0;
	tctx->last_cpu = 0;
	tctx->frame = false;
	tctx->moved_us = 0;
	tctx->role = 0;
	tctx->traits = 0;
	tctx->short_runs = 0;
	tctx->class_epoch = 0;
	tctx->elapsed_ns = tctx->typical_ns = tctx->work_ns = tctx->queue_us = tctx->wake_us = 0;
	tctx->last_wake = tctx->producer_us = tctx->peer = tctx->near_cpu = 0;
	tctx->producer = tctx->cadence = tctx->fanout = tctx->frame_hits = tctx->depth = 0;
	ref->tctx = tctx;

	return 0;
}

void BPF_STRUCT_OPS(bpfland_exit_task, struct task_struct *p,
		    struct scx_exit_task_args *args)
{
	struct task_ctx_ref *ref;
	task_ctx_t *tctx;
	int ret;

	TOUCH_ARENA();
	ref = bpf_task_storage_get(&task_ctx_stor, p, 0, 0);
	if (!ref || !ref->tctx)
		return;
	tctx = ref->tctx;
	ref->tctx = NULL;
	ret = scx_edq_task_detach(&tctx->node);
	if (ret) {
		scx_bpf_error("EDQ detach failed for pid %d: %d", p->pid, ret);
		return;
	}
	scx_free(&task_ctx_allocator, tctx);
}

/*
 * Return one CPU's SD_ASYM_PACKING state and arch_asym_cpu_priority(), for
 * the loader to rank the CPUs with, between load and attach.
 */
SEC("syscall")
int bpfland_cpu_priority(struct cpu_priority_args *args)
{
	u64 cpu = args->cpu;
	int priority;

	args->priority = 0;
	args->asym_packing = 0;
	if (cpu > INT_MAX || !&sched_core_priority || !&sd_asym_packing)
		return 0;
	priority = cpu_priority(cpu);
	if (priority < 0 || !cpu_asym_packing_dom(cpu))
		return 0;
	args->priority = priority;
	args->asym_packing = 1;

	return 0;
}

/* A cpumask of the @len CPUs listed in @cpus from @base. */
static struct bpf_cpumask *domain_mask(const volatile u16 *cpus, u32 base, u32 len)
{
	struct bpf_cpumask *mask;
	u32 k;

	mask = bpf_cpumask_create();
	if (!mask)
		return NULL;
	bpf_for(k, 0, len)
		bpf_cpumask_set_cpu(cpus[idx(base + k)], mask);

	return mask;
}

static void install_mask(struct mask_slot *slot, struct bpf_cpumask *mask)
{
	mask = bpf_kptr_xchg(&slot->mask, mask);
	if (mask)
		bpf_cpumask_release(mask);
}

/* Fill the cpumask of every LLC and node, and the scratch mask of every CPU. */
static int init_masks(void)
{
	struct bpf_cpumask *mask;
	struct mask_slot *slot;
	u32 i, dom, key, zero = 0;

	if (!primary_all) {
		slot = bpf_map_lookup_elem(&primary_masks, &zero);
		if (!slot)
			return -ENOMEM;
		mask = bpf_cpumask_create();
		if (!mask)
			return -ENOMEM;
		bpf_for(i, 0, nr_cpus) {
			if (primary_cpus[idx(i)])
				bpf_cpumask_set_cpu(i, mask);
		}
		install_mask(slot, mask);
	}

	if (!no_focus && packing() && nr_place_tiers > 1) {
		key = MAX_TIERS;
		slot = bpf_map_lookup_elem(&all_tier_masks, &key);
		if (!slot)
			return -ENOMEM;
		mask = bpf_cpumask_create();
		if (!mask)
			return -ENOMEM;
		bpf_for(i, 0, nr_cpus) {
			if (cpu_capacity[idx(i)] && !fastest_core(i))
				bpf_cpumask_set_cpu(i, mask);
		}
		install_mask(slot, mask);
	}

	bpf_for(i, 0, nr_cpus) {
		/*
		 * Every LLC and node with a CPU is the domain of one. The key
		 * is a copy: a variable whose address the lookup takes is
		 * reloaded without its bounds.
		 */
		dom = idx(llc_of(i));
		key = dom;
		slot = bpf_map_lookup_elem(&llc_masks, &key);
		if (slot && !slot->mask) {
			mask = domain_mask(llc_cpus, llc_base[idx(dom)], llc_len[idx(dom)]);
			if (!mask)
				return -ENOMEM;
			install_mask(slot, mask);
		}

		dom = idx(node_of(i));
		key = dom;
		slot = bpf_map_lookup_elem(&node_masks, &key);
		if (slot && !slot->mask) {
			mask = domain_mask(node_cpus, node_base[idx(dom)], node_len[idx(dom)]);
			if (!mask)
				return -ENOMEM;
			install_mask(slot, mask);
		}

		if (!cpu_capacity[idx(i)])
			continue;
		/* The tier masks, filled a CPU at a time. */
		key = idx(llc_of(i)) * MAX_TIERS + (tier_of(i) & (MAX_TIERS - 1));
		slot = bpf_map_lookup_elem(&tier_masks, &key);
		if (slot) {
			if (!slot->mask) {
				mask = bpf_cpumask_create();
				if (!mask)
					return -ENOMEM;
				install_mask(slot, mask);
			}
			bpf_rcu_read_lock();
			mask = slot->mask;
			if (mask)
				bpf_cpumask_set_cpu(i, mask);
			bpf_rcu_read_unlock();
		}

		/* Tachi: the machine-wide tier masks, the same way. */
		key = tier_of(i) & (MAX_TIERS - 1);
		slot = bpf_map_lookup_elem(&all_tier_masks, &key);
		if (slot) {
			if (!slot->mask) {
				mask = bpf_cpumask_create();
				if (!mask)
					return -ENOMEM;
				install_mask(slot, mask);
			}
			bpf_rcu_read_lock();
			mask = slot->mask;
			if (mask)
				bpf_cpumask_set_cpu(i, mask);
			bpf_rcu_read_unlock();
		}

		slot = bpf_map_lookup_percpu_elem(&scratch_masks, &zero, i);
		if (!slot)
			continue;
		mask = bpf_cpumask_create();
		if (!mask)
			return -ENOMEM;
		install_mask(slot, mask);
	}

	return 0;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(bpfland_init)
{
	u64 bytes, pages;
	int ret;

	if (nr_cpus > MAX_CPUS || nr_cpus != scx_bpf_nr_cpu_ids())
		return -EINVAL;

	/* The CPU contexts, zeroed, which is an empty queue and a clock at 0. */
	bytes = (u64)nr_cpus * sizeof(struct cpu_ctx);
	pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
	cpu_ctxs = bpf_arena_alloc_pages(&arena, NULL, pages, NUMA_NO_NODE, 0);
	if (!cpu_ctxs)
		return -ENOMEM;
	/* Tachi: each CPU's capacity, for its clock, see advance_by(). */
	if (!no_focus) {
		u32 i;

		bpf_for(i, 0, nr_cpus) {
			cpu_ctx_t *c = cpu_ctx(i);

			if (!c)
				continue;
			c->cap = cpu_capacity[idx(i)];
			/* The kernel starts every CPU at full speed, idle or not. */
			c->perf = SPEED_FULL;
			c->resting = true;
			c->perf_at = c->used_at = scx_bpf_now() >> 10;
		}
	}
	if (speed_known()) {
		u32 key = 0;
		struct speed_timer *t = bpf_map_lookup_elem(&speed_timers, &key);

		if (!t || bpf_timer_init(&t->timer, &speed_timers, CLOCK_MONOTONIC) ||
		    bpf_timer_set_callback(&t->timer, speed_rest))
			return -EINVAL;
		speed_timer_start();
	}

	/* On lines of its own: CPUs that run two tasks whose contexts share
	 * a line take it from each other at every switch. */
	ret = scx_alloc_init(&task_ctx_allocator, sizeof(struct task_ctx), CACHE_LINE);
	if (ret)
		return ret;

	return init_masks();
}

void BPF_STRUCT_OPS(bpfland_exit, struct scx_exit_info *ei)
{
	u32 kind = ei->kind;

	UEI_RECORD(uei, ei);
	bpf_ringbuf_output(&ended, &kind, sizeof(kind), BPF_RB_FORCE_WAKEUP);
}

SCX_OPS_DEFINE(tachi_ops,
	       .select_cpu		= (void *)bpfland_select_cpu,
	       .enqueue			= (void *)bpfland_enqueue,
	       .dequeue			= (void *)bpfland_dequeue,
	       .dispatch		= (void *)bpfland_dispatch,
	       .tick			= (void *)bpfland_tick,
	       .runnable		= (void *)bpfland_runnable,
	       .running			= (void *)bpfland_running,
	       .stopping		= (void *)bpfland_stopping,
	       .quiescent		= (void *)bpfland_quiescent,
	       .cgroup_set_weight	= (void *)tachi_weight_changed,
	       .set_weight		= (void *)bpfland_set_weight,
	       .update_idle		= (void *)bpfland_update_idle,
	       .dump_cpu		= (void *)bpfland_dump_cpu,
	       .dump_task		= (void *)bpfland_dump_task,
	       .enable			= (void *)bpfland_enable,
	       .init_task		= (void *)bpfland_init_task,
	       .exit_task		= (void *)bpfland_exit_task,
	       .init			= (void *)bpfland_init,
	       .exit			= (void *)bpfland_exit,
	       .timeout_ms		= 10000,
	       .name			= "tachi");
