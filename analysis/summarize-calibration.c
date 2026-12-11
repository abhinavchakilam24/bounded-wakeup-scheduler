// SPDX-License-Identifier: GPL-2.0
/*
 * Summarize `fibo calibrate` output and optionally gate a session on it.
 *
 * The guest's speed has varied severalfold between sessions. A session whose
 * fixed-work cost drifts from a reference chosen before the measurements does
 * not support comparisons with other sessions, so the gate is decided here from
 * calibration alone, never from scheduler results.
 */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SIZES = 3, SAMPLES = 1000 };
static const unsigned int sizes[SIZES] = { 30000, 120000, 480000 };

static int compare(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;

	return (a > b) - (a < b);
}

int main(int argc, char **argv)
{
	static uint64_t cpu[SIZES][SAMPLES];
	size_t count[SIZES] = {0};
	unsigned long long reference = 0, tolerance = 0;
	int arg = 1, status = EXIT_SUCCESS;

	if (argc >= 5 && !strcmp(argv[1], "--reference-ns") && !strcmp(argv[3], "--tolerance-pct")) {
		reference = strtoull(argv[2], NULL, 10);
		tolerance = strtoull(argv[4], NULL, 10);
		arg = 5;
		if (!reference || !tolerance || tolerance >= 100) {
			fputs("Reference must be positive and tolerance 1-99 percent.\n", stderr);
			return EXIT_FAILURE;
		}
	}
	if (arg >= argc) {
		fputs("Usage: summarize-calibration [--reference-ns N --tolerance-pct P] CALIBRATION.csv...\n"
		      "Prints median and p95 thread CPU time per work size. With a reference, exits 3\n"
		      "when any file's 120000-step median lies outside reference +/- P percent.\n",
		      stderr);
		return EXIT_FAILURE;
	}
	puts("file,steps,samples,median_cpu_ns,p95_cpu_ns,verdict");
	for (; arg < argc; arg++) {
		FILE *file = fopen(argv[arg], "r");
		char line[256];

		if (!file) {
			perror(argv[arg]);
			return EXIT_FAILURE;
		}
		memset(count, 0, sizeof(count));
		while (fgets(line, sizeof(line), file)) {
			unsigned int steps, sample;
			uint64_t wall, value;

			if (sscanf(line, "%u,%u,%" SCNu64 ",%" SCNu64, &steps, &sample, &wall, &value) != 4)
				continue;
			for (int s = 0; s < SIZES; s++)
				if (steps == sizes[s] && count[s] < SAMPLES)
					cpu[s][count[s]++] = value;
		}
		fclose(file);
		for (int s = 0; s < SIZES; s++) {
			const char *verdict = "-";
			uint64_t median, p95;

			if (!count[s]) {
				fprintf(stderr, "%s: no %u-step samples\n", argv[arg], sizes[s]);
				return EXIT_FAILURE;
			}
			qsort(cpu[s], count[s], sizeof(cpu[s][0]), compare);
			median = cpu[s][(count[s] + 1) / 2 - 1];
			p95 = cpu[s][(95 * count[s] + 99) / 100 - 1];
			if (reference && sizes[s] == 120000) {
				uint64_t low = reference - reference * tolerance / 100;
				uint64_t high = reference + reference * tolerance / 100;

				verdict = median >= low && median <= high ? "valid" : "invalid";
				if (median < low || median > high)
					status = 3;
			}
			printf("%s,%u,%zu,%" PRIu64 ",%" PRIu64 ",%s\n", argv[arg], sizes[s],
			       count[s], median, p95, verdict);
		}
	}
	return status;
}
