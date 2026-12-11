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
#include "model_counters.h"
#include "cfs_policy.h"
#include "ule_policy.h"
#include "floor.skel.h"
#include "cfs.skel.h"
#include "ule.skel.h"

/* The sched_ext watchdog allows at most 30 s; the guard must act before it does. */
#define MAX_GUARD_MS 25000

static volatile sig_atomic_t stopping;

struct options {
	uint64_t cpu;
	uint64_t guard_ns;
	uint64_t online_cpus;
	const char *policy;
	const char *trace_path;
	bool group_by_cgroup;
	bool shared_cpu;	/* no other CPU for the loader: trace events must not wake it */
};

/* What the main loop needs from whichever port is attached. */
struct attached {
	struct bpf_link *link;
	struct model_counters *counters;
	int *exit_kind;
	char *exit_reason;
	char *exit_message;
};

#define BIND_COMMON(skel, a)						\
	do {								\
		(a)->counters = &(skel)->bss->counters;			\
		(a)->exit_kind = &(skel)->bss->exit_kind;		\
		(a)->exit_reason = (skel)->bss->exit_reason;		\
		(a)->exit_message = (skel)->bss->exit_message;		\
	} while (0)

static struct floor *floor_skel;
static struct cfs *cfs_skel;
static struct ule *ule_skel;
static FILE *trace_file;
static struct ring_buffer *trace_ring;

/* ULE interactivity samples become CSV rows. */
static int trace_sample(void *context, void *data, size_t size)
{
	const struct ule_trace_event *e = data;

	(void)context;
	if (size != sizeof(*e))
		return -EINVAL;
	fprintf(trace_file, "%" PRIu64 ",%d,%d,%d,%u,%u\n", e->time_ns, e->pid, e->score,
		e->priority, e->runtime, e->slptime);
	return 0;
}

/* The pinned helper assigns its signed hotplug sequence to a u64. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"

static bool attach_floor(const struct options *o, struct attached *a)
{
	floor_skel = SCX_OPS_OPEN(floor_ops, floor);
	floor_skel->rodata->target_cpu = (int)o->cpu;
	floor_skel->rodata->guard_ns = o->guard_ns;
	if (floor__load(floor_skel))
		return false;
	BIND_COMMON(floor_skel, a);
	a->link = bpf_map__attach_struct_ops(floor_skel->maps.floor_ops);
	return a->link && !libbpf_get_error(a->link);
}

static bool attach_cfs(const struct options *o, struct attached *a)
{
	cfs_skel = SCX_OPS_OPEN(cfs_ops, cfs);
	cfs_skel->rodata->target_cpu = (int)o->cpu;
	cfs_skel->rodata->guard_ns = o->guard_ns;
	cfs_skel->rodata->online_cpus = o->online_cpus;
	cfs_skel->rodata->group_by_cgroup = o->group_by_cgroup;
	if (cfs__load(cfs_skel))
		return false;
	BIND_COMMON(cfs_skel, a);
	a->link = bpf_map__attach_struct_ops(cfs_skel->maps.cfs_ops);
	return a->link && !libbpf_get_error(a->link);
}

static bool attach_ule(const struct options *o, struct attached *a)
{
	ule_skel = SCX_OPS_OPEN(ule_ops, ule);
	ule_skel->rodata->target_cpu = (int)o->cpu;
	ule_skel->rodata->guard_ns = o->guard_ns;
	ule_skel->rodata->trace_enabled = o->trace_path != NULL;
	ule_skel->rodata->trace_submit_flags = o->shared_cpu ? BPF_RB_NO_WAKEUP : 0;
	if (ule__load(ule_skel))
		return false;
	if (o->trace_path) {
		trace_file = fopen(o->trace_path, "wx");
		if (!trace_file || fputs("time_ns,pid,score,priority,runtime,slptime\n",
					 trace_file) < 0) {
			perror("create trace");
			return false;
		}
		trace_ring = ring_buffer__new(bpf_map__fd(ule_skel->maps.trace_ring),
					      trace_sample, NULL, NULL);
		if (!trace_ring)
			return false;
	}
	BIND_COMMON(ule_skel, a);
	a->link = bpf_map__attach_struct_ops(ule_skel->maps.ule_ops);
	return a->link && !libbpf_get_error(a->link);
}

#pragma GCC diagnostic pop

static void destroy_ports(void)
{
	floor__destroy(floor_skel);
	cfs__destroy(cfs_skel);
	ule__destroy(ule_skel);
}

#define LOAD(field) ((uint64_t)__atomic_load_n(&a->counters->field, __ATOMIC_RELAXED))

/* One line per sample. The "final" line after detach is the run's complete record. */
static void print_counters(const struct attached *a, const char *prefix)
{
	printf("%sdecisions=%" PRIu64 " retained=%" PRIu64 " preempt_kicks=%" PRIu64
	       " failed_moves=%" PRIu64 " service_ns=%" PRIu64 " unaccounted_gaps=%" PRIu64
	       " unaccounted_ns=%" PRIu64 " residual_charges=%" PRIu64 " residual_ns=%" PRIu64
	       " guard_events=%" PRIu64 " max_wait_ns=%" PRIu64
	       " interactive_picks=%" PRIu64 " batch_picks=%" PRIu64 "\n",
	       prefix, LOAD(decisions), LOAD(retained), LOAD(preempt_kicks), LOAD(failed_moves),
	       LOAD(service_ns), LOAD(unaccounted_gaps), LOAD(unaccounted_ns),
	       LOAD(residual_charges), LOAD(residual_ns), LOAD(guard_events), LOAD(max_wait_ns), LOAD(interactive_picks),
	       LOAD(batch_picks));
	fflush(stdout);
}

static void stop(int signal_number)
{
	(void)signal_number;
	stopping = 1;
}

static void usage(FILE *stream)
{
	fputs("Usage: sched-model --cpu ID --policy floor|cfs|ule [--group cgroup|none]\n"
	      "                   [--guard-ms N] [--trace FILE]\n"
	      "Attach a baseline sched_ext port for explicitly enrolled nice-0 tasks on CPU ID.\n"
	      "--group applies to cfs: fairness between cgroups first (default), or none.\n"
	      "--trace applies to ule: interactivity samples written to a new CSV file.\n"
	      "--guard-ms bounds how long a queued task may wait before one guard dispatch\n"
	      "(default 20000, at most 25000; 0 disables it).\n", stream);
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
	static const struct option long_options[] = {
		{ "cpu", required_argument, NULL, 'c' },
		{ "policy", required_argument, NULL, 'p' },
		{ "guard-ms", required_argument, NULL, 'g' },
		{ "group", required_argument, NULL, 'G' },
		{ "trace", required_argument, NULL, 't' },
		{ "help", no_argument, NULL, 'h' },
		{ 0 },
	};
	struct sigaction action = { .sa_handler = stop };
	struct options o = { .cpu = CPU_SETSIZE, .guard_ns = 20000 * UINT64_C(1000000),
			     .group_by_cgroup = true };
	const char *group = NULL;
	long online;
	struct attached a = {0};
	time_t next_sample = 0;
	cpu_set_t allowed;
	size_t control_cpu;
	uint64_t guard_ms;
	bool attached;
	int opt, status = EXIT_FAILURE;

	while ((opt = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		switch (opt) {
		case 'c':
			if (!parse_number(optarg, CPU_SETSIZE - 1, &o.cpu))
				goto invalid;
			break;
		case 'p':
			o.policy = optarg;
			break;
		case 'g':
			if (!parse_number(optarg, MAX_GUARD_MS, &guard_ms))
				goto invalid;
			o.guard_ns = guard_ms * UINT64_C(1000000);
			break;
		case 't':
			o.trace_path = optarg;
			break;
		case 'G':
			group = optarg;
			if (strcmp(group, "cgroup") && strcmp(group, "none"))
				goto invalid;
			o.group_by_cgroup = !strcmp(group, "cgroup");
			break;
		case 'h':
			usage(stdout);
			return EXIT_SUCCESS;
		default:
			goto invalid;
		}
	}
	if (optind != argc || o.cpu >= CPU_SETSIZE || !o.policy ||
	    (strcmp(o.policy, "floor") && strcmp(o.policy, "cfs") && strcmp(o.policy, "ule")) ||
	    (group && strcmp(o.policy, "cfs")) || (o.trace_path && strcmp(o.policy, "ule")))
		goto invalid;
	/* CFS scales its tunables by the CPUs online at boot, as the kernel does. */
	online = sysconf(_SC_NPROCESSORS_ONLN);
	if (online < 1) {
		perror("sysconf");
		return EXIT_FAILURE;
	}
	o.online_cpus = (uint64_t)online;
	if (sched_getaffinity(0, sizeof(allowed), &allowed) < 0) {
		perror("sched_getaffinity");
		return EXIT_FAILURE;
	}
	if (!CPU_ISSET((size_t)o.cpu, &allowed)) {
		fputs("Target CPU is outside the loader's allowed mask.\n", stderr);
		return EXIT_FAILURE;
	}
	for (control_cpu = 0; control_cpu < CPU_SETSIZE; control_cpu++)
		if (control_cpu != o.cpu && CPU_ISSET(control_cpu, &allowed))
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

	o.shared_cpu = control_cpu == CPU_SETSIZE;
	if (!strcmp(o.policy, "cfs"))
		attached = attach_cfs(&o, &a);
	else if (!strcmp(o.policy, "ule"))
		attached = attach_ule(&o, &a);
	else
		attached = attach_floor(&o, &a);
	if (!attached) {
		fputs("Could not load or attach the BPF scheduler. See verifier output above.\n",
		      stderr);
		goto cleanup;
	}
	printf("model attached policy=%s cpu=%" PRIu64 " guard_ns=%" PRIu64
	       " controller_cpu=%zu", o.policy, o.cpu, o.guard_ns,
	       control_cpu < CPU_SETSIZE ? control_cpu : (size_t)o.cpu);
	if (!strcmp(o.policy, "cfs")) {
		struct cfs_tunables t = cfs_tunables(o.online_cpus);

		printf(" group=%s online_cpus=%" PRIu64 " latency_ns=%" PRIu64
		       " min_granularity_ns=%" PRIu64 " wakeup_granularity_ns=%" PRIu64,
		       o.group_by_cgroup ? "cgroup" : "none", o.online_cpus, t.latency_ns,
		       t.min_granularity_ns, t.wakeup_granularity_ns);
	}
	putchar('\n');
	fflush(stdout);
	while (!stopping && !__atomic_load_n(a.exit_kind, __ATOMIC_ACQUIRE)) {
		time_t now = time(NULL);

		if (now >= next_sample) {
			next_sample = now + 1;
			print_counters(&a, "");
		}
		if (trace_ring) {
			/* Drain on a timer: polling would wake the loader on every sample. */
			const struct timespec interval = { .tv_nsec = 100000000 };
			int result;

			nanosleep(&interval, NULL);
			result = ring_buffer__consume(trace_ring);
			if (result < 0 && result != -EINTR) {
				fprintf(stderr, "read trace: %s\n", strerror(-result));
				break;
			}
		} else {
			sleep(1);
		}
	}
	if (stopping && !__atomic_load_n(a.exit_kind, __ATOMIC_ACQUIRE))
		status = EXIT_SUCCESS;
	if (bpf_link__destroy(a.link)) {
		fputs("Could not cleanly close the scheduler link.\n", stderr);
		status = EXIT_FAILURE;
	}
	if (trace_ring && ring_buffer__consume(trace_ring) < 0)
		status = EXIT_FAILURE;
	print_counters(&a, "final ");
	fprintf(stderr, "model exit kind=%d reason=%s\n", *a.exit_kind, a.exit_reason);
	if (a.exit_message[0])
		fprintf(stderr, "model kernel message: %s\n", a.exit_message);

cleanup:
	ring_buffer__free(trace_ring);
	if (trace_file && fclose(trace_file))
		status = EXIT_FAILURE;
	destroy_ports();
	return status;

invalid:
	usage(stderr);
	return EXIT_FAILURE;
}
