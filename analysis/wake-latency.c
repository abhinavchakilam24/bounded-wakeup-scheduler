// SPDX-License-Identifier: GPL-2.0
/*
 * Kernel wake-to-run delay for the interactive workers of one traced trial.
 *
 * Input is a directory written by scripts/trace-synthetic.sh: perf's events.log
 * (CLOCK_MONOTONIC timestamps) and the trial's run-index.tsv and workload.csv.
 * For each sched_wakeup of an interactive worker inside the measured window,
 * the delay ends at the next sched_switch onto that thread. Wakeups that do not
 * reach a switch before the window ends are counted as censored, never dropped.
 */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_TIDS = 17, LINE = 4096 };

struct target {
	long tid;
	uint64_t pending_wake_ns;
	bool pending;
};

static struct target targets[MAX_TIDS];
static size_t target_count;
static uint64_t *delays;
static size_t delay_count, delay_capacity;

static void die(const char *what, const char *detail)
{
	fprintf(stderr, "wake-latency: %s: %s\n", what, detail);
	exit(EXIT_FAILURE);
}

static FILE *open_path(const char *a, const char *b, const char *c)
{
	char path[3 * LINE];
	FILE *file;

	snprintf(path, sizeof(path), "%s/%s%s", a, b, c);
	file = fopen(path, "r");
	if (!file)
		die("cannot open", path);
	return file;
}

static struct target *find_target(long tid)
{
	for (size_t i = 0; i < target_count; i++)
		if (targets[i].tid == tid)
			return &targets[i];
	return NULL;
}

/* perf prints seconds.nanoseconds; convert exactly without floating point. */
static bool parse_time(const char *text, uint64_t *ns)
{
	char *end;
	unsigned long long seconds = strtoull(text, &end, 10), fraction;
	const char *digits;

	if (*end != '.')
		return false;
	digits = end + 1;
	fraction = strtoull(digits, &end, 10);
	if (end - digits != 9)
		return false;
	*ns = (uint64_t)seconds * UINT64_C(1000000000) + (uint64_t)fraction;
	return true;
}

/* The thread ID is the digits after the last ':' before " [" in "comm:tid [prio]". */
static long task_id(const char *start)
{
	const char *bracket = strstr(start, " [");
	const char *colon = NULL;

	if (!bracket)
		return -1;
	for (const char *p = start; p < bracket; p++)
		if (*p == ':')
			colon = p;
	return colon ? strtol(colon + 1, NULL, 10) : -1;
}

static void record(uint64_t delay)
{
	if (delay_count == delay_capacity) {
		size_t grown = delay_capacity ? 2 * delay_capacity : 1024;
		uint64_t *next = realloc(delays, grown * sizeof(*next));

		if (!next)
			die("out of memory", "delays");
		delays = next;
		delay_capacity = grown;
	}
	delays[delay_count++] = delay;
}

static int compare(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;

	return (a > b) - (a < b);
}

static double percentile_us(double fraction)
{
	size_t rank = (size_t)(fraction * (double)delay_count + 0.999999);

	if (rank < 1)
		rank = 1;
	return (double)delays[rank - 1] / 1000.0;
}

static void analyze(const char *dir)
{
	char line[LINE], id[256] = "", path_suffix[512];
	uint64_t start = 0, horizon = 0, end, censored = 0, wakes = 0;
	FILE *file = open_path(dir, "/trial/run-index.tsv", "");
	bool workers = false;

	if (!fgets(line, sizeof(line), file) || !fgets(line, sizeof(line), file) ||
	    sscanf(line, "%255[^\t]", id) != 1)
		die("missing trial row", dir);
	fclose(file);
	snprintf(path_suffix, sizeof(path_suffix), "/trial/%s/workload.csv", id);
	file = open_path(dir, path_suffix, "");
	target_count = 0;
	while (fgets(line, sizeof(line), file)) {
		unsigned int task, kind;
		long tid;

		if (sscanf(line, "scenario=%*s start_ns=%" SCNu64 " horizon_ns=%" SCNu64,
			   &start, &horizon) == 2)
			continue;
		if (!strncmp(line, "task,kind,", 10)) {
			workers = true;
			continue;
		}
		if (!strncmp(line, "task,request,", 13))
			break;
		/* task,kind,steps,completed,cpu_ns,checksum,tid,... ; kind 0 is the CPU worker. */
		if (workers && sscanf(line, "%u,%u,%*u,%*u,%*u,%*u,%ld", &task, &kind, &tid) == 3 &&
		    kind != 0) {
			if (target_count == MAX_TIDS)
				die("too many workers", dir);
			targets[target_count++] = (struct target){ .tid = tid };
		}
	}
	fclose(file);
	if (!start || !horizon || !target_count)
		die("no window or interactive workers", dir);
	end = start + horizon;

	delay_count = 0;
	file = open_path(dir, "/events.log", "");
	while (fgets(line, sizeof(line), file)) {
		char *event = strstr(line, " sched:sched_");
		char *colon, *stamp;
		uint64_t now;

		if (!event)
			continue;
		/* The timestamp ends with ':' immediately before the event name. */
		colon = event;
		while (colon > line && *colon != ':')
			colon--;
		stamp = colon;
		while (stamp > line && stamp[-1] != ' ')
			stamp--;
		*colon = 0;
		if (!parse_time(stamp, &now))
			die("unparsed timestamp", stamp);
		if (now < start)
			continue;
		if (now >= end)
			break;
		if (!strncmp(event, " sched:sched_wakeup", 19)) {
			char *payload = strchr(event + 1, ' ');
			struct target *t = payload ? find_target(task_id(payload + 1)) : NULL;

			if (t && !t->pending) {
				t->pending = true;
				t->pending_wake_ns = now;
				wakes++;
			}
		} else if (!strncmp(event, " sched:sched_switch:", 20)) {
			char *next = strstr(event, "==> ");
			struct target *t = next ? find_target(task_id(next + 4)) : NULL;

			if (t && t->pending) {
				record(now - t->pending_wake_ns);
				t->pending = false;
			}
		}
	}
	fclose(file);
	for (size_t i = 0; i < target_count; i++)
		censored += targets[i].pending;
	qsort(delays, delay_count, sizeof(*delays), compare);
	printf("%s,%s,%" PRIu64 ",%zu,%" PRIu64, dir, id, wakes, delay_count, censored);
	if (delay_count)
		printf(",%.3f,%.3f,%.3f,%.3f\n", percentile_us(0.50), percentile_us(0.95),
		       delay_count >= 100 ? percentile_us(0.99) : -1.0,
		       (double)delays[delay_count - 1] / 1000.0);
	else
		puts(",,,,");
}

int main(int argc, char **argv)
{
	if (argc < 2 || !strcmp(argv[1], "--help")) {
		fputs("Usage: wake-latency TRACE_DIRECTORY...\n"
		      "Each directory is a scripts/trace-synthetic.sh output. Prints wake-to-run\n"
		      "delay in microseconds for the interactive workers; p99 is -1 below 100 wakes.\n",
		      argc < 2 ? stderr : stdout);
		return argc < 2 ? EXIT_FAILURE : EXIT_SUCCESS;
	}
	puts("trace,row_id,wakeups,matched,censored,p50_us,p95_us,p99_us,max_us");
	for (int i = 1; i < argc; i++)
		analyze(argv[i]);
	free(delays);
	return EXIT_SUCCESS;
}
