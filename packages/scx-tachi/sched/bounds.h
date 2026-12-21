/* SPDX-License-Identifier: GPL-2.0 */
/*
 * How far off a deadline may be. Plain C, shared by the scheduling code and
 * its test (tests/bounds-test.c).
 */
#pragma once

/* The longest a queued task is to wait, well below the watchdog's limit
 * (timeout_ms): one task over that ends the scheduler for everybody. */
#define MAX_WAIT_NS	2000000000ULL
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
