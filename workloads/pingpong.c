// SPDX-License-Identifier: GPL-2.0
/*
 * Overhead microbenchmark O1: two threads exchange one byte over a pipe pair, so each
 * round trip is two wakeups and two context switches on the shared CPU.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include "harness.h"

static int forward[2], back[2];
static uint64_t round_trips = 200000;
static long nvcsw[2], nivcsw[2];

static void exchange(int in, int out, int side)
{
	struct rusage usage;
	char byte = 0;

	for (uint64_t i = 0; i < round_trips; i++) {
		if (side == 0 && write(out, &byte, 1) != 1)
			check(errno ? errno : EIO, "write");
		if (read(in, &byte, 1) != 1)
			check(errno ? errno : EIO, "read");
		if (side == 1 && write(out, &byte, 1) != 1)
			check(errno ? errno : EIO, "write");
	}
	if (getrusage(RUSAGE_THREAD, &usage))
		check(errno, "getrusage");
	nvcsw[side] = usage.ru_nvcsw;
	nivcsw[side] = usage.ru_nivcsw;
}

static void *responder(void *argument)
{
	(void)argument;
	exchange(forward[0], back[1], 1);
	return NULL;
}

int main(int argc, char **argv)
{
	pthread_t thread;
	uint64_t begin, elapsed;

	if (argc == 3 && !strcmp(argv[1], "--round-trips"))
		round_trips = parse_u64(argv[2], "--round-trips");
	else if (argc != 1) {
		fputs("Usage: pingpong [--round-trips N]\n", stderr);
		return EXIT_FAILURE;
	}
	if (!round_trips || pipe(forward) || pipe(back))
		check(round_trips ? errno : EINVAL, "setup");
	check(pthread_create(&thread, NULL, responder, NULL), "pthread_create");
	begin = now(CLOCK_MONOTONIC);
	exchange(back[0], forward[1], 0);
	elapsed = now(CLOCK_MONOTONIC) - begin;
	check(pthread_join(thread, NULL), "pthread_join");
	puts("round_trips,elapsed_ns,ns_per_round_trip,nvcsw,nivcsw");
	printf("%" PRIu64 ",%" PRIu64 ",%.1f,%ld,%ld\n", round_trips, elapsed,
	       (double)elapsed / (double)round_trips, nvcsw[0] + nvcsw[1], nivcsw[0] + nivcsw[1]);
	return EXIT_SUCCESS;
}
