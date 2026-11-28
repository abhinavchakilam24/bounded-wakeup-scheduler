// SPDX-License-Identifier: GPL-2.0
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SECOND 1000000000.0

static FILE *open_result(const char *dir, const char *profile,
			 const char *mode, const char *suffix)
{
	char path[4096];
	int length = snprintf(path, sizeof(path), "%s/%s-%s.%s", dir, profile, mode, suffix);
	FILE *file;

	if (length < 0 || (size_t)length >= sizeof(path)) {
		fputs("Result path too long\n", stderr);
		exit(EXIT_FAILURE);
	}
	file = fopen(path, "r");
	if (!file) {
		perror(path);
		exit(EXIT_FAILURE);
	}
	return file;
}

static void require(bool condition, const char *description)
{
	if (!condition) {
		fprintf(stderr, "Missing or invalid %s\n", description);
		exit(EXIT_FAILURE);
	}
}

static void summarize(const char *dir, const char *profile, const char *mode)
{
	char line[1024];
	unsigned int threads = 0, ignored = 0, count = 0;
	double tps = 0, p95 = 0, real = 0, user = 0, system = 0;
	double begin, end;
	uint64_t start, wall, cpu, chunks, first_wall = 0, first_cpu = 0,
		 first_chunks = 0, last_wall = 0, last_cpu = 0, last_chunks = 0;
	FILE *file = open_result(dir, profile, mode, "sysbench");

	while (fgets(line, sizeof(line), file)) {
		unsigned int total;

		if (sscanf(line, " Number of threads: %u", &total) == 1)
			threads = total;
		if (sscanf(line, " transactions: %u (%lf per sec.)", &total, &tps) == 2)
			count = total;
		if (sscanf(line, " ignored errors: %u", &total) == 1)
			ignored = total;
		(void)sscanf(line, " 95th percentile: %lf", &p95);
	}
	fclose(file);
	require(threads && count && tps > 0 && p95 > 0, "Sysbench summary");

	file = open_result(dir, profile, mode, "client-time");
	while (fgets(line, sizeof(line), file)) {
		(void)sscanf(line, "real %lf", &real);
		(void)sscanf(line, "user %lf", &user);
		(void)sscanf(line, "sys %lf", &system);
	}
	fclose(file);
	require(real > 0, "client elapsed time");
	printf("%s,%s,%u,%u,%.2f,%.2f,%u,%.2f,", profile, mode, threads,
	       count, tps, p95, ignored, 100 * (user + system) / real);

	if (!strcmp(profile, "vm-db-alone")) {
		puts(",,");
		return;
	}

	file = open_result(dir, profile, mode, "window");
	require(fscanf(file, "client_start_uptime_s=%lf\nclient_end_uptime_s=%lf",
		       &begin, &end) == 2 && end > begin, "client window");
	fclose(file);
	file = open_result(dir, profile, mode, "fibo.csv");
	require(fgets(line, sizeof(line), file) &&
		sscanf(line, "start_ns=%" SCNu64, &start) == 1, "Fibonacci start");
	while (fgets(line, sizeof(line), file)) {
		double uptime;

		if (sscanf(line, "%" SCNu64 ",%" SCNu64 ",%" SCNu64,
			   &wall, &cpu, &chunks) != 3)
			continue;
		uptime = ((double)start + (double)wall) / SECOND;
		/* Keep complete interior intervals, with margin for uptime precision. */
		if (uptime < begin + 0.02 || uptime > end - 0.02)
			continue;
		if (!first_wall) {
			first_wall = wall;
			first_cpu = cpu;
			first_chunks = chunks;
		}
		last_wall = wall;
		last_cpu = cpu;
		last_chunks = chunks;
	}
	fclose(file);
	require(last_wall > first_wall && last_cpu >= first_cpu &&
		last_chunks >= first_chunks, "interior Fibonacci window");
	printf("%.3f,%.2f,%.1f\n", (double)(last_wall - first_wall) / SECOND,
	       100 * (double)(last_cpu - first_cpu) / (double)(last_wall - first_wall),
	       SECOND * (double)(last_chunks - first_chunks) / (double)(last_wall - first_wall));
}

int main(int argc, char **argv)
{
	static const char *const profiles[] = {
		"vm-db-alone", "vm-small", "vm-medium", "paper-80", "vm-one",
	};
	static const char *const modes[] = { "linux", "fair-only", "bounded", "uncapped", "bounded-override" };
	bool selected[sizeof(profiles) / sizeof(profiles[0])] = { false };
	const size_t profile_count = sizeof(profiles) / sizeof(profiles[0]);
	const bool compare_override = argc > 2 && !strcmp(argv[2], "--compare-override");
	const int first_profile = compare_override ? 3 : 2;
	const char *usage = "Usage: summarize-database RESULT_DIRECTORY [--compare-override] [PROFILE ...]\n";

	if (argc == 2 && !strcmp(argv[1], "--help")) {
		fputs(usage, stdout);
		return EXIT_SUCCESS;
	}
	if (argc < 2) {
		fputs(usage, stderr);
		return EXIT_FAILURE;
	}
	for (int arg = first_profile; arg < argc; arg++) {
		size_t i = 0;

		while (i < profile_count && strcmp(argv[arg], profiles[i]))
			i++;
		if (i == profile_count || selected[i]) {
			fprintf(stderr, "Unknown or duplicate profile: %s\n", argv[arg]);
			return EXIT_FAILURE;
		}
		selected[i] = true;
	}
	puts("profile,policy,client_threads,transactions,tps,p95_ms,ignored_errors,client_cpu_pct,fibo_window_s,fibo_cpu_pct,fibo_chunks_per_s");
	for (size_t i = 0; i < profile_count; i++) {
		if (argc > first_profile ? !selected[i] : !strcmp(profiles[i], "vm-one"))
			continue;
		for (size_t j = 0; j < sizeof(modes) / sizeof(modes[0]) - !compare_override; j++)
			summarize(argv[1], profiles[i], modes[j]);
	}
	return EXIT_SUCCESS;
}
