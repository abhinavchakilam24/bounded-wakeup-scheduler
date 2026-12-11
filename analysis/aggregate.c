// SPDX-License-Identifier: GPL-2.0
/*
 * Combine repeated rounds of the synthetic matrix into per-condition statistics
 * and round-paired comparisons against reference policies.
 *
 * Each ROUND directory is one execution of scripts/run.sh (or, with --metrics, of
 * scripts/run-suite.sh, whose rows carry free-form metrics.csv files). A round contributes
 * only its rows marked valid in run-index.tsv; other rows are counted in
 * status.csv. Pairing uses the same round, so both members of a pair ran in the
 * same session under the same guest conditions.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { MAX_ROWS = 256, MAX_ROUNDS = 64, MAX_METRICS = 256, FIELD = 128, LINE = 4096 };

enum metric {
	BACKGROUND_CHUNKS, REQUESTS, ON_TIME, LATE, DROPPED, PENDING, COMPLETED_FRACTION,
	P50_MS, P95_MS, P99_MS, PREEMPT_REQUESTS, WAKE_PREEMPTIONS, WAKE_KICKS_RETAINED,
	BOOST_EPISODES, CHANGED_CANDIDATES, BOOST_SERVICE_MS, FAIR_SERVICE_MS,
	DEADLINE_KICKS, UNACCOUNTED_GAPS,
	/* Database rounds: one summarize-database row per profile and policy. */
	TPS, DB_P95_MS, IGNORED_ERRORS, CLIENT_CPU_PCT, FIBO_CPU_PCT, FIBO_CHUNKS_PER_S,
	METRICS,
};

/* Fixed names for run.sh and database rounds; --metrics mode discovers its own. */
static const char *metric_names[MAX_METRICS] = {
	"background_chunks", "requests", "on_time", "late", "dropped", "pending",
	"completed_fraction", "p50_ms", "p95_ms", "p99_ms", "preempt_requests",
	"wake_preemptions", "wake_kicks_retained", "boost_episodes", "changed_candidates",
	"boost_service_ms", "fair_service_ms", "deadline_kicks", "unaccounted_gaps",
	"tps", "db_p95_ms", "ignored_errors", "client_cpu_pct", "fibo_cpu_pct",
	"fibo_chunks_per_s",
};

static size_t metric_count = METRICS;

/* Lower is better for these; relative change is reported as a reduction. */
static bool lower_is_better[MAX_METRICS] = {
	[LATE] = true, [DROPPED] = true, [PENDING] = true,
	[P50_MS] = true, [P95_MS] = true, [P99_MS] = true,
	[DB_P95_MS] = true, [IGNORED_ERRORS] = true,
};

struct row {
	char id[FIELD], scenario[FIELD], policy[FIELD], workload[FIELD];
	unsigned long long budget_ns, period_ns;
	unsigned int valid, failed, invalid, missing;
	double value[MAX_ROUNDS][MAX_METRICS];
	bool present[MAX_ROUNDS];
};

static struct row rows[MAX_ROWS];
static size_t row_count, round_count;
static const char *round_dirs[MAX_ROUNDS];
static uint64_t rng_state = UINT64_C(0x5eed5eed5eed5eed);
static unsigned int resamples = 2000;
static bool database_rounds, metric_rounds;

static void die(const char *what, const char *detail)
{
	fprintf(stderr, "aggregate: %s%s%s\n", what, detail ? ": " : "", detail ? detail : "");
	exit(EXIT_FAILURE);
}

static FILE *open_in(const char *dir, const char *a, const char *b, bool required)
{
	char path[LINE];
	int length = snprintf(path, sizeof(path), "%s/%s%s%s", dir, a, b ? "/" : "", b ? b : "");
	FILE *file;

	if (length < 0 || (size_t)length >= sizeof(path))
		die("path too long", dir);
	file = fopen(path, "r");
	if (!file && required)
		die("cannot open", path);
	return file;
}

static void copy_field(char *dest, const char *src)
{
	if (strlen(src) >= FIELD)
		die("field too long", src);
	strcpy(dest, src);
}

/* Split on a delimiter in place, keeping empty fields. */
static size_t split(char *line, char delimiter, char **fields, size_t limit)
{
	size_t count = 0;

	line[strcspn(line, "\r\n")] = 0;
	while (count < limit) {
		char *next = strchr(line, delimiter);

		fields[count++] = line;
		if (!next)
			break;
		*next = 0;
		line = next + 1;
	}
	return count;
}

static double parse_double(const char *text)
{
	char *end;
	double value;

	if (!*text)
		return NAN;
	errno = 0;
	value = strtod(text, &end);
	if (errno || *end)
		die("invalid number", text);
	return value;
}

static struct row *find_row(const char *id)
{
	for (size_t i = 0; i < row_count; i++)
		if (!strcmp(rows[i].id, id))
			return &rows[i];
	if (row_count == MAX_ROWS)
		die("too many matrix rows", id);
	struct row *row = &rows[row_count++];

	copy_field(row->id, id);
	return row;
}

static void read_config(const char *round, struct row *row)
{
	char line[LINE], *f[16];
	FILE *file = open_in(round, row->id, "config.tsv", true);
	size_t n;

	if (!fgets(line, sizeof(line), file))
		die("empty config", row->id);
	fclose(file);
	n = split(line, '\t', f, 16);
	if (n != 10 && n != 13)
		die("unexpected config columns", row->id);
	/* The workload is everything that defines offered work, not the policy. */
	snprintf(row->workload, sizeof(row->workload), "%s/h%s/i%s/s%s", f[1],
		 n == 13 ? f[10] : "0", n == 13 ? f[11] : "0", n == 13 ? f[12] : "0");
	row->period_ns = strtoull(f[5], NULL, 10);
	row->budget_ns = strtoull(f[6], NULL, 10);
}

static void read_summary(const char *round, struct row *row, double *value)
{
	char line[LINE], *f[16];
	FILE *file = open_in(round, row->id, "summary.csv", true);
	size_t n;

	if (!fgets(line, sizeof(line), file) || !fgets(line, sizeof(line), file))
		die("incomplete summary", row->id);
	fclose(file);
	n = split(line, ',', f, 16);
	if (n != 10 && n != 13)
		die("unexpected summary columns", row->id);
	value[BACKGROUND_CHUNKS] = parse_double(f[1]);
	value[REQUESTS] = parse_double(f[4]);
	value[ON_TIME] = parse_double(f[5]);
	value[LATE] = parse_double(f[6]);
	value[DROPPED] = parse_double(f[7]);
	value[PENDING] = parse_double(f[8]);
	/* Older summaries lack p50, p99 and completion fraction. */
	if (value[REQUESTS] > 0) {
		value[P95_MS] = parse_double(f[9]) / 1e6;
		if (n == 13) {
			value[P50_MS] = parse_double(f[10]) / 1e6;
			value[P99_MS] = parse_double(f[11]) / 1e6;
			value[COMPLETED_FRACTION] = parse_double(f[12]);
		}
	}
}

static double counter(const char *line, const char *key)
{
	char pattern[FIELD];
	const char *at;

	snprintf(pattern, sizeof(pattern), " %s=", key);
	at = strstr(line, pattern);
	return at ? strtod(at + strlen(pattern), NULL) : NAN;
}

/* The loader's final line is complete; older logs only have periodic samples. */
static void read_loader(const char *round, struct row *row, double *value)
{
	char line[LINE], last[LINE + 1] = "";
	FILE *file = open_in(round, row->id, "loader.log", false);

	if (!file)
		return;
	while (fgets(line, sizeof(line), file)) {
		if (!strncmp(line, "final ", 6) || !strncmp(line, "running=", 8)) {
			/* Prefix a space so every key, including the first, matches " key=". */
			last[0] = ' ';
			strcpy(last + 1, line[0] == 'f' ? line + 6 : line);
		}
	}
	fclose(file);
	if (!last[0])
		return;
	value[PREEMPT_REQUESTS] = counter(last, "preempt_requests");
	value[WAKE_PREEMPTIONS] = counter(last, "wake_preemptions");
	value[WAKE_KICKS_RETAINED] = counter(last, "wake_kicks_retained");
	value[BOOST_EPISODES] = counter(last, "boost_episodes");
	value[CHANGED_CANDIDATES] = counter(last, "changed_candidates");
	value[BOOST_SERVICE_MS] = counter(last, "boost_service_ns") / 1e6;
	value[FAIR_SERVICE_MS] = counter(last, "fair_service_ns") / 1e6;
	value[DEADLINE_KICKS] = counter(last, "deadline_kicks");
	value[UNACCOUNTED_GAPS] = counter(last, "unaccounted_gaps");
}

/*
 * A name is lower-is-better when it measures time, loss or interference: latency and
 * duration suffixes, drops, misses, slowdown, waits, guard events and gaps.
 */
static bool name_lower_is_better(const char *name)
{
	static const char *const marks[] = {
		"_ms", "_ns", "dropped", "pending", "late", "miss", "slowdown", "wait",
		"gaps", "guard", "nivcsw", "yields", "spin", "blocks", "convergence",
	};

	for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++)
		if (strstr(name, marks[i]))
			return true;
	return false;
}

static int metric_index(const char *name)
{
	char *copy;

	for (size_t m = 0; m < metric_count; m++)
		if (!strcmp(metric_names[m], name))
			return (int)m;
	if (metric_count == MAX_METRICS)
		die("too many metric names", name);
	copy = strdup(name);
	if (!copy)
		die("out of memory", NULL);
	metric_names[metric_count] = copy;
	lower_is_better[metric_count] = name_lower_is_better(name);
	return (int)metric_count++;
}

/* run-suite.sh config.tsv: id, preset, policy, policy args, workload args, horizon, corun. */
static void read_suite_config(const char *round, struct row *row)
{
	char line[LINE], *f[8];
	FILE *file = open_in(round, row->id, "config.tsv", true);

	if (!fgets(line, sizeof(line), file))
		die("empty config", row->id);
	fclose(file);
	if (split(line, '\t', f, 8) != 7)
		die("unexpected suite config columns", row->id);
	snprintf(row->workload, sizeof(row->workload), "%s|%s|h%s|%s", f[1], f[4], f[5], f[6]);
}

static void read_metrics(const char *round, struct row *row, double *value)
{
	char line[LINE], *f[4];
	FILE *file = open_in(round, row->id, "metrics.csv", true);

	if (!fgets(line, sizeof(line), file) || strncmp(line, "metric,value", 12))
		die("metrics.csv lacks its header", row->id);
	while (fgets(line, sizeof(line), file)) {
		if (split(line, ',', f, 4) != 2)
			die("malformed metrics.csv", row->id);
		value[metric_index(f[0])] = parse_double(f[1]);
	}
	fclose(file);
}

static void read_round(size_t r)
{
	const char *round = round_dirs[r];
	char line[LINE], *f[8];
	FILE *file = open_in(round, "run-index.tsv", NULL, true);

	if (!fgets(line, sizeof(line), file))
		die("empty run index", round);
	while (fgets(line, sizeof(line), file)) {
		struct row *row;

		if (split(line, '\t', f, 8) != 7)
			die("malformed run index", round);
		row = find_row(f[0]);
		if (!row->scenario[0]) {
			copy_field(row->scenario, f[1]);
			copy_field(row->policy, f[2]);
		} else if (strcmp(row->scenario, f[1]) || strcmp(row->policy, f[2])) {
			die("row identity differs between rounds", f[0]);
		}
		if (strcmp(f[3], "valid")) {
			if (!strcmp(f[3], "failed"))
				row->failed++;
			else
				row->invalid++;
			continue;
		}
		for (int m = 0; m < MAX_METRICS; m++)
			row->value[r][m] = NAN;
		if (metric_rounds) {
			read_suite_config(round, row);
			read_metrics(round, row, row->value[r]);
		} else {
			read_config(round, row);
			read_summary(round, row, row->value[r]);
			read_loader(round, row, row->value[r]);
		}
		row->present[r] = true;
		row->valid++;
	}
	fclose(file);
}

/* A database round is a run-database.sh directory with its summary.csv. */
static void read_database_round(size_t r)
{
	const char *round = round_dirs[r];
	char line[LINE], *f[16];
	FILE *file = open_in(round, "summary.csv", NULL, true);

	if (!fgets(line, sizeof(line), file))
		die("empty database summary", round);
	while (fgets(line, sizeof(line), file)) {
		char id[2 * FIELD];
		struct row *row;

		if (split(line, ',', f, 16) != 11)
			die("malformed database summary", round);
		snprintf(id, sizeof(id), "%s-%s", f[0], f[1]);
		row = find_row(id);
		if (!row->scenario[0]) {
			copy_field(row->scenario, f[0]);
			copy_field(row->policy, f[1]);
			copy_field(row->workload, f[0]);
		}
		if (row->present[r])
			die("duplicate database row in round", id);
		for (int m = 0; m < MAX_METRICS; m++)
			row->value[r][m] = NAN;
		row->value[r][TPS] = parse_double(f[4]);
		row->value[r][DB_P95_MS] = parse_double(f[5]);
		row->value[r][IGNORED_ERRORS] = parse_double(f[6]);
		row->value[r][CLIENT_CPU_PCT] = parse_double(f[7]);
		row->value[r][FIBO_CPU_PCT] = parse_double(f[9]);
		row->value[r][FIBO_CHUNKS_PER_S] = parse_double(f[10]);
		row->present[r] = true;
		row->valid++;
	}
	fclose(file);
}

static uint64_t next_random(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return rng_state;
}

static int compare_double(const void *left, const void *right)
{
	double a = *(const double *)left, b = *(const double *)right;

	return (a > b) - (a < b);
}

static double median(double *values, size_t n)
{
	qsort(values, n, sizeof(*values), compare_double);
	return n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2;
}

/* Percentile bootstrap of the median over independent rounds. */
static void bootstrap(const double *values, size_t n, double *low, double *high)
{
	double *medians, sample[MAX_ROUNDS];

	*low = *high = NAN;
	if (n < 3)
		return;
	medians = malloc(resamples * sizeof(*medians));
	if (!medians)
		die("out of memory", NULL);
	for (unsigned int b = 0; b < resamples; b++) {
		for (size_t i = 0; i < n; i++)
			sample[i] = values[next_random() % n];
		medians[b] = median(sample, n);
	}
	qsort(medians, resamples, sizeof(*medians), compare_double);
	*low = medians[(size_t)(0.025 * (resamples - 1))];
	*high = medians[(size_t)(0.975 * (resamples - 1))];
	free(medians);
}

static void print_number(FILE *out, double value)
{
	if (isnan(value))
		fputc(',', out);
	else
		fprintf(out, ",%.6g", value);
}

/* ref is NULL for summary.csv; paired.csv names both its policy and its row. */
static void write_stats(FILE *out, const struct row *row, const char *label,
			const struct row *ref, int metric, double *values, size_t n)
{
	double copy[MAX_ROUNDS], low, high, mid, lo, hi;

	memcpy(copy, values, n * sizeof(*values));
	mid = median(copy, n);
	lo = copy[0];
	hi = copy[n - 1];
	bootstrap(values, n, &low, &high);
	fprintf(out, "%s,%s,%s,%s,%s,%llu,%llu,", row->id, row->workload,
		row->scenario, row->policy, label, row->budget_ns, row->period_ns);
	if (ref)
		fprintf(out, "%s,%s,", ref->policy, ref->id);
	fprintf(out, "%s,%zu", metric_names[metric], n);
	print_number(out, mid);
	print_number(out, lo);
	print_number(out, hi);
	print_number(out, low);
	print_number(out, high);
	fputc('\n', out);
}

static FILE *create(const char *dir, const char *name)
{
	char path[LINE];
	FILE *file;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	file = fopen(path, "wx");
	if (!file)
		die("cannot create", path);
	return file;
}

static void write_outputs(const char *dir, const char *const *references, size_t reference_count)
{
	FILE *status = create(dir, "status.csv"), *summary = create(dir, "summary.csv");
	FILE *paired = create(dir, "paired.csv"), *runs = create(dir, "runs.csv");

	fputs("row_id,scenario,policy,valid,failed,invalid,missing,rounds\n", status);
	fputs("row_id,workload,scenario,policy,statistic,budget_ns,period_ns,metric,n,median,min,max,ci95_low,ci95_high\n",
	      summary);
	fputs("row_id,workload,scenario,policy,statistic,budget_ns,period_ns,reference_policy,reference_row,metric,n,median,min,max,ci95_low,ci95_high\n",
	      paired);
	fputs("round,row_id,workload,scenario,policy,budget_ns,period_ns", runs);
	for (int m = 0; m < (int)metric_count; m++)
		fprintf(runs, ",%s", metric_names[m]);
	fputc('\n', runs);

	for (size_t i = 0; i < row_count; i++) {
		struct row *row = &rows[i];

		fprintf(status, "%s,%s,%s,%u,%u,%u,%u,%zu\n", row->id, row->scenario, row->policy,
			row->valid, row->failed, row->invalid, row->missing, round_count);
		for (size_t r = 0; r < round_count; r++) {
			if (!row->present[r])
				continue;
			fprintf(runs, "%zu,%s,%s,%s,%s,%llu,%llu", r + 1, row->id, row->workload,
				row->scenario, row->policy, row->budget_ns, row->period_ns);
			for (int m = 0; m < (int)metric_count; m++)
				print_number(runs, row->value[r][m]);
			fputc('\n', runs);
		}
		for (int m = 0; m < (int)metric_count; m++) {
			double values[MAX_ROUNDS];
			size_t n = 0;

			for (size_t r = 0; r < round_count; r++)
				if (row->present[r] && !isnan(row->value[r][m]))
					values[n++] = row->value[r][m];
			if (n)
				write_stats(summary, row, "value", NULL, m, values, n);
		}
		/* Pair with every reference row of the same workload, round by round. */
		for (size_t k = 0; k < reference_count; k++) {
			for (size_t j = 0; j < row_count; j++) {
				struct row *ref = &rows[j];

				if (ref == row || strcmp(ref->policy, references[k]) ||
				    strcmp(ref->workload, row->workload))
					continue;
				for (int m = 0; m < (int)metric_count; m++) {
					double difference[MAX_ROUNDS], relative[MAX_ROUNDS];
					size_t n = 0, nr = 0;

					for (size_t r = 0; r < round_count; r++) {
						double a, b;

						if (!row->present[r] || !ref->present[r])
							continue;
						a = row->value[r][m];
						b = ref->value[r][m];
						if (isnan(a) || isnan(b))
							continue;
						difference[n++] = a - b;
						/* Zero references are reported only as differences. */
						if (b != 0)
							relative[nr++] = lower_is_better[m] ? 1 - a / b : a / b - 1;
					}
					if (n)
						write_stats(paired, row, "difference", ref, m,
							    difference, n);
					if (nr)
						write_stats(paired, row, lower_is_better[m] ?
							    "reduction" : "relative_change",
							    ref, m, relative, nr);
				}
			}
		}
	}
	if (fclose(status) || fclose(summary) || fclose(paired) || fclose(runs))
		die("write failed", dir);
}

static void usage(FILE *stream)
{
	fputs("Usage: aggregate [--database | --metrics] [--reference POLICY]... [--seed N]\n"
	      "                 [--resamples N]\n"
	      "                 [--include-invalid-sessions] NEW_OUTPUT_DIR ROUND_DIR...\n"
	      "Each ROUND_DIR is one scripts/run.sh result directory, or with --database one\n"
	      "run-database.sh directory holding summary.csv, or with --metrics one\n"
	      "run-suite.sh directory whose rows hold metrics.csv. Writes status.csv,\n"
	      "runs.csv, summary.csv and paired.csv to a new directory. The default\n"
	      "references are linux and fair-only. A round whose parent directory holds a\n"
	      "session.verdict other than 'valid' is refused unless explicitly included.\n",
	      stream);
}

static bool session_valid(const char *round)
{
	char path[LINE], verdict[32] = "";
	const char *slash = strrchr(round, '/');
	FILE *file;

	if (!slash)
		snprintf(path, sizeof(path), "../session.verdict");
	else
		snprintf(path, sizeof(path), "%.*s/session.verdict", (int)(slash - round), round);
	file = fopen(path, "r");
	if (!file)
		return true;
	if (!fgets(verdict, sizeof(verdict), file))
		verdict[0] = 0;
	fclose(file);
	verdict[strcspn(verdict, "\n")] = 0;
	return !strcmp(verdict, "valid");
}

int main(int argc, char **argv)
{
	const char *references[8];
	size_t reference_count = 0;
	bool include_invalid = false;
	int arg = 1;

	if (argc == 2 && !strcmp(argv[1], "--help")) {
		usage(stdout);
		return EXIT_SUCCESS;
	}
	for (; arg < argc && !strncmp(argv[arg], "--", 2); arg++) {
		if (!strcmp(argv[arg], "--include-invalid-sessions")) {
			include_invalid = true;
		} else if (!strcmp(argv[arg], "--database")) {
			database_rounds = true;
		} else if (!strcmp(argv[arg], "--metrics")) {
			metric_rounds = true;
			metric_count = 0;
		} else if (arg + 1 < argc && !strcmp(argv[arg], "--reference") && reference_count < 8) {
			references[reference_count++] = argv[++arg];
		} else if (arg + 1 < argc && !strcmp(argv[arg], "--seed")) {
			rng_state = strtoull(argv[++arg], NULL, 10) | 1;
		} else if (arg + 1 < argc && !strcmp(argv[arg], "--resamples")) {
			resamples = (unsigned int)strtoul(argv[++arg], NULL, 10);
			if (resamples < 100 || resamples > 100000)
				die("resamples must be 100 to 100000", NULL);
		} else {
			usage(stderr);
			return EXIT_FAILURE;
		}
	}
	if (argc - arg < 2 || argc - arg - 1 > MAX_ROUNDS || (database_rounds && metric_rounds)) {
		usage(stderr);
		return EXIT_FAILURE;
	}
	if (!reference_count) {
		references[reference_count++] = "linux";
		references[reference_count++] = "fair-only";
	}
	for (int i = arg + 1; i < argc; i++) {
		if (!include_invalid && !session_valid(argv[i]))
			die("round belongs to an invalid session", argv[i]);
		round_dirs[round_count++] = argv[i];
	}
	for (size_t r = 0; r < round_count; r++) {
		if (database_rounds)
			read_database_round(r);
		else
			read_round(r);
	}
	/* A row absent from a round's index or summary is counted, not ignored. */
	for (size_t i = 0; i < row_count; i++)
		rows[i].missing = (unsigned int)round_count - rows[i].valid - rows[i].failed -
				  rows[i].invalid;
	/* Create the output only after every input parsed, and never reuse one. */
	if (mkdir(argv[arg], 0777))
		die("output directory must be new", argv[arg]);
	write_outputs(argv[arg], references, reference_count);
	fprintf(stderr, "aggregate: %zu rows from %zu rounds, seed and %u resamples fixed\n",
		row_count, round_count, resamples);
	return EXIT_SUCCESS;
}
