// SPDX-License-Identifier: GPL-2.0
/*
 * Sample every thread's cumulative on-CPU time from /proc/PID/task/TID/schedstat, for
 * cumulative-runtime timelines (paper Figs. 1 and 3). Threads that appear later are
 * included; threads that exit simply stop appearing. Run it off the measured CPU when
 * one exists; on one vCPU its own cost is part of the trial's foreign time.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <signal.h>
#include <stdbool.h>
#include <unistd.h>

#include "../workloads/harness.h"

static volatile sig_atomic_t stopping;

static void stop(int signal_number)
{
	(void)signal_number;
	stopping = 1;
}

/* Prints one row per live thread of pid; returns false once the process is gone. */
static bool sample(const char *pid, uint64_t t)
{
	char path[512], comm[64];
	struct dirent *entry;
	DIR *tasks;

	snprintf(path, sizeof(path), "/proc/%.32s/task", pid);
	tasks = opendir(path);
	if (!tasks)
		return false;
	while ((entry = readdir(tasks))) {
		unsigned long long on_cpu_ns;
		FILE *file;

		if (entry->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/proc/%.32s/task/%.64s/schedstat", pid, entry->d_name);
		file = fopen(path, "r");
		if (!file)
			continue;
		if (fscanf(file, "%llu", &on_cpu_ns) != 1)
			on_cpu_ns = 0;
		fclose(file);
		snprintf(path, sizeof(path), "/proc/%.32s/task/%.64s/comm", pid, entry->d_name);
		file = fopen(path, "r");
		if (!file || !fgets(comm, sizeof(comm), file))
			strcpy(comm, "-");
		if (file)
			fclose(file);
		comm[strcspn(comm, "\n,")] = 0;
		printf("%" PRIu64 ",%s,%s,%s,%llu\n", t, pid, entry->d_name, comm, on_cpu_ns);
	}
	closedir(tasks);
	return true;
}

int main(int argc, char **argv)
{
	struct sigaction action = { .sa_handler = stop };
	uint64_t interval_ns, next;

	if (argc < 3) {
		fputs("Usage: threadtime INTERVAL_MS PID...\n"
		      "Prints time_ns,pid,tid,comm,on_cpu_ns until every PID exits or SIGTERM.\n",
		      stderr);
		return EXIT_FAILURE;
	}
	interval_ns = parse_u64(argv[1], "interval") * MS;
	if (!interval_ns || sigemptyset(&action.sa_mask) || sigaction(SIGTERM, &action, NULL))
		check(EINVAL, "setup");
	puts("time_ns,pid,tid,comm,on_cpu_ns");
	for (next = now(CLOCK_MONOTONIC); !stopping; next += interval_ns) {
		bool alive = false;

		for (int i = 2; i < argc; i++)
			alive |= sample(argv[i], now(CLOCK_MONOTONIC));
		fflush(stdout);
		if (!alive)
			break;
		if (next + interval_ns > now(CLOCK_MONOTONIC))
			sleep_to(next + interval_ns);
	}
	return EXIT_SUCCESS;
}
