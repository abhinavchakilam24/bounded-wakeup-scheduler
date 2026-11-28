// SPDX-License-Identifier: GPL-2.0
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fibo.h"

#define SECOND UINT64_C(1000000000)
enum { MAX_SECONDS = 60, CALIBRATION_SAMPLES = 100 };

static uint64_t ns(clockid_t clock)
{
	struct timespec t;

	if (clock_gettime(clock, &t)) {
		perror("clock_gettime");
		exit(EXIT_FAILURE);
	}
	return (uint64_t)t.tv_sec * SECOND + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv)
{
	struct { uint64_t wall, cpu, chunks; } points[MAX_SECONDS];
	uint64_t checksum = 7, chunks = 0, start, cpu_start;
	char *end;
	unsigned long seconds;

	if (argc == 2 && !strcmp(argv[1], "calibrate")) {
		puts("steps,sample,wall_ns,cpu_ns,checksum");
		for (unsigned int steps = 30000; steps <= 480000; steps *= 4) {
			for (unsigned int i = 0; i < CALIBRATION_SAMPLES; i++) {
				uint64_t wall = ns(CLOCK_MONOTONIC);
				uint64_t cpu = ns(CLOCK_THREAD_CPUTIME_ID);

				checksum = fibo_work(checksum, steps);
				cpu = ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
				wall = ns(CLOCK_MONOTONIC) - wall;
				printf("%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
				       steps, i, wall, cpu, checksum);
			}
		}
		return EXIT_SUCCESS;
	}
	if (argc != 2 || argv[1][0] < '1' || argv[1][0] > '9') {
		fprintf(stderr, "Usage: fibo calibrate|SECONDS (1-60)\n");
		return EXIT_FAILURE;
	}
	seconds = strtoul(argv[1], &end, 10);
	if (*end || seconds > MAX_SECONDS)
		return EXIT_FAILURE;

	start = ns(CLOCK_MONOTONIC);
	cpu_start = ns(CLOCK_THREAD_CPUTIME_ID);
	for (unsigned long i = 0; i < seconds; i++) {
		uint64_t wall, deadline = start + (i + 1) * SECOND;

		while ((wall = ns(CLOCK_MONOTONIC)) < deadline) {
			checksum = fibo_work(checksum, 120000);
			chunks++;
		}
		points[i].wall = wall - start;
		points[i].cpu = ns(CLOCK_THREAD_CPUTIME_ID) - cpu_start;
		points[i].chunks = chunks;
	}
	printf("start_ns=%" PRIu64 " checksum=%" PRIu64 "\n", start, checksum);
	puts("wall_ns,cumulative_cpu_ns,cumulative_chunks");
	for (unsigned long i = 0; i < seconds; i++)
		printf("%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
		       points[i].wall, points[i].cpu, points[i].chunks);
	return EXIT_SUCCESS;
}
