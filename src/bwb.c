// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <scx/common.h>
#include "bwb_trace.h"
#include "bwb.skel.h"

static volatile sig_atomic_t stopping;

struct trace_output {
	FILE *file;
	uint64_t written, omitted;
};

static int trace_sample(void *context, void *data, size_t size)
{
	struct trace_output *output = context;

	if (size != sizeof(struct bwb_trace_event))
		return -EINVAL;
	if (output->written >= BWB_TRACE_LIMIT) {
		output->omitted++;
		return 0;
	}
	if (fwrite(data, size, 1, output->file) != 1)
		return -EIO;
	output->written++;
	return 0;
}

#define LOAD(field) ((uint64_t)__atomic_load_n(&skel->bss->field, __ATOMIC_RELAXED))

/* One line per sample. The "final" line after detach is the run's complete record. */
static void print_counters(struct bwb *skel, const char *prefix)
{
	printf("%srunning=%" PRIu64 " fair_service_ns=%" PRIu64
	       " retained=%" PRIu64 " failed_moves=%" PRIu64
	       " boost_service_ns=%" PRIu64 " boost_episodes=%" PRIu64
	       " preempt_requests=%" PRIu64 " credit_ns=%" PRId64
	       " interrupted_slices=%" PRIu64 " changed_candidates=%" PRIu64
	       " deadline_kicks=%" PRIu64 " wake_preemptions=%" PRIu64
	       " wake_kicks_retained=%" PRIu64 " unaccounted_gaps=%" PRIu64
	       " unaccounted_ns=%" PRIu64 " residual_charges=%" PRIu64
	       " residual_ns=%" PRIu64 "\n",
	       prefix, LOAD(run_callbacks), LOAD(fair_service_ns), LOAD(retained_decisions),
	       LOAD(failed_moves), LOAD(boost_service_ns), LOAD(boost_episodes),
	       LOAD(preempt_requests),
	       (int64_t)__atomic_load_n(&skel->bss->budget.credit_ns, __ATOMIC_RELAXED),
	       LOAD(interrupted_slices), LOAD(changed_candidates), LOAD(deadline_kicks),
	       LOAD(wake_preemptions), LOAD(wake_kicks_retained), LOAD(unaccounted_gaps),
	       LOAD(unaccounted_ns), LOAD(residual_charges), LOAD(residual_ns));
	fflush(stdout);
}

static void stop(int signal_number)
{
	(void)signal_number;
	stopping = 1;
}

static void usage(FILE *stream)
{
	fputs("Usage: bwb --cpu ID [--slice-ns N] [--mode fair-only|fair-wake|bounded|bounded-override|uncapped]\n"
	      "Bounded modes require --period-ns N --budget-ns N --grant-floor-ns N.\n"
	      "Require 0 < budget < period and 0 < grant floor <= min(slice, budget).\n"
	      "The default mode is fair-only and the default slice is 4000000 ns.\n"
	      "--trace FILE captures a bounded correctness trace in a new file.\n"
	      "Only explicitly enrolled nice-0 tasks on the target CPU are supported.\n", stream);
}

static bool parse_number(const char *arg, uint64_t limit, uint64_t *value)
{
	char *end;
	unsigned long long number;

	if (*arg < '0' || *arg > '9')
		return false;
	errno = 0;
	number = strtoull(arg, &end, 10);
	if (errno || *end || number > limit)
		return false;
	*value = (uint64_t)number;
	return true;
}

int main(int argc, char **argv)
{
	static const struct option options[] = {
		{ "cpu", required_argument, NULL, 'c' },
		{ "slice-ns", required_argument, NULL, 's' },
		{ "mode", required_argument, NULL, 'm' },
		{ "period-ns", required_argument, NULL, 'p' },
		{ "budget-ns", required_argument, NULL, 'b' },
		{ "grant-floor-ns", required_argument, NULL, 'g' },
		{ "trace", required_argument, NULL, 't' },
		{ "help", no_argument, NULL, 'h' },
		{ 0 },
	};
	struct sigaction action = { .sa_handler = stop };
	struct bwb *skel;
	struct bpf_link *link;
	struct ring_buffer *ring = NULL;
	struct trace_output output = {0};
	const char *trace_path = NULL;
	time_t next_sample = 0;
	cpu_set_t allowed;
	size_t control_cpu;
	uint64_t cpu = CPU_SETSIZE, slice = 4000000;
	uint64_t period = 0, budget = 0, grant_floor = 0;
	enum bwb_mode mode = BWB_FAIR_ONLY;
	const char *mode_name = "fair-only";
	int opt, status = EXIT_FAILURE;

	while ((opt = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (opt) {
		case 'c':
			if (!parse_number(optarg, CPU_SETSIZE - 1, &cpu))
				goto invalid;
			break;
		case 's':
			if (!parse_number(optarg, 1000000000, &slice) || !slice)
				goto invalid;
			break;
		case 'm':
			mode_name = optarg;
			if (!strcmp(optarg, "fair-only"))
				mode = BWB_FAIR_ONLY;
			else if (!strcmp(optarg, "bounded"))
				mode = BWB_BOUNDED;
			else if (!strcmp(optarg, "bounded-override"))
				mode = BWB_BOUNDED_OVERRIDE;
			else if (!strcmp(optarg, "uncapped"))
				mode = BWB_UNCAPPED;
			else if (!strcmp(optarg, "fair-wake"))
				mode = BWB_FAIR_WAKE;
			else
				goto invalid;
			break;
		case 'p':
			if (!parse_number(optarg, INT64_MAX, &period) || !period)
				goto invalid;
			break;
		case 'b':
			if (!parse_number(optarg, INT64_MAX, &budget) || !budget)
				goto invalid;
			break;
		case 'g':
			if (!parse_number(optarg, INT64_MAX, &grant_floor) || !grant_floor)
				goto invalid;
			break;
		case 't':
			trace_path = optarg;
			break;
		case 'h':
			usage(stdout);
			return EXIT_SUCCESS;
		default:
			goto invalid;
		}
	}
	if (optind != argc || cpu >= CPU_SETSIZE)
		goto invalid;
	if (bwb_is_bounded(mode)) {
		if (!budget || budget >= period || !grant_floor ||
		    grant_floor > budget || grant_floor > slice)
			goto invalid;
	} else if (period || budget || grant_floor) {
		goto invalid;
	}
	if (sched_getaffinity(0, sizeof(allowed), &allowed) < 0) {
		perror("sched_getaffinity");
		return EXIT_FAILURE;
	}
	if (!CPU_ISSET((size_t)cpu, &allowed)) {
		fputs("Target CPU is outside the loader's allowed mask.\n", stderr);
		return EXIT_FAILURE;
	}
	for (control_cpu = 0; control_cpu < CPU_SETSIZE; control_cpu++)
		if (control_cpu != cpu && CPU_ISSET(control_cpu, &allowed))
			break;
	if (control_cpu < CPU_SETSIZE) {
		cpu_set_t control_mask;

		CPU_ZERO(&control_mask);
		CPU_SET(control_cpu, &control_mask);
		if (sched_setaffinity(0, sizeof(control_mask), &control_mask)) {
			perror("pin scheduler controller");
			return EXIT_FAILURE;
		}
	}

	if (sigemptyset(&action.sa_mask) || sigaction(SIGINT, &action, NULL) ||
	    sigaction(SIGTERM, &action, NULL)) {
		perror("signal setup");
		return EXIT_FAILURE;
	}
	/* The pinned helper assigns its signed hotplug sequence to a u64. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
	skel = SCX_OPS_OPEN(bwb_ops, bwb);
#pragma GCC diagnostic pop
	skel->rodata->target_cpu = (int)cpu;
	skel->rodata->slice_ns = slice;
	skel->rodata->mode = (unsigned int)mode;
	skel->rodata->period_ns = period;
	skel->rodata->budget_ns = budget;
	skel->rodata->grant_floor_ns = grant_floor;
	skel->rodata->trace_enabled = trace_path != NULL;
	/* On a shared CPU, an event must not wake the reader and preempt its producer. */
	skel->rodata->trace_submit_flags = control_cpu == CPU_SETSIZE ? BPF_RB_NO_WAKEUP : 0;
	if (bwb__load(skel)) {
		fputs("Could not load BPF scheduler. See verifier output above.\n", stderr);
		goto cleanup;
	}
	if (trace_path) {
		struct bwb_trace_header header = {
			BWB_TRACE_MAGIC, BWB_TRACE_VERSION, (u64)mode, cpu,
			slice, period, budget, grant_floor,
		};

		output.file = fopen(trace_path, "wbx");
		if (!output.file || fwrite(&header, sizeof(header), 1, output.file) != 1) {
			perror("create trace");
			goto cleanup;
		}
		ring = ring_buffer__new(bpf_map__fd(skel->maps.trace_ring), trace_sample,
					&output, NULL);
		if (!ring) {
			perror("create trace reader");
			goto cleanup;
		}
	}
	link = bpf_map__attach_struct_ops(skel->maps.bwb_ops);
	if (libbpf_get_error(link) || !link) {
		perror("attach BPF scheduler");
		goto cleanup;
	}

	printf("bwb attached mode=%s cpu=%" PRIu64 " slice_ns=%" PRIu64
	       " period_ns=%" PRIu64 " budget_ns=%" PRIu64 " grant_floor_ns=%" PRIu64
	       " controller_cpu=%zu policy_revision=%d epoch_ns=%" PRIu64 "\n",
	       mode_name, cpu, slice, period, budget, grant_floor,
	       control_cpu < CPU_SETSIZE ? control_cpu : (size_t)cpu, BWB_POLICY_REVISION,
	       (uint64_t)__atomic_load_n(&skel->bss->budget.epoch_start_ns, __ATOMIC_RELAXED));
	fflush(stdout);
	while (!stopping && !__atomic_load_n(&skel->bss->exit_kind, __ATOMIC_ACQUIRE)) {
		time_t now = time(NULL);

		if (now >= next_sample) {
			next_sample = now + 1;
			print_counters(skel, "");
		}
		if (ring) {
			int result;

			if (control_cpu == CPU_SETSIZE) {
				const struct timespec interval = { .tv_nsec = 5000000 };

				nanosleep(&interval, NULL);
				result = ring_buffer__consume(ring);
			} else {
				result = ring_buffer__poll(ring, 20);
			}

			if (result < 0 && result != -EINTR) {
				fprintf(stderr, "read trace: %s\n", strerror(-result));
				break;
			}
		} else {
			sleep(1);
		}
	}
	if (stopping && !__atomic_load_n(&skel->bss->exit_kind, __ATOMIC_ACQUIRE))
		status = EXIT_SUCCESS;
	if (bpf_link__destroy(link)) {
		fputs("Could not cleanly close the scheduler link.\n", stderr);
		status = EXIT_FAILURE;
	}
	print_counters(skel, "final ");
	fprintf(stderr, "bwb exit kind=%d reason=%s\n",
		skel->bss->exit_kind, skel->bss->exit_reason);
	if (skel->bss->exit_message[0])
		fprintf(stderr, "bwb kernel message: %s\n", skel->bss->exit_message);
	if (ring) {
		struct bwb_trace_event footer = {
			.type = BWB_T_END,
			.flags = status == EXIT_SUCCESS,
			.credit_ns = skel->bss->budget.credit_ns,
		};
		int result = ring_buffer__consume(ring);

		footer.field[0] = skel->bss->trace_dropped;
		footer.field[1] = output.omitted;
		footer.field[2] = skel->bss->fair_service_ns;
		footer.field[3] = skel->bss->boost_service_ns;
		footer.field[4] = skel->bss->changed_candidates;
		footer.field[5] = skel->bss->interrupted_slices;
		footer.field[6] = skel->bss->failed_moves;
		footer.field[7] = skel->bss->boost_episodes;
		footer.field[8] = output.written;
		footer.field[9] = skel->bss->deadline_kicks;
		if (result < 0 || fwrite(&footer, sizeof(footer), 1, output.file) != 1 ||
		    footer.field[0] || footer.field[1])
			status = EXIT_FAILURE;
	}

cleanup:
	ring_buffer__free(ring);
	if (output.file && fclose(output.file))
		status = EXIT_FAILURE;
	bwb__destroy(skel);
	return status;

invalid:
	usage(stderr);
	return EXIT_FAILURE;
}
