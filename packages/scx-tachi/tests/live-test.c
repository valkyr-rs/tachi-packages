/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What a running scheduler does with a few simple programs, for live.sh.
 * Prints one number per test, in the unit each names.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#define MS 1000000LL

static volatile int stop, victim_cpu;
static long long worst;

static long long now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void spin(long long ns)
{
	long long end = now() + ns;

	while (now() < end)
		;
}

static void wait_until(long long at)
{
	struct timespec t = { at / 1000000000LL, at % 1000000000LL };

	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
}

/* Only on @cpu, or anywhere for -1. */
static void place(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	for (int i = 0; i < CPU_SETSIZE; i++)
		if (cpu < 0 || i == cpu)
			CPU_SET(i, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		perror("sched_setaffinity");
}

/* Work that never sleeps begins on the slow core @slow, with every fast one
 * idle: the ms until it leaves for a CPU below @fast_end. */
static int climb(int slow, int fast_end)
{
	long long begun;

	place(slow);
	spin(100 * MS);
	place(-1);
	begun = now();
	while (now() - begun < 2000 * MS)
		if (sched_getcpu() < fast_end) {
			printf("%lld\n", (now() - begun) / MS);
			return 0;
		}
	puts("2000");
	return 0;
}

static void *victim(void *arg)
{
	long long last, t;

	place(1);
	spin(50 * MS);
	place(-1);
	for (last = now(); !stop; last = t) {
		t = now();
		if (t - last > worst)
			worst = t - last;
		victim_cpu = sched_getcpu();
	}
	return arg;
}

/* Real-time bursts of @ms land on the CPU of a busy program while others are
 * idle: the longest it stood still, in us. It began pinned, which the
 * kernel's own way of giving it back does not cover. */
static int interrupted(int ms, int bursts)
{
	struct sched_param rt = { .sched_priority = 50 };
	pthread_t thread;

	if (pthread_create(&thread, NULL, victim, NULL))
		return 1;
	usleep(300000);
	worst = 0;
	if (sched_setscheduler(0, SCHED_FIFO, &rt)) {
		perror("sched_setscheduler");
		return 1;
	}
	for (int i = 0; i < bursts; i++) {
		usleep(60000);
		place(victim_cpu);
		spin(ms * MS);
	}
	usleep(50000);
	stop = 1;
	pthread_join(thread, NULL);
	printf("%lld\n", worst / 1000);
	return 0;
}

static void *worker(void *arg)
{
	long long *work = arg;

	while (!stop) {
		for (volatile int i = 0; i < 1000; i++)
			;
		++*work;
	}
	return NULL;
}

/* @n threads that never sleep: the slowest one's work, in % of the mean. */
static int share(int n, int seconds)
{
	static long long work[256][16];
	long long least, sum = 0;
	pthread_t thread[256];

	if (n < 1 || n > 256)
		return 1;
	for (int i = 0; i < n; i++)
		if (pthread_create(&thread[i], NULL, worker, work[i]))
			return 1;
	sleep(seconds);
	stop = 1;
	for (int i = 0; i < n; i++)
		pthread_join(thread[i], NULL);
	least = work[0][0];
	for (int i = 0; i < n; i++) {
		sum += work[i][0];
		if (work[i][0] < least)
			least = work[i][0];
	}
	printf("%lld\n", sum ? least * 100 * n / sum : 0);
	return 0;
}

/* A game without the Vulkan loader: a frame every 8 ms, handed to a program
 * with the name of KWin. The number of frames. */
static int game(int seconds)
{
	int pipes[2], frames = seconds * 125;
	long long next;
	char c = 0;

	if (pipe(pipes))
		return 1;
	if (!fork()) {
		prctl(PR_SET_NAME, "kwin_wayland");
		close(pipes[1]);
		while (read(pipes[0], &c, 1) == 1)
			spin(MS / 5);
		_exit(0);
	}
	sleep(1); /* until it is known by its new name */
	next = now();
	for (int i = 0; i < frames; i++) {
		next += 8 * MS;
		wait_until(next);
		spin(2 * MS);
		if (write(pipes[1], &c, 1) != 1)
			return 1;
	}
	printf("%d\n", frames);
	return 0;
}

int main(int argc, char **argv)
{
	int a = argc > 2 ? atoi(argv[2]) : 0, b = argc > 3 ? atoi(argv[3]) : 0;

	if (argc < 3)
		return 2;
	if (!strcmp(argv[1], "climb"))
		return climb(a, b);
	if (!strcmp(argv[1], "interrupted"))
		return interrupted(a, b);
	if (!strcmp(argv[1], "share"))
		return share(a, b);
	if (!strcmp(argv[1], "game"))
		return game(a);
	return 2;
}
