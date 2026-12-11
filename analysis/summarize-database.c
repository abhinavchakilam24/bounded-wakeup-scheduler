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

/* Profiles with no Fibonacci worker beside the database. */
static bool database_alone(const char *profile)
{
	return !strcmp(profile, "vm-db-alone") || !strcmp(profile, "paper-128");
}

/*
 * Fibonacci's CPU time inside the client window, from the runner's per-thread timeline.
 * Its own once-a-second samples stop while it is starved, so they cannot show a share
 * near zero. Returns false for results recorded without a timeline.
 */
static bool fibo_timeline(const char *dir, const char *profile, const char *mode,
			  double begin, double end, double *window_ns, double *cpu_ns)
{
	char path[4096], line[256], name[64];
	uint64_t time, used, first_time = 0, first_used = 0, last_time = 0, last_used = 0;
	int length = snprintf(path, sizeof(path), "%s/%s-%s.threadtime.csv", dir, profile, mode);
	FILE *file;

	require(length > 0 && (size_t)length < sizeof(path), "result path");
	file = fopen(path, "r");
	if (!file)
		return false;
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "%" SCNu64 ",%*u,%*u,%63[^,],%" SCNu64, &time, name, &used) != 3 ||
		    strcmp(name, "fibo") || (double)time < begin * SECOND ||
		    (double)time > end * SECOND)
			continue;
		if (!first_time) {
			first_time = time;
			first_used = used;
		}
		last_time = time;
		last_used = used;
	}
	fclose(file);
	*window_ns = (double)(last_time - first_time);
	*cpu_ns = (double)(last_used - first_used);
	return last_time > first_time;
}

static void summarize(const char *dir, const char *profile, const char *mode)
{
	char line[1024];
	unsigned int threads = 0, ignored = 0, count = 0;
	double tps = 0, p95 = 0, real = 0, user = 0, system = 0;
	double begin, end;
	uint64_t start, wall, cpu = 0, chunks = 0, first_wall = 0, first_cpu = 0,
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

	if (database_alone(profile)) {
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
	double window_ns, cpu_ns;

	if (fibo_timeline(dir, profile, mode, begin, end, &window_ns, &cpu_ns)) {
		/* The work per CPU second is fixed, so the whole run gives the chunk rate. */
		require(cpu > 0, "Fibonacci total");
		printf("%.3f,%.2f,%.1f\n", window_ns / SECOND, 100 * cpu_ns / window_ns,
		       SECOND * cpu_ns / window_ns * (double)chunks / (double)cpu);
		return;
	}
	require(last_wall > first_wall && last_cpu >= first_cpu &&
		last_chunks >= first_chunks, "interior Fibonacci window");
	printf("%.3f,%.2f,%.1f\n", (double)(last_wall - first_wall) / SECOND,
	       100 * (double)(last_cpu - first_cpu) / (double)(last_wall - first_wall),
	       SECOND * (double)(last_chunks - first_chunks) / (double)(last_wall - first_wall));
}

/* Policies come from the runner's modes.txt; older result directories lack it. */
static size_t read_modes(const char *dir, bool compare_override, char modes[][32], size_t limit)
{
	static const char *const defaults[] = { "linux", "fair-only", "bounded", "uncapped", "bounded-override" };
	char path[4096], line[64];
	size_t count = 0;
	FILE *file;
	int length = snprintf(path, sizeof(path), "%s/modes.txt", dir);

	require(length > 0 && (size_t)length < sizeof(path), "result path");
	file = fopen(path, "r");
	if (!file) {
		count = sizeof(defaults) / sizeof(defaults[0]) - !compare_override;
		for (size_t i = 0; i < count; i++)
			snprintf(modes[i], sizeof(modes[i]), "%s", defaults[i]);
		return count;
	}
	while (fgets(line, sizeof(line), file)) {
		line[strcspn(line, "\n")] = 0;
		require(count < limit && line[0] && strlen(line) < sizeof(modes[0]), "modes.txt entry");
		memcpy(modes[count++], line, strlen(line) + 1);
	}
	fclose(file);
	require(count > 0, "modes.txt");
	return count;
}

int main(int argc, char **argv)
{
	static const char *const profiles[] = {
		"vm-db-alone", "vm-small", "vm-medium", "paper-80", "vm-one", "paper-128",
	};
	char modes[8][32];
	size_t mode_count;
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
	mode_count = read_modes(argv[1], compare_override, modes, sizeof(modes) / sizeof(modes[0]));
	puts("profile,policy,client_threads,transactions,tps,p95_ms,ignored_errors,client_cpu_pct,fibo_window_s,fibo_cpu_pct,fibo_chunks_per_s");
	for (size_t i = 0; i < profile_count; i++) {
		if (argc > first_profile ? !selected[i] : !strcmp(profiles[i], "vm-one"))
			continue;
		for (size_t j = 0; j < mode_count; j++)
			summarize(argv[1], profiles[i], modes[j]);
	}
	return EXIT_SUCCESS;
}
