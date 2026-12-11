// SPDX-License-Identifier: GPL-2.0
/*
 * Summarize one scripts/app.sh run into metric,value lines, from each tool's own output
 * (ab with GNU time, schbench, hackbench, 7-Zip, make and gzip timings). The
 * optional loader log adds its final counters, as summarize-suite does.
 */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "suite_math.h"

enum { LINE = 4096, RUNS = 4096 };

static char recipe[64];

static void die(const char *what, const char *detail)
{
	fprintf(stderr, "summarize-apps: %s: %s\n", what, detail);
	exit(EXIT_FAILURE);
}

static void metric(const char *name, double value)
{
	if (!isnan(value))
		printf("%s,%.9g\n", name, value);
}

/* The number after the first occurrence of key in line, or NAN. */
static double after(const char *line, const char *key)
{
	const char *at = strstr(line, key);

	return at ? strtod(at + strlen(key), NULL) : NAN;
}

static void ab(FILE *file)
{
	char line[LINE];
	bool mean_seen = false;

	while (fgets(line, sizeof(line), file)) {
		if (strstr(line, "Complete requests:"))
			metric("requests", after(line, "Complete requests:"));
		else if (strstr(line, "Failed requests:"))
			metric("failed_requests", after(line, "Failed requests:"));
		else if (strstr(line, "Requests per second:"))
			metric("requests_per_s", after(line, "Requests per second:"));
		else if (strstr(line, "Time per request:") && !mean_seen) {
			metric("response_mean_ms", after(line, "Time per request:"));
			mean_seen = true;
		} else if (!strncmp(line, "  50%", 5))
			metric("response_p50_ms", after(line, "50%"));
		else if (!strncmp(line, "  99%", 5))
			metric("response_p99_ms", after(line, "99%"));
		else if (!strncmp(line, " 100%", 5))
			metric("response_max_ms", after(line, "100%"));
		else if (strstr(line, "Involuntary context switches:"))
			metric("client_nivcsw", after(line, "Involuntary context switches:"));
		else if (strstr(line, "Voluntary context switches:"))
			metric("client_nvcsw", after(line, "Voluntary context switches:"));
	}
}

/*
 * schbench prints percentile blocks for wakeup and request latency at each interval and
 * again at the end; the last block of each covers the whole run.
 */
static void schbench(FILE *file)
{
	static const char *const names[6] = {
		"wakeup_p50_us", "wakeup_p99_us", "wakeup_p999_us",
		"request_p50_us", "request_p99_us", "request_p999_us",
	};
	double value[6] = { NAN, NAN, NAN, NAN, NAN, NAN }, rps = NAN;
	char line[LINE];
	int section = -1;

	while (fgets(line, sizeof(line), file)) {
		if (strstr(line, "Wakeup Latencies"))
			section = 0;
		else if (strstr(line, "Request Latencies"))
			section = 3;
		else if (strstr(line, "RPS percentiles"))
			section = -1;
		else if (strstr(line, "average rps:"))
			rps = after(line, "average rps:");
		else if (section >= 0 && strstr(line, "50.0th:"))
			value[section] = after(line, "th:");
		else if (section >= 0 && strstr(line, "99.0th:"))
			value[section + 1] = after(line, "th:");
		else if (section >= 0 && strstr(line, "99.9th:"))
			value[section + 2] = after(line, "th:");
	}
	for (int i = 0; i < 6; i++)
		metric(names[i], value[i]);
	metric("requests_per_s", rps);
}

static int compare(const void *left, const void *right)
{
	double a = *(const double *)left, b = *(const double *)right;

	return (a > b) - (a < b);
}

static double median(double *v, size_t n)
{
	qsort(v, n, sizeof(*v), compare);
	return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

/* Repeated fixed-work runs: hackbench and timed builds report seconds, 7-Zip a rating. */
static void simple(FILE *file)
{
	static double runs[RUNS];
	char line[LINE];
	size_t n = 0;
	bool rating = false;

	while (fgets(line, sizeof(line), file) && n < RUNS) {
		if (strstr(line, "Time:"))
			runs[n++] = after(line, "Time:");
		else if (strstr(line, "elapsed_s="))
			runs[n++] = after(line, "elapsed_s=");
		else if (strstr(line, "input_bytes="))
			metric("input_bytes", after(line, "input_bytes="));
		else if (!strncmp(line, "Tot:", 4)) {
			/* 7-Zip: the last field of the Tot: row is its overall rating (MIPS). */
			char *last = strrchr(line, ' ');

			runs[n++] = last ? strtod(last, NULL) : NAN;
			rating = true;
		}
	}
	/* The first run is cold and is discarded (decision D14); app.sh runs at least two. */
	if (n < 2)
		die("fewer than two runs, so no warm run", "fixed-work output");
	metric("cold_runs_discarded", 1);
	metric("runs", (double)(n - 1));
	metric(rating ? "rating_median_mips" : "time_median_s", median(runs + 1, n - 1));
}

static void read_loader(const char *path)
{
	char line[LINE], *token, *save;
	FILE *file = fopen(path, "r");

	if (!file)
		die("cannot open", path);
	while (fgets(line, sizeof(line), file)) {
		if (strncmp(line, "final ", 6))
			continue;
		for (token = strtok_r(line + 6, " \n", &save); token;
		     token = strtok_r(NULL, " \n", &save)) {
			char *equals = strchr(token, '='), name[128];

			if (!equals)
				continue;
			*equals = 0;
			snprintf(name, sizeof(name), "policy_%.63s", token);
			metric(name, strtod(equals + 1, NULL));
		}
	}
	fclose(file);
}

int main(int argc, char **argv)
{
	char line[LINE];
	FILE *file;

	if (argc != 2 && argc != 3) {
		fputs("Usage: summarize-apps APP_OUTPUT [LOADER.log] > metrics.csv\n", stderr);
		return EXIT_FAILURE;
	}
	file = fopen(argv[1], "r");
	if (!file)
		die("cannot open", argv[1]);
	if (!fgets(line, sizeof(line), file) || sscanf(line, "app recipe=%63s", recipe) != 1)
		die("missing app header", argv[1]);
	puts("metric,value");
	if (!strcmp(recipe, "apache-ab"))
		ab(file);
	else if (!strcmp(recipe, "schbench"))
		schbench(file);
	else
		simple(file);
	fclose(file);
	if (argc == 3)
		read_loader(argv[2]);
	return EXIT_SUCCESS;
}
