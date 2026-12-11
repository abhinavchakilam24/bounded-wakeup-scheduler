// SPDX-License-Identifier: GPL-2.0
/*
 * Summarize one workloads/suite.c trial into metric,value lines (docs/workload-suite.md
 * §8). Metrics are named per worker group: g0 is the family's measured group, g1 the
 * background and g2 any extra sleepers. A quantile without enough samples beyond it is
 * omitted rather than estimated. The optional loader log adds its final counters.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "suite_math.h"

enum { GROUPS = 3, MAX_TASKS = 128, LINE = 4096, MAX_COUNTERS = 32, NAME = 64 };
enum { DONE, LATE, DROPPED, PENDING };

struct series {
	double *v;
	size_t n, capacity;
};

struct group {
	bool present;
	double cpu_ns, completed, operations, nvcsw, nivcsw;
	size_t requests, late, dropped, pending, deadline_requests;
	struct series response, wait, run, slowdown[2];
};

static struct group groups[GROUPS];
static unsigned int task_group[MAX_TASKS];
static double task_cpu[MAX_TASKS];
static double *buckets[MAX_TASKS];
static unsigned int task_count, bucket_count;
static uint64_t horizon_ns, bucket_ns, phase_ms, cpu_busy_ns, children_cpu_ns;
/* The window in CLOCK_MONOTONIC_RAW ns (decision D15); 0 in files written before it. */
static uint64_t window_raw_ns;
/* Files written before decision D13 carry rq_cpu_time as cpu_runtime_ns instead. */
static bool legacy_runtime;
static char counter_names[MAX_COUNTERS][NAME];
static double counter_values[MAX_COUNTERS];
static unsigned int counter_count;

static void die(const char *what, const char *detail)
{
	fprintf(stderr, "summarize-suite: %s: %s\n", what, detail);
	exit(EXIT_FAILURE);
}

static void push(struct series *s, double value)
{
	if (s->n == s->capacity) {
		s->capacity = s->capacity ? 2 * s->capacity : 1024;
		s->v = realloc(s->v, s->capacity * sizeof(*s->v));
		if (!s->v)
			die("out of memory", "series");
	}
	s->v[s->n++] = value;
}

static int compare(const void *left, const void *right)
{
	double a = *(const double *)left, b = *(const double *)right;

	return (a > b) - (a < b);
}

static void metric(const char *name, double value)
{
	if (!isnan(value))
		printf("%s,%.9g\n", name, value);
}

static void quantiles(const char *prefix, struct series *s, double scale)
{
	static const unsigned int per_mille[] = { 500, 990, 999 };
	static const char *const label[] = { "p50", "p99", "p999" };
	char name[NAME * 2];

	if (!s->n)
		return;
	qsort(s->v, s->n, sizeof(*s->v), compare);
	for (size_t i = 0; i < 3; i++) {
		if (!suite_quantile_reportable(s->n, per_mille[i]))
			continue;
		snprintf(name, sizeof(name), "%s_%s", prefix, label[i]);
		metric(name, s->v[suite_quantile_index(s->n, per_mille[i])] * scale);
	}
}

static uint64_t header_field(const char *line, const char *key)
{
	char pattern[NAME];
	const char *at;

	snprintf(pattern, sizeof(pattern), " %s=", key);
	at = strstr(line, pattern);
	if (!at)
		die("missing header field", key);
	return strtoull(at + strlen(pattern), NULL, 10);
}

static void add_counter(const char *name, double value)
{
	unsigned int i;

	for (i = 0; i < counter_count && strcmp(counter_names[i], name); i++)
		;
	if (i == counter_count) {
		if (counter_count == MAX_COUNTERS || strlen(name) >= NAME)
			die("too many counters", name);
		strcpy(counter_names[counter_count++], name);
	}
	counter_values[i] += value;
}

static void read_workload(const char *path)
{
	char line[LINE];
	int section = 0;
	FILE *file = fopen(path, "r");

	if (!file)
		die("cannot open", path);
	while (fgets(line, sizeof(line), file)) {
		if (!strncmp(line, "suite ", 6)) {
			horizon_ns = header_field(line, "horizon_ns");
			bucket_ns = header_field(line, "bucket_ns");
			phase_ms = header_field(line, "phase_ms");
			legacy_runtime = !strstr(line, " cpu_busy_ns=");
			cpu_busy_ns = header_field(line, legacy_runtime ? "cpu_runtime_ns" :
								   "cpu_busy_ns");
			children_cpu_ns = header_field(line, "children_cpu_ns");
			window_raw_ns = strstr(line, " window_raw_ns=") ?
					header_field(line, "window_raw_ns") : 0;
			bucket_count = (unsigned int)(horizon_ns / bucket_ns + 1);
			continue;
		}
		if (!strncmp(line, "task,group,", 11)) {
			section = 1;
			continue;
		}
		if (!strncmp(line, "task,request,", 13)) {
			section = 2;
			continue;
		}
		if (!strncmp(line, "task,bucket,", 12)) {
			section = 3;
			continue;
		}
		if (!strncmp(line, "counter,task,", 13)) {
			section = 4;
			continue;
		}
		if (!bucket_ns)
			die("table before header", path);
		if (section == 1) {
			unsigned int task, group;
			char kind[NAME];
			double completed, cpu, nvcsw, nivcsw, operations;

			if (sscanf(line, "%u,%u,%63[^,],%*[^,],%lf,%lf,%*[^,],%*[^,],%*[^,],%*[^,],%*[^,],%*[^,],%lf,%lf,%lf",
				   &task, &group, kind, &completed, &cpu, &nvcsw, &nivcsw,
				   &operations) != 8 || task >= MAX_TASKS || group >= GROUPS)
				die("malformed task row", line);
			task_group[task] = group;
			task_cpu[task] = cpu;
			if (task >= task_count)
				task_count = task + 1;
			buckets[task] = calloc(bucket_count, sizeof(double));
			if (!buckets[task])
				die("out of memory", "buckets");
			groups[group].present = true;
			groups[group].cpu_ns += cpu;
			groups[group].completed += completed;
			groups[group].operations += operations;
			groups[group].nvcsw += nvcsw;
			groups[group].nivcsw += nivcsw;
		} else if (section == 2) {
			unsigned int task, cls, outcome;
			uint64_t release, first, finish, deadline;
			double cpu;
			struct group *g;

			if (sscanf(line, "%u,%*u,%" SCNu64 ",%" SCNu64 ",%" SCNu64 ",%lf,%*u,%u,%"
				   SCNu64 ",%u", &task, &release, &first, &finish, &cpu, &cls,
				   &deadline, &outcome) != 8 || task >= task_count || cls > 1)
				die("malformed request row", line);
			g = &groups[task_group[task]];
			g->requests++;
			if (deadline)
				g->deadline_requests++;
			if (outcome == DROPPED) {
				g->dropped++;
				continue;
			}
			if (outcome == PENDING) {
				g->pending++;
				continue;
			}
			if (outcome == LATE)
				g->late++;
			push(&g->response, (double)(finish - release));
			push(&g->wait, (double)(first - release));
			push(&g->run, (double)(finish - first));
			if (cpu > 0)
				push(&g->slowdown[cls], (double)(finish - release) / cpu);
		} else if (section == 3) {
			unsigned int task, bucket;
			double service;

			if (sscanf(line, "%u,%u,%lf", &task, &bucket, &service) != 3 ||
			    task >= task_count || bucket >= bucket_count)
				die("malformed bucket row", line);
			buckets[task][bucket] = service;
		} else if (section == 4) {
			char name[NAME];
			double value;

			if (sscanf(line, "counter,%*u,%63[^,],%lf", name, &value) != 2)
				die("malformed counter row", line);
			add_counter(name, value);
		}
	}
	fclose(file);
	if (!bucket_ns || !task_count)
		die("incomplete workload output", path);
}

/* Mean and minimum Jain index of group 0 over windows of `width` buckets. */
static void windowed_jain(unsigned int width, const char *label)
{
	double x[MAX_TASKS], sum = 0, minimum = INFINITY;
	unsigned int windows = 0, members = 0, full = (unsigned int)(horizon_ns / bucket_ns);
	char name[NAME];

	for (unsigned int t = 0; t < task_count; t++)
		members += task_group[t] == 0;
	if (members < 2)
		return;
	for (unsigned int b = 0; b + width <= full; b += width) {
		unsigned int n = 0;
		double jain;

		for (unsigned int t = 0; t < task_count; t++) {
			if (task_group[t])
				continue;
			x[n] = 0;
			for (unsigned int k = b; k < b + width; k++)
				x[n] += buckets[t][k];
			n++;
		}
		jain = suite_jain(x, n);
		if (isnan(jain))
			continue;
		sum += jain;
		minimum = jain < minimum ? jain : minimum;
		windows++;
	}
	if (!windows)
		return;
	snprintf(name, sizeof(name), "g0_jain_%s_mean", label);
	metric(name, sum / windows);
	snprintf(name, sizeof(name), "g0_jain_%s_min", label);
	metric(name, minimum);
}

/*
 * After each phase change, the time until the background group's share in 100 ms
 * windows comes within 0.1 of its mean over the second half of that phase.
 */
static void convergence(void)
{
	unsigned int width = (unsigned int)(100000000 / bucket_ns);
	unsigned int per_phase = (unsigned int)(phase_ms * 1000000 / bucket_ns / width);
	unsigned int windows = (unsigned int)(horizon_ns / bucket_ns) / width, phases = 0;
	double *share, total = 0, worst = 0;

	if (!phase_ms || !groups[1].present || per_phase < 2 || windows < 2 * per_phase)
		return;
	share = calloc(windows, sizeof(*share));
	if (!share)
		die("out of memory", "convergence");
	for (unsigned int w = 0; w < windows; w++) {
		for (unsigned int t = 0; t < task_count; t++)
			if (task_group[t] == 1)
				for (unsigned int k = w * width; k < (w + 1) * width; k++)
					share[w] += buckets[t][k];
		share[w] /= (double)width * (double)bucket_ns;
	}
	for (unsigned int p = 1; (p + 1) * per_phase <= windows; p++) {
		unsigned int first = p * per_phase, half = first + per_phase / 2;
		double steady = 0, delay = (double)per_phase * 100;

		for (unsigned int w = half; w < first + per_phase; w++)
			steady += share[w];
		steady /= first + per_phase - half;
		for (unsigned int w = first; w < first + per_phase; w++) {
			if (fabs(share[w] - steady) <= 0.1) {
				delay = (double)(w - first) * 100;
				break;
			}
		}
		total += delay;
		worst = delay > worst ? delay : worst;
		phases++;
	}
	free(share);
	if (phases) {
		metric("g1_convergence_mean_ms", total / phases);
		metric("g1_convergence_max_ms", worst);
	}
}

static void read_loader(const char *path)
{
	char line[LINE], *token, *save;
	FILE *file = fopen(path, "r");
	bool found = false;

	if (!file)
		die("cannot open", path);
	while (fgets(line, sizeof(line), file)) {
		if (strncmp(line, "final ", 6))
			continue;
		found = true;
		for (token = strtok_r(line + 6, " \n", &save); token;
		     token = strtok_r(NULL, " \n", &save)) {
			char *equals = strchr(token, '=');
			char name[NAME * 2];

			if (!equals)
				continue;
			*equals = 0;
			snprintf(name, sizeof(name), "policy_%.63s", token);
			metric(name, strtod(equals + 1, NULL));
		}
	}
	fclose(file);
	if (!found)
		die("loader log has no final counters", path);
}

/* Jain's index of the group's per-thread CPU time over the whole horizon. */
static double whole_run_jain(unsigned int group)
{
	double x[MAX_TASKS];
	size_t n = 0;

	for (unsigned int t = 0; t < task_count; t++)
		if (task_group[t] == group)
			x[n++] = task_cpu[t];
	return n > 1 ? suite_jain(x, n) : NAN;
}

/* Threads of a group that received under 1% of the group's mean CPU time (paper §5.2). */
static double starved(unsigned int group)
{
	double total = 0, count = 0, n = 0;

	for (unsigned int t = 0; t < task_count; t++)
		if (task_group[t] == group) {
			total += task_cpu[t];
			n++;
		}
	for (unsigned int t = 0; t < task_count; t++)
		if (task_group[t] == group && task_cpu[t] < 0.01 * total / n)
			count++;
	return count;
}

static void group_metric(unsigned int group, const char *suffix, double value)
{
	char name[NAME * 2];

	snprintf(name, sizeof(name), "g%u_%s", group, suffix);
	metric(name, value);
}

int main(int argc, char **argv)
{
	char name[NAME * 2];

	if (argc != 2 && argc != 3) {
		fputs("Usage: summarize-suite WORKLOAD.csv [LOADER.log] > metrics.csv\n", stderr);
		return EXIT_FAILURE;
	}
	read_workload(argv[1]);
	puts("metric,value");
	metric("horizon_s", (double)horizon_ns / 1e9);
	for (unsigned int i = 0; i < GROUPS; i++) {
		struct group *g = &groups[i];
		size_t done = g->response.n;

		if (!g->present)
			continue;
		group_metric(i, "cpu_share", g->cpu_ns / (double)horizon_ns);
		group_metric(i, "completed", g->completed);
		group_metric(i, "nvcsw", g->nvcsw);
		group_metric(i, "nivcsw", g->nivcsw);
		group_metric(i, "starved_threads", starved(i));
		group_metric(i, "jain_total", whole_run_jain(i));
		if (!g->requests)
			continue;
		group_metric(i, "operations", g->operations);
		group_metric(i, "requests", (double)g->requests);
		group_metric(i, "dropped", (double)g->dropped);
		group_metric(i, "pending", (double)g->pending);
		group_metric(i, "late", (double)g->late);
		group_metric(i, "completed_fraction", (double)done / (double)g->requests);
		if (g->deadline_requests)
			group_metric(i, "deadline_miss_ratio",
				     (double)(g->late + g->dropped + g->pending) /
				     (double)g->deadline_requests);
		snprintf(name, sizeof(name), "g%u_response_ms", i);
		quantiles(name, &g->response, 1e-6);
		snprintf(name, sizeof(name), "g%u_wait_ms", i);
		quantiles(name, &g->wait, 1e-6);
		snprintf(name, sizeof(name), "g%u_run_ms", i);
		quantiles(name, &g->run, 1e-6);
		for (unsigned int c = 0; c < 2; c++) {
			snprintf(name, sizeof(name), "g%u_class%u_slowdown", i, c);
			quantiles(name, &g->slowdown[c], 1);
		}
	}
	{
		double workload_ns = (double)children_cpu_ns;

		for (unsigned int i = 0; i < GROUPS; i++)
			workload_ns += groups[i].cpu_ns;
		for (unsigned int c = 0; c < counter_count; c++)
			if (!strcmp(counter_names[c], "child_service_ns"))
				workload_ns += counter_values[c];
		/* CPU time is in raw-counter ns, so the shares divide by the raw window. */
		double window = window_raw_ns ? (double)window_raw_ns : (double)horizon_ns;

		/* Busy time on the workload CPU during the window that this workload did not use. */
		metric(legacy_runtime ? "cpu_runtime_share" : "cpu_busy_share",
		       (double)cpu_busy_ns / window);
		metric("workload_cpu_share", workload_ns / window);
		metric("foreign_cpu_share", ((double)cpu_busy_ns - workload_ns) / window);
		/* How far NTP slewed CLOCK_MONOTONIC against the raw counter during the window. */
		if (window_raw_ns)
			metric("clock_rate_ppm", ((double)horizon_ns / window - 1) * 1e6);
	}
	windowed_jain(1, "10ms");
	windowed_jain(10, "100ms");
	windowed_jain(100, "1s");
	convergence();
	for (unsigned int c = 0; c < counter_count; c++) {
		snprintf(name, sizeof(name), "counter_%.63s", counter_names[c]);
		metric(name, counter_values[c]);
	}
	if (argc == 3)
		read_loader(argv[2]);
	return EXIT_SUCCESS;
}
