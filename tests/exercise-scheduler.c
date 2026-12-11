// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#ifndef SCHED_EXT
#define SCHED_EXT 7
#endif

static uint64_t cpu_ns(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) {
		perror("clock_gettime");
		exit(EXIT_FAILURE);
	}
	return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

static int compare(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;

	return (a > b) - (a < b);
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "clock")) {
		uint64_t deltas[10000], before = cpu_ns();
		size_t count = 0;

		for (size_t i = 0; i < 10000; i++) {
			uint64_t after = cpu_ns();

			if (after > before)
				deltas[count++] = after - before;
			before = after;
		}
		if (!count)
			return EXIT_FAILURE;
		qsort(deltas, count, sizeof(deltas[0]), compare);
		printf("clock_reads=10000 positive=%zu min_ns=%" PRIu64
		       " p95_ns=%" PRIu64 " max_ns=%" PRIu64 "\n", count,
		       deltas[0], deltas[(count * 95 + 99) / 100 - 1], deltas[count - 1]);
		return EXIT_SUCCESS;
	}
	/*
	 * Enter SCHED_EXT on CPU 0 at nice 1, bypassing enroll's own nice check, so that
	 * only the attached scheduler's scope check can reject the task. Needed on a
	 * one-CPU guest, where no wrong CPU exists to test affinity rejection instead.
	 */
	if (argc == 2 && !strcmp(argv[1], "nice-ext")) {
		struct sched_param param = { .sched_priority = 0 };
		cpu_set_t target;
		uint64_t start;

		CPU_ZERO(&target);
		CPU_SET(0, &target);
		if (sched_setaffinity(0, sizeof(target), &target) ||
		    setpriority(PRIO_PROCESS, 0, 1) ||
		    sched_setscheduler(0, SCHED_EXT, &param)) {
			perror("enter SCHED_EXT at nice 1");
			return EXIT_FAILURE;
		}
		start = cpu_ns();
		while (cpu_ns() - start < 100000000)
			;
		return EXIT_SUCCESS;
	}
	if (argc != 1) {
		fputs("Usage: exercise-scheduler [clock | nice-ext]\n", stderr);
		return EXIT_FAILURE;
	}
	for (unsigned int i = 0; i < 30; i++) {
		struct timespec delay = { .tv_nsec = 3000000 };
		uint64_t start;

		while (nanosleep(&delay, &delay)) {
			if (errno != EINTR) {
				perror("nanosleep");
				return EXIT_FAILURE;
			}
		}
		start = cpu_ns();
		while (cpu_ns() - start < 6000000)
			;
		if (sched_yield()) {
			perror("sched_yield");
			return EXIT_FAILURE;
		}
	}
	puts("completed 30 sleep, CPU-service and yield cycles");
	return EXIT_SUCCESS;
}
