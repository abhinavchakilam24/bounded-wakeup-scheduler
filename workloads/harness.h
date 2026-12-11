// SPDX-License-Identifier: GPL-2.0
/* Timing and error helpers shared by the suite workloads (the same rules as synthetic.c). */
#ifndef BWB_HARNESS_H
#define BWB_HARNESS_H

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MS UINT64_C(1000000)
#define SECOND (1000 * MS)

static inline void check(int error, const char *operation)
{
	if (error) {
		fprintf(stderr, "%s: %s\n", operation, strerror(error));
		exit(EXIT_FAILURE);
	}
}

static inline uint64_t now(clockid_t clock)
{
	struct timespec ts;

	if (clock_gettime(clock, &ts))
		check(errno, "clock_gettime");
	return (uint64_t)ts.tv_sec * SECOND + (uint64_t)ts.tv_nsec;
}

static inline void sleep_to(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / SECOND), (long)(ns % SECOND) };
	int error;

	do {
		error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
	} while (error == EINTR);
	check(error, "clock_nanosleep");
}

static inline uint64_t parse_u64(const char *text, const char *what)
{
	char *tail;
	uint64_t value;

	if (*text < '0' || *text > '9')
		check(EINVAL, what);
	errno = 0;
	value = strtoull(text, &tail, 10);
	if (errno || *tail)
		check(EINVAL, what);
	return value;
}

#endif
