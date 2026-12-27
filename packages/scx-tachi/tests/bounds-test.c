/* SPDX-License-Identifier: GPL-2.0 */
/*
 * No task waits long enough for the kernel's watchdog to end the scheduler:
 * bound_deadline(), and one busy CPU played through with it. A model of the
 * queue, not the scheduling code itself, which needs Tachi's kernel.
 */
#include <stdio.h>
#include "bounds.h"

typedef unsigned long long u64;
#define before(a, b) ((long long)((a) - (b)) < 0)
#define MAX_HOGS 64
#define WATCHDOG_NS 10000000000ULL /* timeout_ms */

static int failures;
#define CHECK(x) \
	do { \
		if (!(x)) { \
			printf("bounds-test.c:%d: failed: %s\n", __LINE__, #x); \
			failures++; \
		} \
	} while (0)

struct task { u64 weight, vtime, deadline, last, longest, run, got; };

static u64 scale(const struct task *t, u64 ns) { return ns * 1024 / t->weight; }

static void queue(struct task *t, u64 clock, u64 load, unsigned int cap, u64 slice)
{
	u64 bound = scale(t, 10000000);

	if (before(t->vtime, clock - bound))
		t->vtime = clock - bound;
	else if (before(clock + bound, t->vtime))
		t->vtime = clock + bound;
	t->deadline = bound_deadline(clock, t->vtime + scale(t, slice), load, cap);
	if (before(t->deadline, t->vtime))
		t->vtime = t->deadline;
}

/* Task 0, of weight @low, beside @hogs busy ones for two minutes, the first
 * @from of them alone for the first minute. The others, of weight @late, come
 * right after task 0 was queued. Returns the longest wait of any task. */
static u64 longest_wait_late(int hogs, int from, u64 low, u64 weight, u64 late, unsigned int cap, u64 slice,
			     u64 *share)
{
	static struct task t[MAX_HOGS + 1];
	u64 clock = 1000000000, now = 0, end = 120000000000ULL;
	int n = from, cur = 1;
	u64 load = low + (u64)n * weight, longest = 0;
	unsigned int look_at = 0;

	for (int i = 0; i <= hogs; i++) {
		t[i] = (struct task){ .weight = !i ? low : i <= from ? weight : late, .vtime = clock, .run = slice };
		queue(&t[i], clock, load, cap, slice);
	}
	while (now < end) {
		struct task *p = &t[cur];
		int first = -1, best = -1;

		now += p->run;
		p->got += p->run;
		clock += p->run * cap / 1024 * 1024 / load;
		p->vtime += scale(p, p->run * cap / 1024);
		p->last = now;
		if (n < hogs && now > end / 2 && cur == 0) {
			for (; n < hogs; n++) {
				t[n + 1].vtime = clock;
				t[n + 1].last = now;
				load += late;
				queue(&t[n + 1], clock, load, cap, slice);
			}
		}
		for (int i = 0; i <= n; i++) {
			if (i == cur)
				continue;
			if (first < 0 || before(t[i].deadline, t[first].deadline))
				first = i;
			if (!before(clock, t[i].vtime) && (best < 0 || before(t[i].deadline, t[best].deadline)))
				best = i;
		}
		/* As move_overdue(). */
		int oldest = -1;
		unsigned int ms = now >> OVERDUE_SHIFT;
		if (!look_later(look_at, ms)) {
			for (int i = 0; i <= n; i++)
				if (i != cur && is_overdue(t[i].last >> OVERDUE_SHIFT, ms) &&
				    (oldest < 0 || t[i].last < t[oldest].last))
					oldest = i;
			look_at = ms + (oldest < 0 ? OVERDUE_LOOK : OVERDUE_AGAIN);
		}
		if (oldest < 0 && !before(clock, p->vtime) &&
		    (best < 0 || !before(t[best].deadline, p->vtime + scale(p, slice))))
			continue;
		queue(p, clock, load, cap, slice);
		cur = oldest >= 0 ? oldest : best >= 0 ? best : first;
		if (now - t[cur].last > t[cur].longest)
			t[cur].longest = now - t[cur].last;
	}
	for (int i = 0; i <= n; i++) {
		if (i != cur && now - t[i].last > t[i].longest)
			t[i].longest = now - t[i].last;
		if (t[i].longest > longest)
			longest = t[i].longest;
	}
	if (share)
		*share = t[0].got * 1000 / now; /* in thousandths */
	return longest;
}

static u64 longest_wait(int hogs, int from, u64 low, u64 weight, unsigned int cap, u64 slice, u64 *share)
{
	return longest_wait_late(hogs, from, low, weight, weight, cap, slice, share);
}

int main(void)
{
	const u64 clock = 5000000000ULL, slice = 1600000;
	u64 share;

	/* An ordinary task's deadline is its own, on a slow core too. */
	CHECK(bound_deadline(clock, clock + 11600000, 2048, 1024) == clock + 11600000);
	CHECK(bound_deadline(clock, clock + 11600000, 10240, 120) == clock + 11600000);
	CHECK(bound_deadline(clock, clock - 7, 1 << 20, 1024) == clock - 7);
	CHECK(bound_deadline(clock, clock, 1 << 20, 1024) == clock);
	/* A far one is brought closer, the more so the bigger the load. */
	CHECK(bound_deadline(clock, clock + 3400000000ULL, 1024, 1024) == clock + 400000000);
	CHECK(bound_deadline(clock, clock + 3400000000ULL, 16384, 0) == clock + 100000000);
	CHECK(bound_deadline(clock, clock + (1ULL << 62), 8000000, 1024) < clock + 1000000);
	CHECK(bound_deadline(~0ULL - 5, 3400000000ULL, 16384, 1024) == 100000000 - 6); /* the clock wraps */

	/* SCHED_IDLE (3) and nice 19 (15) beside ordinary and nice -20 tasks,
	 * on fast and slow cores, with short and long slices. */
	for (int hogs = 1; hogs <= MAX_HOGS; hogs += hogs < 12 ? 1 : 13)
		for (u64 low = 3; low <= 15; low += 12)
			for (unsigned int cap = 128; cap <= 1024; cap *= 2)
				for (u64 s = slice; s <= 4000000; s += 2400000)
					CHECK(longest_wait(hogs, hogs, low, 1024, cap, s, NULL) < WATCHDOG_NS / 3);
	CHECK(longest_wait(1, 1, 3, 88761, 1024, slice, NULL) < WATCHDOG_NS / 3);
	CHECK(longest_wait(8, 8, 3, 88761, 1024, slice, NULL) < WATCHDOG_NS / 3);
	/* Fifteen more busy tasks arrive while it waits. */
	CHECK(longest_wait(16, 1, 3, 1024, 1024, slice, NULL) < WATCHDOG_NS);
	/* Tasks at nice -20 arrive while it waits, from one to many. */
	for (int hogs = 2; hogs <= MAX_HOGS; hogs += hogs < 12 ? 1 : 13)
		for (unsigned int cap = 128; cap <= 1024; cap *= 2)
			for (u64 low = 3; low <= 15; low += 12)
				CHECK(longest_wait_late(hogs, 1, low, 1024, 88761, cap, slice, NULL) < WATCHDOG_NS / 2);
	/* A look is due when it is planned, and when the plan is from long ago. */
	CHECK(look_later(1256, 1000) && !look_later(1000, 1000) && !look_later(999, 1000));
	CHECK(!look_later(0, 3000000000U) && look_later(100, 0U - 100));
	CHECK(is_overdue(1000, 5000) && !is_overdue(1000, 4999) && !is_overdue(1000, 999));
	/* It still gets next to nothing. */
	longest_wait(1, 1, 3, 1024, 1024, slice, &share);
	CHECK(share <= 6);

	if (failures)
		printf("bounds-test: %d failures\n", failures);
	return failures != 0;
}
