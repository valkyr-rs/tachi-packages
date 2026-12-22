/* SPDX-License-Identifier: GPL-2.0 */
/*
 * How fast a CPU is asked to run. Plain C, shared by the scheduling code and
 * its test (tests/speed-test.c). Times are in units of 1024 ns.
 */
#pragma once

#define SPEED_FULL	1024U
/* The least a working CPU is asked for, and an urgent task's least when the
 * machine saves power or is hot. */
#define SPEED_LEAST	128U
#define SPEED_URGENT	512U
/* A CPU's use counts for half after this long. */
#define SPEED_MEMORY	8000U
/* How long a speed outlives the work that asked for it. In a game it lasts
 * from one frame to the next. */
#define SPEED_HOLD	4000U
#define SPEED_HOLD_GAME	40000U

/* The share of its time a CPU works, 65535 for all of it, after @dt more. */
static inline unsigned int speed_used(unsigned int used, unsigned int dt, int worked)
{
	if (dt > 65535)
		dt = 65535;
	if (worked)
		return used + (65535 - used) * dt / (dt + SPEED_MEMORY);
	return used - used * dt / (dt + SPEED_MEMORY);
}

/*
 * What to ask for: enough for the CPU's use and for the task's run, which
 * @run_ns is the length of. A run of 8 ms gets full speed, so work that
 * falls behind at a lower speed speeds up. The governor adds a quarter.
 */
static inline unsigned int speed_wanted(unsigned int used, unsigned int run_ns, int full, int urgent)
{
	unsigned int run = run_ns >> 13, want = used >> 6;

	if (full)
		return SPEED_FULL;
	if (run > want)
		want = run;
	if (want > SPEED_FULL)
		want = SPEED_FULL;
	if (urgent)
		want = want * 2 > SPEED_URGENT ? want * 2 : SPEED_URGENT;
	if (want < SPEED_LEAST)
		want = SPEED_LEAST;
	return want < SPEED_FULL ? want : SPEED_FULL;
}
