// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "fibo.h"

#define MS UINT64_C(1000000)
#define SECOND (1000 * MS)
#define HORIZON (1500 * MS)
enum { MAX_WORKERS = 17, MAX_SAMPLES = 12000, MAX_PENDING = 128 };
enum { CPU, PERIODIC, THINK, PHASE };
enum { DONE, LATE, DROPPED, PENDING };

struct sample {
	uint64_t release, first, finish, cpu;
	unsigned int outcome;
};

struct worker {
	pthread_t thread;
	pid_t tid;
	int policy, cpu, allowed_cpus, nice;
	unsigned int kind, steps, limit, n;
	uint64_t offset, interval, chunks, service, checksum;
	struct sample *samples;
};

static pthread_barrier_t ready;
static uint64_t start, end;

static void check(int error, const char *operation)
{
	if (error) {
		fprintf(stderr, "%s: %s\n", operation, strerror(error));
		exit(EXIT_FAILURE);
	}
}

static uint64_t parse_ns(const char *text)
{
	char *tail;
	uint64_t value;

	if (*text < '0' || *text > '9')
		check(EINVAL, "invalid nanoseconds");
	errno = 0;
	value = strtoull(text, &tail, 10);
	if (errno || *tail)
		check(EINVAL, "invalid nanoseconds");
	return value;
}

static uint64_t now(clockid_t clock)
{
	struct timespec ts;

	if (clock_gettime(clock, &ts))
		check(errno, "clock_gettime");
	return (uint64_t)ts.tv_sec * SECOND + (uint64_t)ts.tv_nsec;
}

static void sleep_to(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / SECOND), (long)(ns % SECOND) };
	int error;

	do {
		error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
	} while (error == EINTR);
	check(error, "clock_nanosleep");
}

static void barrier(void)
{
	int error = pthread_barrier_wait(&ready);

	if (error != PTHREAD_BARRIER_SERIAL_THREAD)
		check(error, "pthread_barrier_wait");
}

static void operation(struct worker *w, struct sample *s, uint64_t deadline)
{
	uint64_t cpu_start;

	s->first = now(CLOCK_MONOTONIC);
	cpu_start = now(CLOCK_THREAD_CPUTIME_ID);
	w->checksum = fibo_work(w->checksum, w->steps);
	s->cpu = now(CLOCK_THREAD_CPUTIME_ID) - cpu_start;
	s->finish = now(CLOCK_MONOTONIC);
	s->outcome = s->finish < deadline ? DONE : LATE;
	w->chunks++;
}

static void periodic(struct worker *w)
{
	unsigned int queue[MAX_PENDING], head = 0, tail = 0, count = 0;
	uint64_t release = start + w->offset;

	while (release < end || count) {
		uint64_t t = now(CLOCK_MONOTONIC);

		while (release < end && release <= t) {
			if (w->n == MAX_SAMPLES)
				check(EOVERFLOW, "sample limit");
			unsigned int id = w->n++;
			struct sample *s = &w->samples[id];

			s->release = release;
			s->outcome = count == w->limit ? DROPPED : PENDING;
			if (count < w->limit) {
				queue[tail] = id;
				tail = (tail + 1) % w->limit;
				count++;
			}
			release += w->interval;
		}
		if (t >= end)
			break;
		if (!count) {
			if (release < end)
				sleep_to(release);
			continue;
		}
		struct sample *s = &w->samples[queue[head]];
		head = (head + 1) % w->limit;
		count--;
		operation(w, s, s->release + w->interval);
	}
}

static void *worker_main(void *argument)
{
	struct worker *w = argument;
	uint64_t cpu_start, release;
	cpu_set_t mask;

	w->tid = gettid();
	w->policy = sched_getscheduler(0);
	w->cpu = sched_getcpu();
	if (w->policy < 0 || w->cpu < 0 || sched_getaffinity(0, sizeof(mask), &mask))
		check(errno, "worker scheduling state");
	w->allowed_cpus = CPU_COUNT(&mask);
	errno = 0;
	w->nice = getpriority(PRIO_PROCESS, 0);
	check(errno, "worker priority");
	barrier();
	sleep_to(start + w->offset);
	cpu_start = now(CLOCK_THREAD_CPUTIME_ID);
	if (w->kind == PERIODIC) {
		periodic(w);
	} else if (w->kind == CPU) {
		while (now(CLOCK_MONOTONIC) < end) {
			w->checksum = fibo_work(w->checksum, w->steps);
			if (now(CLOCK_MONOTONIC) < end)
				w->chunks++;
		}
	} else {
		release = start;
		while (release < end) {
			struct sample *s;

			if (w->n == MAX_SAMPLES)
				check(EOVERFLOW, "sample limit");
			sleep_to(release);
			if (now(CLOCK_MONOTONIC) >= end)
				break;
			s = &w->samples[w->n++];
			s->release = release;
			operation(w, s, end);
			release = s->finish + w->interval;
			if (w->kind == PHASE && s->finish >= start + 500 * MS &&
			    s->finish < start + 1000 * MS)
				release = s->finish;
		}
	}
	w->service = now(CLOCK_THREAD_CPUTIME_ID) - cpu_start;
	return NULL;
}

static void configure(const char *name, struct worker *workers, unsigned int *count)
{
	unsigned int n = 1, kind = CPU, steps = 120000, limit = MAX_PENDING;
	uint64_t interval = 10 * MS;
	int background = 1, stagger = 0;

	if (!strcmp(name, "S0-one") || !strcmp(name, "S0-two") || !strcmp(name, "S0-four") ||
	    !strcmp(name, "S0-eight")) {
		if (!strcmp(name, "S0-two"))
			n = 2;
		else if (!strcmp(name, "S0-four"))
			n = 4;
		else if (!strcmp(name, "S0-eight"))
			n = 8;
		background = 0;
	} else if (!strcmp(name, "S0-sleeper") || !strcmp(name, "S1")) {
		kind = PERIODIC;
		background = strcmp(name, "S0-sleeper") != 0;
	} else if (!strcmp(name, "S2-four") || !strcmp(name, "S2-sixteen")) {
		n = !strcmp(name, "S2-four") ? 4U : 16U;
		kind = THINK;
		interval = MS;
	} else if (!strcmp(name, "S3-cluster") || !strcmp(name, "S3-stagger") ||
		   !strcmp(name, "S3-offset")) {
		n = 8;
		kind = PERIODIC;
		interval = 20 * MS;
		stagger = !strcmp(name, "S3-stagger");
	} else if (!strcmp(name, "S4-short") || !strcmp(name, "S4-long")) {
		n = 4;
		kind = THINK;
		steps = !strcmp(name, "S4-short") ? 30000U : 480000U;
		interval = 200000;
	} else if (!strcmp(name, "S5")) {
		kind = PHASE;
		steps = 480000;
	} else if (!strcmp(name, "S6-low") || !strcmp(name, "S6-high") ||
		   !strcmp(name, "S6-over")) {
		n = 4;
		kind = PERIODIC;
		steps = 480000;
		interval = !strcmp(name, "S6-low") ? 6 * MS : MS;
		if (!strcmp(name, "S6-over"))
			interval = MS / 2;
		limit = 4;
	} else {
		check(EINVAL, "unknown scenario");
	}
	*count = n + (unsigned int)background;
	for (unsigned int i = 0; i < n; i++) {
		workers[i].kind = kind;
		workers[i].steps = steps;
		workers[i].interval = interval;
		workers[i].limit = limit;
		if (stagger)
			workers[i].offset = i * interval / n;
		if (!strcmp(name, "S3-offset"))
			workers[i].offset = 10 * MS;
	}
	if (background)
		workers[n].steps = 120000;
}

int main(int argc, char **argv)
{
	struct worker workers[MAX_WORKERS] = {0};
	unsigned int count;
	uint64_t epoch = 0, period = 0, phase = 0;

	if (argc == 2 && !strcmp(argv[1], "--help")) {
		puts("Usage: synthetic SCENARIO [EPOCH_NS PERIOD_NS PHASE_NS]");
		puts("The optional phase is relative to the CLOCK_MONOTONIC epoch in nanoseconds.");
		return EXIT_SUCCESS;
	}
	if (argc != 2 && argc != 5) {
		fprintf(stderr, "Usage: synthetic SCENARIO [EPOCH_NS PERIOD_NS PHASE_NS]\n");
		return EXIT_FAILURE;
	}
	if (argc == 5) {
		epoch = parse_ns(argv[2]);
		period = parse_ns(argv[3]);
		phase = parse_ns(argv[4]);
		if (!period || period > SECOND || phase >= period ||
		    epoch > now(CLOCK_MONOTONIC))
			check(EINVAL, "invalid release phase");
	}
	configure(argv[1], workers, &count);
	check(pthread_barrier_init(&ready, NULL, count + 1), "pthread_barrier_init");
	for (unsigned int i = 0; i < count; i++) {
		struct worker *w = &workers[i];

		w->checksum = 7 + i;
		if (w->kind != CPU) {
			w->samples = calloc(MAX_SAMPLES, sizeof(*w->samples));
			if (!w->samples)
				check(ENOMEM, "calloc");
		}
		check(pthread_create(&w->thread, NULL, worker_main, w), "pthread_create");
	}
	start = now(CLOCK_MONOTONIC) + 100 * MS;
	if (period) {
		uint64_t position = (start - epoch) % period;

		start += (phase + period - position) % period;
	}
	end = start + HORIZON;
	barrier();
	for (unsigned int i = 0; i < count; i++)
		check(pthread_join(workers[i].thread, NULL), "pthread_join");

	printf("scenario=%s start_ns=%" PRIu64 " horizon_ns=%" PRIu64
	       " epoch_ns=%" PRIu64 " period_ns=%" PRIu64 " phase_ns=%" PRIu64 "\n",
	       argv[1], start, HORIZON, epoch, period, phase);
	puts("task,kind,steps,completed,cpu_ns,checksum,tid,policy,cpu,allowed_cpus,nice");
	for (unsigned int i = 0; i < count; i++) {
		struct worker *w = &workers[i];

		printf("%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d,%d,%d,%d,%d\n",
		       i, w->kind, w->steps, w->chunks, w->service, w->checksum,
		       w->tid, w->policy, w->cpu, w->allowed_cpus, w->nice);
	}
	puts("task,request,release_ns,first_ns,finish_ns,cpu_ns,outcome");
	for (unsigned int i = 0; i < count; i++) {
		struct worker *w = &workers[i];

		for (unsigned int j = 0; j < w->n; j++) {
			struct sample *s = &w->samples[j];

			printf("%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u\n",
			       i, j, s->release, s->first, s->finish, s->cpu, s->outcome);
		}
		free(w->samples);
	}
	check(pthread_barrier_destroy(&ready), "pthread_barrier_destroy");
	return EXIT_SUCCESS;
}
