/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What a running scheduler does with a few simple programs, for live.sh.
 * Prints one number per test, in the unit each names.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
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

/* Two programs that take turns, begun on @slow unless it is 0: the messages
 * they sent, or how many of a hundred were sent from a CPU below @slow. */
static int turns(int seconds, int slow)
{
	int ask[2], answer[2];
	long long n = 0, fast = 0, end;
	char c = 0;

	if (pipe(ask) || pipe(answer))
		return 1;
	if (slow)
		place(slow);
	if (!fork()) {
		close(ask[1]);
		for (int i = 0; slow && i < 1000; i++)
			if (read(ask[0], &c, 1) != 1 || write(answer[1], &c, 1) != 1)
				_exit(1);
		place(-1);
		while (read(ask[0], &c, 1) == 1 && write(answer[1], &c, 1) == 1)
			;
		_exit(0);
	}
	/* They are known to take turns by the time they may leave. */
	for (int i = 0; slow && i < 1000; i++)
		if (write(ask[1], &c, 1) != 1 || read(answer[0], &c, 1) != 1)
			return 1;
	place(-1);
	for (end = now() + seconds * 1000 * MS; now() < end; n += 2) {
		if (write(ask[1], &c, 1) != 1 || read(answer[0], &c, 1) != 1)
			return 1;
		if (sched_getcpu() < slow)
			fast += 2;
	}
	printf("%lld\n", slow ? fast * 100 / n : n);
	return 0;
}

static int larger(const void *a, const void *b)
{
	long long x = *(const long long *)a, y = *(const long long *)b;

	return (x > y) - (x < y);
}

static void *pinned(void *arg)
{
	place((long)arg);
	while (!stop)
		;
	return NULL;
}

/* Every CPU runs a program that has been alone there for long: how late one
 * that wakes now and then gets one, in us, half of the time. */
static int alone(int cpus, int wakes)
{
	long long late[100], next;
	pthread_t thread;

	if (wakes < 1 || wakes > 100)
		return 1;
	for (long i = 0; i < cpus; i++)
		if (pthread_create(&thread, NULL, pinned, (void *)i))
			return 1;
	next = now();
	for (int i = 0; i < wakes; i++) {
		next += 60 * MS;
		wait_until(next);
		late[i] = now() - next;
		spin(MS / 20);
	}
	qsort(late, wakes, sizeof(*late), larger);
	printf("%lld\n", late[wakes / 2] / 1000);
	return 0;
}

static void *pausing(void *arg)
{
	long long next, cpu = (long)arg;

	place(cpu);
	/* Four of them pause, one after the other; the rest never do. */
	for (next = (now() / (27 * MS) + 1) * 27 * MS + cpu * 27 * MS / 40; !stop; next += 27 * MS / 10) {
		if (cpu < 4)
			wait_until(next);
		spin(2 * MS);
	}
	return NULL;
}

/* The fast cores, those below @fast_end, run work that pauses for less than a
 * tick, and one program that never sleeps has the slow ones to itself: how
 * much of its time it gets in those pauses, in % of its time. */
static int pauses(int fast_end, int seconds)
{
	long long begun, last, t, fast = 0;
	pthread_t thread;

	for (long i = 0; i < fast_end; i++)
		if (pthread_create(&thread, NULL, pausing, (void *)i))
			return 1;
	place(fast_end);
	spin(100 * MS);
	place(-1);
	for (begun = last = now(); last - begun < seconds * 1000 * MS; last = t) {
		t = now();
		/* A longer step was no time of its own. */
		if (sched_getcpu() < fast_end && t - last < MS / 20)
			fast += t - last;
	}
	printf("%lld\n", fast * 100 / (last - begun));
	return 0;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t begun = PTHREAD_COND_INITIALIZER;
static int frame;

static void *helper(void *arg)
{
	int seen = 0;

	for (;;) {
		pthread_mutex_lock(&lock);
		while (frame == seen)
			pthread_cond_wait(&begun, &lock);
		seen = frame;
		pthread_mutex_unlock(&lock);
		spin(MS / 2);
	}
	return arg;
}

/* A game at a steady 125 frames a second with four helpers, and a program
 * that never sleeps on every CPU: how many times a helper was woken. */
static int steady(int cpus, int seconds)
{
	int frames = seconds * 125;
	long long next;
	pthread_t thread;

	for (int i = 0; i < cpus; i++)
		if (!fork()) {
			prctl(PR_SET_PDEATHSIG, SIGKILL);
			for (;;)
				;
		}
	for (int i = 0; i < 4; i++)
		if (pthread_create(&thread, NULL, helper, NULL))
			return 1;
	next = now();
	for (int i = 0; i < frames; i++) {
		next += 8 * MS;
		wait_until(next);
		spin(MS / 2);
		pthread_mutex_lock(&lock);
		frame++;
		pthread_cond_broadcast(&begun);
		pthread_mutex_unlock(&lock);
	}
	printf("%d\n", frames * 4);
	return 0;
}

static void *realtime(void *arg)
{
	struct sched_param rt = { .sched_priority = 50 };

	place(1);
	if (sched_setscheduler(0, SCHED_FIFO, &rt)) {
		perror("sched_setscheduler");
		exit(1);
	}
	while (!stop) {
		spin(3 * MS);
		usleep(2000);
	}
	return arg;
}

static long long first_wake;
static int wakes_late;

static void *waking(void *arg)
{
	int late = 0;

	for (int i = 0; i < (long)arg; i++) {
		wait_until(first_wake + i * 3 * MS);
		late += now() - first_wake - i * 3 * MS > MS;
		spin(MS / 5);
	}
	__sync_fetch_and_add(&wakes_late, late);
	return NULL;
}

/* With other work on every CPU, and real-time work on one of them for more than
 * half of the time, four threads that wake together have the rest to take, but
 * for the one that a thread of their own program has, which never sleeps: how many wakeups of 1000 waited for longer than 1 ms. */
static int beside(int seconds)
{
	long wakes = seconds * 1000 / 3;
	static long long work;
	pthread_t thread, four[4];

	if (pthread_create(&thread, NULL, realtime, NULL) ||
	    pthread_create(&thread, NULL, worker, &work))
		return 1;
	first_wake = now() + 300 * MS;
	for (int i = 0; i < 4; i++)
		if (pthread_create(&four[i], NULL, waking, (void *)wakes))
			return 1;
	for (int i = 0; i < 4; i++)
		pthread_join(four[i], NULL);
	stop = 1;
	printf("%ld\n", wakes_late * 1000 / (wakes * 4));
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
	if (!strcmp(argv[1], "turns"))
		return turns(a, b);
	if (!strcmp(argv[1], "alone"))
		return alone(a, b);
	if (!strcmp(argv[1], "pauses"))
		return pauses(a, b);
	if (!strcmp(argv[1], "beside"))
		return beside(a);
	if (!strcmp(argv[1], "steady"))
		return steady(a, b);
	return 2;
}
