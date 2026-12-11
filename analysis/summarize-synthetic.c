// SPDX-License-Identifier: GPL-2.0
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t *responses;
static size_t response_capacity;

static int compare(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;

	return (a > b) - (a < b);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "Usage: summarize-synthetic RESULT.csv ...\n");
		return EXIT_FAILURE;
	}
	/* Percentiles cover completed requests; dropped and pending counts sit beside them. */
	puts("file,cpu_worker_chunks,min_worker_chunks,max_worker_chunks,requests,on_time,late,dropped,pending,p95_response_ns,"
	     "p50_response_ns,p99_response_ns,completed_fraction");
	for (int i = 1; i < argc; i++) {
		FILE *file = fopen(argv[i], "r");
		char *line = NULL;
		size_t capacity = 0, n = 0;
		uint64_t chunks = 0, minimum = UINT64_MAX, maximum = 0;
		unsigned int outcomes[4] = {0};
		int samples = 0;

		if (!file) {
			perror(argv[i]);
			return EXIT_FAILURE;
		}
		while (getline(&line, &capacity, file) >= 0) {
			unsigned int task, field, outcome;
			uint64_t a, b, c, d;

			if (!strncmp(line, "task,request,", 13)) {
				samples = 1;
				continue;
			}
			if (!samples) {
				if (sscanf(line, "%u,%u,%" SCNu64 ",%" SCNu64,
					   &task, &field, &a, &b) == 4 && field == 0) {
					chunks += b;
					if (b < minimum) minimum = b;
					if (b > maximum) maximum = b;
				}
				continue;
			}
			if (sscanf(line, "%u,%u,%" SCNu64 ",%" SCNu64 ",%" SCNu64 ",%" SCNu64 ",%u",
				   &task, &field, &a, &b, &c, &d, &outcome) != 7 ||
			    outcome >= 4 || (outcome < 2 && c < a)) {
				fprintf(stderr, "Invalid sample in %s\n", argv[i]);
				return EXIT_FAILURE;
			}
			outcomes[outcome]++;
			if (outcome < 2) {
				if (n == response_capacity) {
					size_t grown = response_capacity ? 2 * response_capacity : 4096;
					uint64_t *next = realloc(responses, grown * sizeof(*next));

					if (!next) {
						perror("realloc");
						return EXIT_FAILURE;
					}
					responses = next;
					response_capacity = grown;
				}
				responses[n++] = c - a;
			}
		}
		if (ferror(file) || fclose(file) || !samples)
			return EXIT_FAILURE;
		free(line);
		qsort(responses, n, sizeof(responses[0]), compare);
		unsigned int requests = outcomes[0] + outcomes[1] + outcomes[2] + outcomes[3];

		/* Nearest-rank percentiles; p99 needs at least 100 completions, else empty. */
		printf("%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%" PRIu64 ",",
		       argv[i], chunks, minimum == UINT64_MAX ? 0 : minimum, maximum,
		       requests, outcomes[0], outcomes[1], outcomes[2], outcomes[3],
		       n ? responses[(95 * n + 99) / 100 - 1] : 0);
		if (n)
			printf("%" PRIu64, responses[(50 * n + 99) / 100 - 1]);
		putchar(',');
		if (n >= 100)
			printf("%" PRIu64, responses[(99 * n + 99) / 100 - 1]);
		printf(",%.6f\n", requests ? (double)n / requests : 0.0);
	}
	free(responses);
	return EXIT_SUCCESS;
}
