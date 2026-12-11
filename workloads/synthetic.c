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
#define DEFAULT_HORIZON (1500 * MS)
#define MAX_HORIZON (120 * SECOND)
/* Sample buffers are sized from the horizon; refuse runs that would need more. */
enum { MAX_WORKERS = 17, MAX_TOTAL_SAMPLES = 1000000, MAX_PENDING = 128 };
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
	unsigned int kind, steps, limit, n, capacity;
	uint64_t offset, interval, chunks, service, checksum;
	struct sample *samples;
};

static pthread_barrier_t ready;
static uint64_t start, end, horizon = DEFAULT_HORIZON;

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
			if (w->n == w->capacity)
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

			if (w->n == w->capacity)
				check(EOVERFLOW, "sample limit");
			sleep_to(release);
			if (now(CLOCK_MONOTONIC) >= end)
				break;
			s = &w->samples[w->n++];
			s->release = release;
			operation(w, s, end);
			release = s->finish + w->interval;
			/* S5 computes continuously through the middle third of the run. */
			if (w->kind == PHASE && s->finish >= start + horizon / 3 &&
			    s->finish < start + 2 * (horizon / 3))
				release = s->finish;
		}
	}
	w->service = now(CLOCK_THREAD_CPUTIME_ID) - cpu_start;
	return NULL;
}

/* interval_ns and steps of zero keep the scenario preset for interactive workers. */
static void configure(const char *name, struct worker *workers, unsigned int *count,
		      uint64_t interval_ns, unsigned int steps_override)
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
	if (interval_ns) {
		if (kind == CPU)
			check(EINVAL, "interval override for a CPU-only scenario");
		interval = interval_ns;
	}
	if (steps_override) {
		if (kind == CPU)
			check(EINVAL, "steps override for a CPU-only scenario");
		steps = steps_override;
	}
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

static void usage(FILE *stream)
{
	fputs("Usage: synthetic SCENARIO [EPOCH_NS PERIOD_NS PHASE_NS]\n"
	      "                 [--horizon-ns N] [--interval-ns N] [--steps N]\n"
	      "The optional phase is relative to the CLOCK_MONOTONIC epoch in nanoseconds.\n"
	      "--horizon-ns sets the measured interval (default 1500000000, at most 120 s).\n"
	      "--interval-ns and --steps replace the preset release interval and fixed work\n"
	      "of the interactive workers; the background worker is unchanged.\n", stream);
}

int main(int argc, char **argv)
{
	struct worker workers[MAX_WORKERS] = {0};
	unsigned int count, steps_override = 0;
	uint64_t epoch = 0, period = 0, phase = 0, interval_override = 0, total = 0;
	const char *positional[3];
	int positional_count = 0;

	if (argc == 2 && !strcmp(argv[1], "--help")) {
		usage(stdout);
		return EXIT_SUCCESS;
	}
	if (argc < 2 || argv[1][0] == '-') {
		usage(stderr);
		return EXIT_FAILURE;
	}
	for (int i = 2; i < argc; i++) {
		if (!strncmp(argv[i], "--", 2)) {
			if (i + 1 == argc) {
				usage(stderr);
				return EXIT_FAILURE;
			}
			uint64_t value = parse_ns(argv[++i]);

			if (!strcmp(argv[i - 1], "--horizon-ns"))
				horizon = value;
			else if (!strcmp(argv[i - 1], "--interval-ns"))
				interval_override = value;
			else if (!strcmp(argv[i - 1], "--steps") && value <= UINT32_MAX)
				steps_override = (unsigned int)value;
			else
				check(EINVAL, "unknown option or invalid value");
			if (!value)
				check(EINVAL, "option values must be positive");
		} else if (positional_count < 3) {
			positional[positional_count++] = argv[i];
		} else {
			usage(stderr);
			return EXIT_FAILURE;
		}
	}
	if (positional_count != 0 && positional_count != 3) {
		usage(stderr);
		return EXIT_FAILURE;
	}
	if (horizon < 100 * MS || horizon > MAX_HORIZON)
		check(EINVAL, "horizon outside 100 ms to 120 s");
	if (positional_count == 3) {
		epoch = parse_ns(positional[0]);
		period = parse_ns(positional[1]);
		phase = parse_ns(positional[2]);
		if (!period || period > SECOND || phase >= period ||
		    epoch > now(CLOCK_MONOTONIC))
			check(EINVAL, "invalid release phase");
	}
	configure(argv[1], workers, &count, interval_override, steps_override);
	for (unsigned int i = 0; i < count; i++) {
		struct worker *w = &workers[i];

		/* Each operation occupies at least one interval, so this bounds its samples. */
		if (w->kind != CPU)
			w->capacity = (unsigned int)(horizon / w->interval + 2);
		/* S5 runs back to back in its middle third; operations take well over 50 us. */
		if (w->kind == PHASE)
			w->capacity += (unsigned int)(horizon / 3 / (50 * 1000));
		total += w->capacity;
	}
	if (total > MAX_TOTAL_SAMPLES)
		check(EOVERFLOW, "horizon and interval need too many samples");
	check(pthread_barrier_init(&ready, NULL, count + 1), "pthread_barrier_init");
	for (unsigned int i = 0; i < count; i++) {
		struct worker *w = &workers[i];

		w->checksum = 7 + i;
		if (w->kind != CPU) {
			w->samples = calloc(w->capacity, sizeof(*w->samples));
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
	end = start + horizon;
	barrier();
	for (unsigned int i = 0; i < count; i++)
		check(pthread_join(workers[i].thread, NULL), "pthread_join");

	printf("scenario=%s start_ns=%" PRIu64 " horizon_ns=%" PRIu64
	       " epoch_ns=%" PRIu64 " period_ns=%" PRIu64 " phase_ns=%" PRIu64 "\n",
	       argv[1], start, horizon, epoch, period, phase);
	printf("parameters interval_override_ns=%" PRIu64 " steps_override=%u\n",
	       interval_override, steps_override);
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
