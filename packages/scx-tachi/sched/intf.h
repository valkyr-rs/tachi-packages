/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2024 Andrea Righi <andrea.righi@linux.dev>
 *
 * This software may be used and distributed according to the terms of the GNU
 * General Public License version 2.
 */
#ifndef __INTF_H
#define __INTF_H

#include <limits.h>

#define MAX(x, y) ((x) > (y) ? (x) : (y))
#define MIN(x, y) ((x) < (y) ? (x) : (y))
#define CLAMP(val, lo, hi) MIN(MAX(val, lo), hi)
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

enum consts {
	NSEC_PER_USEC = 1000ULL,
	NSEC_PER_MSEC = (1000ULL * NSEC_PER_USEC),
	NSEC_PER_SEC = (1000ULL * NSEC_PER_MSEC),

	/* The most CPUs, LLCs and nodes the scheduler handles. */
	MAX_CPUS = 1024,
	/* The words of the queued mask, 256 cache lines. */
	QUEUED_WORDS = 2048,
};

#ifndef __VMLINUX_H__
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;

typedef signed char s8;
typedef signed short s16;
typedef signed int s32;
typedef signed long s64;

typedef int pid_t;
#endif /* __VMLINUX_H__ */

/* The raw DRM hook writes one independent estimate per display pipe. */
struct flip_timing {
	u64 last_ns;
	u32 period_ns;
	u32 seq;
	u8 stable;
	u8 late;
};

/*
 * What each CPU counts for the statistics, in a per-CPU map that user space
 * sums: only the CPU a callback runs on writes its counters.
 */
struct counters {
	u64 learned, redirected, avoided;
	/* Moved to an idle CPU when a real-time task took theirs. */
	u64 rescued;
	/* Frames a game handed over, seen without the Vulkan loader. */
	u64 handed;
	/* Queued on a CPU with less to do. */
	u64 levelled;
	/* Fast cores taken from other work with only slow ones idle. */
	u64 taken;
	/* Woken on the CPU of a task that was about to sleep. */
	u64 given;
	/* Work on a slower core that an idle fast one called for. */
	u64 called;
	/* A steady game's helpers that waited, their frame being early. */
	u64 early;
	u64 cross_llc;
	u64 frame_wakes;
	/* Wakeups sent straight to an idle CPU. */
	u64 direct;
	/* Wakeups placed on borrowed virtual time. */
	u64 borrowed;
	/* Wakeups queued on another CPU to take it, and searches that found none. */
	u64 moved;
	u64 missed;
	/* Preemptions of a running task by a waking one. */
	u64 preempts;
	/* Tasks taken from another CPU's queue. */
	u64 steals;
	/* Running tasks moved by the tick to a better idle CPU. */
	u64 balanced;
	/* Tasks handed from a worse CPU to a CPU of the best tier. */
	u64 rotated;
	/* Tachi: wakeups of urgent tasks, and of hidden apps, placed by rank. */
	u64 front;
	u64 hidden;
	/* Tachi: tasks made urgent by an urgent waker, and moved by the tick by what they are. */
	u64 chained;
	/* Confirmed moves by physical speed and unsuccessful tick requests. */
	u64 promoted;
	u64 demoted;
	u64 move_failed;
};

/*
 * In and out of bpfland_cpu_priority(): the CPU, and its packing priority
 * and whether its domains pack asymmetrically.
 */
struct cpu_priority_args {
	u64 cpu;
	s64 priority;
	u64 asym_packing;
};

#endif /* __INTF_H */
