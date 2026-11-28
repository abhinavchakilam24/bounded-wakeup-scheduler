// SPDX-License-Identifier: GPL-2.0
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NS_PER_S UINT64_C(1000000000)
#define INTERVAL_NS UINT64_C(5000000)
enum { RELEASES = 400, STEPS = 30000 };

struct sample {
	uint64_t wake_ns;
	uint64_t response_ns;
	uint64_t cpu_ns;
};

static void fail(const char *operation)
{
	perror(operation);
	exit(EXIT_FAILURE);
}

static uint64_t now_ns(clockid_t clock)
{
	struct timespec ts;

	if (clock_gettime(clock, &ts))
		fail("clock_gettime");
	return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static void sleep_until(uint64_t ns)
{
	struct timespec ts = {
		.tv_sec = (time_t)(ns / NS_PER_S),
		.tv_nsec = (long)(ns % NS_PER_S),
	};
	int error;

	do {
		error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
	} while (error == EINTR);
	if (error) {
		errno = error;
		fail("clock_nanosleep");
	}
}

static uint64_t work(uint64_t value)
{
	for (unsigned int i = 0; i < STEPS; i++) {
		value ^= value << 13;
		value ^= value >> 7;
		value ^= value << 17;
	}
	return value;
}

static void background(uint64_t start, uint64_t deadline)
{
	uint64_t checksum = 5, chunks = 0;

	sleep_until(start);
	while (now_ns(CLOCK_MONOTONIC) < deadline) {
		checksum = work(checksum);
		if (now_ns(CLOCK_MONOTONIC) <= deadline)
			chunks++;
	}
	printf("background_chunks=%" PRIu64 " background_checksum=%" PRIu64 "\n",
	       chunks, checksum);
}

static int compare_ns(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;

	return (a > b) - (a < b);
}

int main(void)
{
	struct sample samples[RELEASES];
	uint64_t wakes[RELEASES], responses[RELEASES], cpu[RELEASES];
	uint64_t start = now_ns(CLOCK_MONOTONIC) + UINT64_C(100000000);
	uint64_t checksum = 7;
	unsigned int missed = 0;
	int status;
	pid_t child = fork();

	if (child < 0)
		fail("fork");
	if (!child) {
		background(start, start + RELEASES * INTERVAL_NS);
		return EXIT_SUCCESS;
	}

	for (unsigned int i = 0; i < RELEASES; i++) {
		uint64_t release = start + i * INTERVAL_NS;
		uint64_t awake, cpu_start, end, cpu_end;

		sleep_until(release);
		awake = now_ns(CLOCK_MONOTONIC);
		cpu_start = now_ns(CLOCK_THREAD_CPUTIME_ID);
		checksum = work(checksum);
		cpu_end = now_ns(CLOCK_THREAD_CPUTIME_ID);
		end = now_ns(CLOCK_MONOTONIC);
		samples[i] = (struct sample){ awake - release, end - release,
					     cpu_end - cpu_start };
		wakes[i] = samples[i].wake_ns;
		responses[i] = samples[i].response_ns;
		cpu[i] = samples[i].cpu_ns;
		if (end >= release + INTERVAL_NS)
			missed++;
	}
	while (waitpid(child, &status, 0) < 0) {
		if (errno != EINTR)
			fail("waitpid");
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		return EXIT_FAILURE;

	qsort(wakes, RELEASES, sizeof(wakes[0]), compare_ns);
	qsort(responses, RELEASES, sizeof(responses[0]), compare_ns);
	qsort(cpu, RELEASES, sizeof(cpu[0]), compare_ns);
	printf("wake_p50_ns=%" PRIu64 " wake_p95_ns=%" PRIu64
	       " response_p95_ns=%" PRIu64 " cpu_p50_ns=%" PRIu64
	       " missed=%u interactive_checksum=%" PRIu64 "\n",
	       wakes[199], wakes[379], responses[379], cpu[199], missed, checksum);
	puts("release,wake_ns,response_ns,thread_cpu_ns");
	for (unsigned int i = 0; i < RELEASES; i++)
		printf("%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n", i,
		       samples[i].wake_ns, samples[i].response_ns, samples[i].cpu_ns);
	return EXIT_SUCCESS;
}
