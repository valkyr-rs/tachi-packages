/* SPDX-License-Identifier: GPL-2.0 */
/* What sched/speed.h asks for, in the cases that matter. */
#include <stdio.h>
#include "speed.h"

static int failed;

static void want(const char *what, unsigned int got, unsigned int least, unsigned int most)
{
	if (got >= least && got <= most)
		return;
	printf("FAIL: %s: %u, not %u to %u\n", what, got, least, most);
	failed = 1;
}

/* @on of every @cycle units at work, for a second. */
static unsigned int share(unsigned int on, unsigned int cycle)
{
	unsigned int used = 0;

	for (unsigned int t = 0; t < 1000000; t += cycle) {
		used = speed_used(used, on, 1);
		used = speed_used(used, cycle - on, 0);
	}
	return used >> 6;
}

int main(void)
{
	unsigned int used = 0;

	want("idle", speed_wanted(0, 0, 0, 0), SPEED_LEAST, SPEED_LEAST);
	want("a game or the app in front", speed_wanted(0, 0, 1, 1), SPEED_FULL, SPEED_FULL);
	want("urgent while saving", speed_wanted(0, 0, 0, 1), SPEED_URGENT, SPEED_URGENT);
	want("a long run", speed_wanted(0, 8400000, 0, 0), SPEED_FULL, SPEED_FULL);
	want("the longest run", speed_wanted(65535, ~0U, 0, 1), SPEED_FULL, SPEED_FULL);
	want("a tenth", share(20, 200), 70, 140);
	want("a half", share(100, 200), 460, 560);
	want("nearly all", share(195, 200), 960, 1023);
	for (int i = 0; i < 30; i++)
		used = speed_used(used, 1000, 1);
	want("30 ms of work", used >> 6, 950, 1023);
	want("then a long sleep", speed_used(used, ~0U, 0) >> 6, 0, 120);
	return failed;
}
