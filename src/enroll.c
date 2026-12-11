// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#ifndef SCHED_EXT
#define SCHED_EXT 7
#endif

static bool active_epoch(const char *ops, uint64_t *epoch)
{
	FILE *file = fopen("/sys/kernel/sched_ext/root/ops", "r");
	char name[16];
	bool valid;

	if (!file)
		return false;
	valid = fscanf(file, "%15s", name) == 1 && strcmp(name, ops) == 0;
	if (fclose(file) || !valid)
		return false;
	file = fopen("/sys/kernel/sched_ext/enable_seq", "r");
	if (!file)
		return false;
	valid = fscanf(file, "%" SCNu64, epoch) == 1;
	return fclose(file) == 0 && valid;
}

static void usage(FILE *stream)
{
	fputs("Usage: enroll --cpu ID [--ops NAME | --class normal] -- COMMAND [ARG ...]\n"
	      "Pin and enroll the new command and its inheriting workers in the attached\n"
	      "sched_ext scheduler NAME (default bwb). --class normal pins the command\n"
	      "without changing its scheduling class, for native-kernel baselines.\n", stream);
}

int main(int argc, char **argv)
{
	struct sched_param param = { .sched_priority = 0 };
	cpu_set_t allowed, target;
	const char *ops = "bwb";
	bool native = false;
	char *end;
	unsigned long cpu;
	int nice_value, command;
	uint64_t before = 0, after;

	if (argc == 2 && !strcmp(argv[1], "--help")) {
		usage(stdout);
		return EXIT_SUCCESS;
	}
	if (argc < 5 || strcmp(argv[1], "--cpu") || argv[2][0] < '0' || argv[2][0] > '9') {
		usage(stderr);
		return EXIT_FAILURE;
	}
	command = 3;
	if (argc > 6 && !strcmp(argv[3], "--ops")) {
		ops = argv[4];
		command = 5;
	} else if (argc > 6 && !strcmp(argv[3], "--class") && !strcmp(argv[4], "normal")) {
		native = true;
		command = 5;
	}
	if (strcmp(argv[command], "--") || command + 1 >= argc) {
		usage(stderr);
		return EXIT_FAILURE;
	}
	errno = 0;
	cpu = strtoul(argv[2], &end, 10);
	if (errno || *end || cpu >= CPU_SETSIZE) {
		fputs("Invalid CPU ID.\n", stderr);
		return EXIT_FAILURE;
	}
	if (sched_getaffinity(0, sizeof(allowed), &allowed) < 0) {
		perror("sched_getaffinity");
		return EXIT_FAILURE;
	}
	if (!CPU_ISSET((size_t)cpu, &allowed)) {
		fputs("Target CPU is outside the command's allowed mask.\n", stderr);
		return EXIT_FAILURE;
	}
	errno = 0;
	nice_value = getpriority(PRIO_PROCESS, 0);
	if (errno) {
		perror("getpriority");
		return EXIT_FAILURE;
	}
	if (nice_value) {
		fputs("The workload must start at nice 0.\n", stderr);
		return EXIT_FAILURE;
	}
	if (!native && !active_epoch(ops, &before)) {
		fprintf(stderr, "%s must be attached before launching a workload.\n", ops);
		return EXIT_FAILURE;
	}

	CPU_ZERO(&target);
	CPU_SET((size_t)cpu, &target);
	if (sched_setaffinity(0, sizeof(target), &target) < 0) {
		perror("sched_setaffinity");
		return EXIT_FAILURE;
	}
	if (native) {
		if (sched_getscheduler(0) != SCHED_OTHER) {
			fputs("A native baseline must start in SCHED_OTHER.\n", stderr);
			return EXIT_FAILURE;
		}
	} else {
		if (sched_setscheduler(0, SCHED_EXT, &param) < 0) {
			perror("sched_setscheduler(SCHED_EXT)");
			return EXIT_FAILURE;
		}
		if (!active_epoch(ops, &after) || after != before ||
		    sched_getscheduler(0) != SCHED_EXT) {
			fprintf(stderr, "%s enrollment did not survive the scheduling transition.\n",
				ops);
			return EXIT_FAILURE;
		}
	}
	execvp(argv[command + 1], argv + command + 1);
	perror("execvp");
	return EXIT_FAILURE;
}
