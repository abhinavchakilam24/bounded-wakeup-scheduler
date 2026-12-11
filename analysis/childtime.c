// SPDX-License-Identifier: GPL-2.0
/*
 * Run a command and record the CPU time of it and of every descendant it reaped. The
 * kernel scales user and system time so that their sum is the exact runtime
 * (sum_exec_runtime); only the split between them is estimated. GNU time prints that
 * sum with 10 ms resolution, too coarse for foreign time on a 2 s window (decision D13).
 *
 *   childtime OUTPUT -- COMMAND [ARGUMENT]...
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static uint64_t timeval_ns(struct timeval value)
{
	return (uint64_t)value.tv_sec * 1000000000ULL + (uint64_t)value.tv_usec * 1000ULL;
}

int main(int argc, char **argv)
{
	struct rusage usage;
	pid_t child;
	int status;
	FILE *output;

	if (argc < 4 || strcmp(argv[2], "--")) {
		fputs("Usage: childtime OUTPUT -- COMMAND [ARGUMENT]...\n", stderr);
		return 2;
	}
	child = fork();
	if (child < 0) {
		perror("fork");
		return 1;
	}
	if (!child) {
		execvp(argv[3], argv + 3);
		perror(argv[3]);
		_exit(127);
	}
	while (waitpid(child, &status, 0) < 0) {
		if (errno != EINTR) {
			perror("waitpid");
			return 1;
		}
	}
	if (getrusage(RUSAGE_CHILDREN, &usage)) {
		perror("getrusage");
		return 1;
	}
	output = fopen(argv[1], "w");
	if (!output || fprintf(output, "cpu_ns=%llu\n", (unsigned long long)
			       (timeval_ns(usage.ru_utime) + timeval_ns(usage.ru_stime))) < 0 ||
	    fclose(output)) {
		perror(argv[1]);
		return 1;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
