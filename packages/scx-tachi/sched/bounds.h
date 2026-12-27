/* SPDX-License-Identifier: GPL-2.0 */
/*
 * How far off a deadline may be. Plain C, shared by the scheduling code and
 * its test (tests/bounds-test.c).
 */
#pragma once

/* The longest a queued task is to wait, well below the watchdog's limit
 * (timeout_ms): one task over that ends the scheduler for everybody. */
#define MAX_WAIT_NS	2000000000ULL
/*
 * That holds for the load there is when it is queued. Heavy tasks that come
 * later slow the clock down, and it would wait far longer: one nice -20 task
 * that never sleeps is enough. So each CPU looks, a few times a second, for a
 * task that has waited OVERDUE, and runs the oldest first, whatever its
 * deadline. Times are in units of 1 << OVERDUE_SHIFT ns, about 1 ms.
 */
#define OVERDUE_SHIFT	20
#define OVERDUE		4000U	/* about 4.2 seconds */
#define OVERDUE_LOOK	256U	/* until the next look */
#define OVERDUE_AGAIN	4U	/* the same after one was found: others get a turn between */

/* Has a task queued at @since waited too long at @now? The clocks of two CPUs
 * may differ a little, so @since may be the later one. */
static inline int is_overdue(unsigned int since, unsigned int now)
{
	return (int)(now - since) >= (int)OVERDUE;
}

/* Is the next look, planned for @at, still to come at @now? Not if @at is
 * from long ago. */
static inline int look_later(unsigned int at, unsigned int now)
{
	return at - now - 1 < OVERDUE_LOOK;
}

/* Load that may still arrive: four more tasks at nice 0. */
#define SPARE_LOAD	(4 * 1024ULL)

/*
 * @deadline, brought closer if a CPU with this @load (the weight of all its
 * tasks) and @cap (its speed, 1024 the fastest, 0 unknown) would take longer
 * than MAX_WAIT_NS to get there. The clock advances by the time over the
 * load, so the bigger the load, the longer the same distance takes: that is
 * what kept a SCHED_IDLE task beside ten busy ones waiting over 5 seconds.
 */
static inline unsigned long long bound_deadline(unsigned long long clock, unsigned long long deadline,
						unsigned long long load, unsigned int cap)
{
	unsigned long long ahead = deadline - clock;

	if ((long long)ahead <= 0)
		return deadline;
	if (ahead > 1ULL << 40)
		ahead = 1ULL << 40;
	if (!cap || cap > 1024)
		cap = 1024;
	load += SPARE_LOAD;
	if (ahead * load <= MAX_WAIT_NS * cap)
		return deadline;
	return clock + MAX_WAIT_NS * cap / load;
}
