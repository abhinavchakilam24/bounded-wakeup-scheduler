// SPDX-License-Identifier: GPL-2.0
/*
 * Print CLOCK_MONOTONIC and CLOCK_MONOTONIC_RAW in ns. Task CPU time follows the raw
 * counter, while CLOCK_MONOTONIC follows NTP: chrony slews it by up to 8.3% after a VM
 * pause. Two readings give a trial's clock rate (decision D15).
 *
 *   clocks
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint64_t read_ns(clockid_t clock)
{
	struct timespec value;

	if (clock_gettime(clock, &value)) {
		perror("clock_gettime");
		exit(EXIT_FAILURE);
	}
	return (uint64_t)value.tv_sec * 1000000000ULL + (uint64_t)value.tv_nsec;
}

int main(void)
{
	uint64_t monotonic = read_ns(CLOCK_MONOTONIC), raw = read_ns(CLOCK_MONOTONIC_RAW);

	printf("%llu %llu\n", (unsigned long long)monotonic, (unsigned long long)raw);
	return 0;
}
