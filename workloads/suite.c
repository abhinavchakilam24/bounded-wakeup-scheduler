// SPDX-License-Identifier: GPL-2.0
/*
 * Workload families work0-work13 (docs/workload-suite.md). A preset is a frozen set of
 * worker groups; options override only declared parameters. Arrival times and request
 * sizes are generated from the seed before the start barrier, so every policy receives
 * identical offered work. Group 0 is the family's measured group, group 1 the
 * background (hogs), group 2 any extra sleepers.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fibo.h"
#include "harness.h"
#include "suite_math.h"

enum { MAX_WORKERS = 128, MAX_TOTAL_SAMPLES = 1000000, MAX_PENDING = 128,
       RESERVOIR = 65536, COUNTERS = 3 };
#define BUCKET_NS (10 * MS)
#define MAX_HORIZON (120 * SECOND)
#define CHUNK_STEPS 120000U	/* one background chunk, as in synthetic.c */
#define WAIT_POLL_NS (100 * MS)	/* blocked kinds recheck the stop flag this often */
#define ODIRECT_BYTES (64U << 20)

enum kind {
	HOG, PERIODIC, THINK, RPC, CYCLE, MICROSLEEP, BURST, CHURN, MUTEX, CHAIN, BARRIER,
	YIELDLOCK, PIPE_SEND, PIPE_RECV, PAIR_CLIENT, PAIR_SERVER, FORKSTORM, ODIRECT, KINDS,
};

static const char *const kind_names[KINDS] = {
	"hog", "periodic", "think", "rpc", "cycle", "microsleep", "burst", "churn", "mutex",
	"chain", "barrier", "yieldlock", "pipe-send", "pipe-recv", "pair-client",
	"pair-server", "forkstorm", "odirect",
};

/* Names of the per-kind counters printed in the counter table; NULL is unused. */
static const char *const counter_names[KINDS][COUNTERS] = {
	[MICROSLEEP] = { "sleeps" },
	[BURST] = { "bursts" },
	[CHURN] = { "threads", "child_service_ns" },
	[MUTEX] = { "acquisitions", "lock_wait_ns", "lock_hold_ns" },
	[CHAIN] = { "hops" },
	[BARRIER] = { "iterations", "spin_ns", "blocks" },
	[YIELDLOCK] = { "acquisitions", "yields" },
	[PIPE_SEND] = { "messages" },
	[PAIR_SERVER] = { "requests" },
	[FORKSTORM] = { "forks" },
	[ODIRECT] = { "reads" },
};

enum outcome { DONE, LATE, DROPPED, PENDING };

struct request {
	uint64_t release, first, finish;
	uint32_t cpu_ns, size_steps;
	uint8_t cls, outcome;
};

struct worker {
	pthread_t thread;
	unsigned int index, group, kind, steps, limit, peer;
	uint64_t interval_ns;	/* period, think time, phase or off time, by kind */
	uint64_t deadline_ns;	/* relative deadline; 0 when the kind has none */
	pid_t tid;
	int policy, cpu, allowed_cpus, nice;
	long nvcsw, nivcsw, nvcsw_mark, nivcsw_mark;
	uint64_t completed, service_ns, checksum, cpu_mark, window_cpu, rng;
	uint64_t operations;	/* items offered to the reservoir */
	uint64_t counter[COUNTERS];
	struct request *requests;
	size_t n, capacity;
	bool reservoir;
	bool warm;		/* the measured window has opened for this worker */
	uint32_t *buckets;
};

struct options {
	const char *preset, *dist, *file;
	uint64_t horizon_ns, warmup_ns, interval_ns, seed;
	double ns_per_step;
	unsigned int count, hogs, load_pct, cs_us, spin_us, phase_ms, ratio;
};

static struct worker workers[MAX_WORKERS];
static unsigned int worker_count, bucket_count;
/* The creating thread's history before and between thread creations (ULE inherits it). */
static uint64_t creator_sleep_ns;
static unsigned int creator_spin_steps;
/*
 * Workers start at start and run unmeasured until measure, so that every metric comes
 * from warm execution (decision D14); the measured window is [measure, end).
 */
static uint64_t start, measure, end, cpu_busy_ns, children_cpu_ns, window_raw_ns;
/* CYCLE phases are aligned to measure: phase k covers [measure + (k - shift) P, ...). */
static uint64_t phase_shift_ns;
static pthread_barrier_t ready;
static struct options opt;

/* Synchronisation shared by the workers of one preset. */
static struct {
	pthread_mutex_t mutex;
	uint32_t spinlock, stop;
	uint32_t barrier_arrived, barrier_generation, barrier_parties;
	uint32_t chain_turn[MAX_WORKERS];
	uint64_t chain_posted[MAX_WORKERS];
	unsigned int chain_first, chain_count;
	int pipes[MAX_WORKERS][2];
	int request_pipe[2], reply_pipe[2];
	int odirect_fd;
} shared = { .mutex = PTHREAD_MUTEX_INITIALIZER };

static void futex_wait(uint32_t *word, uint32_t expected)
{
	struct timespec timeout = { 0, (long)WAIT_POLL_NS };

	/* EAGAIN, EINTR and ETIMEDOUT all mean: recheck the condition. */
	syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, &timeout, NULL, 0);
}

static void futex_wake(uint32_t *word, int count)
{
	syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
}

static bool stopped(void)
{
	return __atomic_load_n(&shared.stop, __ATOMIC_ACQUIRE) || now(CLOCK_MONOTONIC) >= end;
}

static void need_calibration(void)
{
	if (opt.ns_per_step <= 0)
		check(EINVAL, "this preset needs --ns-per-step from the platform calibration");
}

static unsigned int steps_for_ns(double ns)
{
	double steps;

	need_calibration();
	steps = ns / opt.ns_per_step;
	if (steps < 1 || steps > UINT32_MAX)
		check(ERANGE, "work size outside the step range");
	return (unsigned int)steps;
}

/*
 * A worker's first account() at or after measure opens its measured window: what it did
 * during the warm-up is dropped. The piece of work that crosses measure belongs to the
 * window, as its bucket does.
 */
static void open_window(struct worker *w)
{
	struct rusage usage;

	if (getrusage(RUSAGE_THREAD, &usage))
		check(errno, "getrusage");
	w->warm = true;
	w->window_cpu = w->cpu_mark;
	w->nvcsw_mark = usage.ru_nvcsw;
	w->nivcsw_mark = usage.ru_nivcsw;
	w->completed = 0;
	memset(w->counter, 0, sizeof(w->counter));
	if (w->reservoir) {
		w->operations = 0;
		w->n = 0;
	}
}

/* Attribute CPU service since the last mark to the 10 ms bucket that is ending now. */
static void account(struct worker *w)
{
	uint64_t cpu = now(CLOCK_THREAD_CPUTIME_ID), t = now(CLOCK_MONOTONIC);

	if (!w->warm && t >= measure)
		open_window(w);
	if (t >= measure && (t - measure) / BUCKET_NS < bucket_count)
		w->buckets[(t - measure) / BUCKET_NS] += (uint32_t)(cpu - w->cpu_mark);
	w->cpu_mark = cpu;
}

/* Index of the CYCLE phase that contains t; odd phases are hog phases. */
static uint64_t cycle_phase(uint64_t t)
{
	return (t - start + phase_shift_ns) / (opt.phase_ms * MS);
}

static uint64_t work(struct worker *w, unsigned int steps)
{
	uint64_t cpu = now(CLOCK_THREAD_CPUTIME_ID);

	w->checksum = fibo_work(w->checksum, steps);
	cpu = now(CLOCK_THREAD_CPUTIME_ID) - cpu;
	account(w);
	return cpu;
}

/* Closed-loop kinds keep a uniform sample of their operations; NULL discards one. */
static struct request *record(struct worker *w)
{
	size_t slot = suite_reservoir_slot(&w->rng, w->operations++, w->capacity);

	if (slot == w->capacity)
		return NULL;
	if (slot == w->n)
		w->n++;
	return &w->requests[slot];
}

static void finish_request(struct worker *w, struct request *r, uint64_t release,
			   uint64_t first, uint64_t cpu)
{
	if (!r)
		return;
	r->release = release;
	r->first = first;
	r->finish = now(CLOCK_MONOTONIC);
	r->cpu_ns = cpu > UINT32_MAX ? UINT32_MAX : (uint32_t)cpu;
	r->outcome = w->deadline_ns && r->finish > release + w->deadline_ns ? LATE : DONE;
}

/*
 * Open-loop service of precomputed arrivals, as synthetic.c's periodic workers:
 * a bounded pending queue, drops when it is full, and pending work at the horizon.
 * A CYCLE worker computes instead of sleeping during its hog phases.
 */
static void serve(struct worker *w)
{
	unsigned int queue[MAX_PENDING], head = 0, tail = 0, count = 0;
	size_t next = 0;

	while ((next < w->capacity && start + w->requests[next].release < end) || count) {
		uint64_t t = now(CLOCK_MONOTONIC);

		while (next < w->capacity && start + w->requests[next].release <= t &&
		       start + w->requests[next].release < end) {
			struct request *r = &w->requests[next];

			r->release += start;
			r->outcome = count == w->limit ? DROPPED : PENDING;
			if (count < w->limit) {
				queue[tail] = (unsigned int)next;
				tail = (tail + 1) % w->limit;
				count++;
			}
			w->n = ++next;
		}
		if (t >= end)
			break;
		if (!count) {
			uint64_t phase_ns = opt.phase_ms * MS, wake = end;

			if (w->kind == CYCLE && cycle_phase(t) % 2 == 1) {
				work(w, CHUNK_STEPS);
				w->completed++;
				continue;
			}
			if (next < w->capacity && start + w->requests[next].release < end)
				wake = start + w->requests[next].release;
			/* An idle cycle worker must not sleep through its next hog phase. */
			if (w->kind == CYCLE &&
			    start + (cycle_phase(t) + 1) * phase_ns - phase_shift_ns < wake)
				wake = start + (cycle_phase(t) + 1) * phase_ns - phase_shift_ns;
			sleep_to(wake);
			continue;
		}
		struct request *r = &w->requests[queue[head]];
		uint64_t first = now(CLOCK_MONOTONIC);

		head = (head + 1) % w->limit;
		count--;
		finish_request(w, r, r->release, first, work(w, r->size_steps));
		w->completed++;
	}
}

static void think(struct worker *w)
{
	uint64_t release = start;

	while (release < end) {
		sleep_to(release);
		if (now(CLOCK_MONOTONIC) >= end)
			break;
		struct request *r = record(w);
		uint64_t first = now(CLOCK_MONOTONIC);

		finish_request(w, r, release, first, work(w, w->steps));
		w->completed++;
		release = now(CLOCK_MONOTONIC) + w->interval_ns;
	}
}

static void relative_sleep(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / SECOND), (long)(ns % SECOND) };

	while (nanosleep(&ts, &ts))
		if (errno != EINTR)
			check(errno, "nanosleep");
}

static void *churn_child(void *argument)
{
	uint64_t *result = argument, cpu = now(CLOCK_THREAD_CPUTIME_ID);

	result[1] = fibo_work(result[1], (unsigned int)result[0]);
	result[0] = now(CLOCK_THREAD_CPUTIME_ID) - cpu;
	return NULL;
}

static void lock_loop(struct worker *w, unsigned int cs_steps)
{
	while (!stopped()) {
		uint64_t requested, acquired, cpu;
		struct request *r;

		work(w, w->steps);
		requested = now(CLOCK_MONOTONIC);
		if (w->kind == MUTEX) {
			check(pthread_mutex_lock(&shared.mutex), "pthread_mutex_lock");
		} else {
			while (__atomic_exchange_n(&shared.spinlock, 1, __ATOMIC_ACQUIRE)) {
				w->counter[1]++;
				sched_yield();
			}
		}
		acquired = now(CLOCK_MONOTONIC);
		cpu = work(w, cs_steps);
		if (w->kind == MUTEX)
			check(pthread_mutex_unlock(&shared.mutex), "pthread_mutex_unlock");
		else
			__atomic_store_n(&shared.spinlock, 0, __ATOMIC_RELEASE);
		r = record(w);
		finish_request(w, r, requested, acquired, cpu);
		w->counter[0]++;
		if (w->kind == MUTEX) {
			w->counter[1] += acquired - requested;
			w->counter[2] += (r ? r->finish : now(CLOCK_MONOTONIC)) - acquired;
		}
		w->completed++;
	}
}

static void barrier_loop(struct worker *w, uint64_t spin_ns)
{
	while (!stopped()) {
		uint32_t generation = __atomic_load_n(&shared.barrier_generation, __ATOMIC_ACQUIRE);
		uint64_t spin_start;

		work(w, w->steps);
		w->counter[0]++;
		w->completed++;
		if (__atomic_add_fetch(&shared.barrier_arrived, 1, __ATOMIC_ACQ_REL) ==
		    shared.barrier_parties) {
			__atomic_store_n(&shared.barrier_arrived, 0, __ATOMIC_RELAXED);
			__atomic_add_fetch(&shared.barrier_generation, 1, __ATOMIC_RELEASE);
			futex_wake(&shared.barrier_generation, MAX_WORKERS);
			continue;
		}
		/* Spin for at most spin_ns, then block: the cost a single CPU pays for spinning. */
		spin_start = now(CLOCK_MONOTONIC);
		while (__atomic_load_n(&shared.barrier_generation, __ATOMIC_ACQUIRE) == generation &&
		       now(CLOCK_MONOTONIC) - spin_start < spin_ns)
			;
		w->counter[1] += now(CLOCK_MONOTONIC) - spin_start;
		while (__atomic_load_n(&shared.barrier_generation, __ATOMIC_ACQUIRE) == generation &&
		       !stopped()) {
			w->counter[2]++;
			futex_wait(&shared.barrier_generation, generation);
		}
		account(w);
	}
	/* A finished thread releases the others so that none waits for a missing party. */
	__atomic_store_n(&shared.stop, 1, __ATOMIC_RELEASE);
	futex_wake(&shared.barrier_generation, MAX_WORKERS);
}

static void chain_loop(struct worker *w)
{
	unsigned int me = w->index - shared.chain_first;
	unsigned int next = (me + 1) % shared.chain_count;

	while (!stopped()) {
		while (!__atomic_load_n(&shared.chain_turn[me], __ATOMIC_ACQUIRE) && !stopped())
			futex_wait(&shared.chain_turn[me], 0);
		if (stopped())
			break;
		__atomic_store_n(&shared.chain_turn[me], 0, __ATOMIC_RELAXED);
		struct request *r = record(w);
		uint64_t first = now(CLOCK_MONOTONIC);

		finish_request(w, r, shared.chain_posted[me] ? shared.chain_posted[me] : first,
			       first, work(w, w->steps));
		w->counter[0]++;
		w->completed++;
		shared.chain_posted[next] = now(CLOCK_MONOTONIC);
		__atomic_store_n(&shared.chain_turn[next], 1, __ATOMIC_RELEASE);
		futex_wake(&shared.chain_turn[next], 1);
	}
}

static bool transfer(int fd, void *buffer, size_t size, bool writing)
{
	char *bytes = buffer;

	while (size) {
		ssize_t done = writing ? write(fd, bytes, size) : read(fd, bytes, size);

		if (done < 0 && errno == EINTR)
			continue;
		if (done < 0 && writing && errno == EPIPE)
			return false;
		if (done < 0)
			check(errno, writing ? "write" : "read");
		if (!done)
			return false;
		bytes += done;
		size -= (size_t)done;
	}
	return true;
}

static void pipe_send(struct worker *w)
{
	unsigned int target = 0;

	while (!stopped()) {
		uint64_t stamp = now(CLOCK_MONOTONIC);
		unsigned int peer = w->peer + target;

		work(w, w->steps);
		if (!transfer(shared.pipes[peer][1], &stamp, sizeof(stamp), true))
			break;
		target = (target + 1) % opt.count;
		w->counter[0]++;
		w->completed++;
	}
	for (unsigned int i = 0; i < opt.count; i++)
		close(shared.pipes[w->peer + i][1]);
}

static void pipe_recv(struct worker *w)
{
	uint64_t stamp;

	/* Stop at the horizon like every other kind; a backlog left in the pipe is not served. */
	while (!stopped() && transfer(shared.pipes[w->index][0], &stamp, sizeof(stamp), false)) {
		struct request *r = record(w);
		uint64_t first = now(CLOCK_MONOTONIC);

		finish_request(w, r, stamp, first, work(w, w->steps));
		w->completed++;
	}
	/* A sender blocked on this full pipe then sees EPIPE instead of waiting forever. */
	close(shared.pipes[w->index][0]);
}

/* Keeps up to opt.count requests outstanding, like ab against httpd (paper §5.3). */
static void pair_client(struct worker *w)
{
	unsigned int outstanding = 0;
	uint64_t stamp;

	while (!stopped()) {
		while (outstanding < opt.count) {
			stamp = now(CLOCK_MONOTONIC);
			if (!transfer(shared.request_pipe[1], &stamp, sizeof(stamp), true))
				return;
			outstanding++;
		}
		if (!transfer(shared.reply_pipe[0], &stamp, sizeof(stamp), false))
			break;
		outstanding--;
		struct request *r = record(w);

		finish_request(w, r, stamp, stamp, work(w, w->steps));
		w->completed++;
	}
	close(shared.request_pipe[1]);
}

static void pair_server(struct worker *w)
{
	uint64_t stamp;

	while (transfer(shared.request_pipe[0], &stamp, sizeof(stamp), false)) {
		work(w, w->steps);
		if (!transfer(shared.reply_pipe[1], &stamp, sizeof(stamp), true))
			break;
		w->counter[0]++;
		w->completed++;
	}
	close(shared.reply_pipe[1]);
}

static void forkstorm(struct worker *w)
{
	while (!stopped()) {
		int status;
		pid_t child = fork();

		if (child < 0)
			check(errno, "fork");
		if (!child) {
			execl("/bin/true", "true", (char *)NULL);
			_exit(127);
		}
		if (waitpid(child, &status, 0) < 0)
			check(errno, "waitpid");
		if (!WIFEXITED(status) || WEXITSTATUS(status))
			check(ECHILD, "forked /bin/true failed");
		account(w);
		w->counter[0]++;
		w->completed++;
	}
}

static void odirect(struct worker *w)
{
	void *buffer;

	check(posix_memalign(&buffer, 4096, 4096), "posix_memalign");
	while (!stopped()) {
		off_t offset = (off_t)(suite_next(&w->rng) % (ODIRECT_BYTES / 4096)) * 4096;
		uint64_t issued = now(CLOCK_MONOTONIC);
		struct request *r;

		if (pread(shared.odirect_fd, buffer, 4096, offset) != 4096)
			check(errno ? errno : EIO, "O_DIRECT read");
		r = record(w);
		finish_request(w, r, issued, issued, 0);
		account(w);
		w->counter[0]++;
		w->completed++;
	}
	free(buffer);
}

static void run(struct worker *w)
{
	switch (w->kind) {
	case HOG:
		while (now(CLOCK_MONOTONIC) < end) {
			work(w, w->steps);
			if (now(CLOCK_MONOTONIC) < end)
				w->completed++;
		}
		break;
	case PERIODIC:
	case RPC:
	case CYCLE:
		serve(w);
		break;
	case THINK:
		think(w);
		break;
	case MICROSLEEP:
	case BURST:
		while (!stopped()) {
			for (unsigned int done = 0; done < w->steps && !stopped(); done += CHUNK_STEPS)
				work(w, w->steps - done < CHUNK_STEPS ? w->steps - done : CHUNK_STEPS);
			w->completed++;
			w->counter[0]++;
			if (now(CLOCK_MONOTONIC) + w->interval_ns < end)
				relative_sleep(w->interval_ns);
			else
				sleep_to(end);
		}
		break;
	case CHURN:
		while (!stopped()) {
			uint64_t result[2] = { w->steps, w->checksum };
			pthread_t child;

			check(pthread_create(&child, NULL, churn_child, result), "pthread_create");
			check(pthread_join(child, NULL), "pthread_join");
			w->checksum = result[1];
			w->counter[0]++;
			w->counter[1] += result[0];
			w->completed++;
			account(w);
		}
		break;
	case MUTEX:
	case YIELDLOCK:
		lock_loop(w, steps_for_ns(opt.cs_us * 1000.0));
		break;
	case CHAIN:
		chain_loop(w);
		break;
	case BARRIER:
		barrier_loop(w, opt.spin_us * UINT64_C(1000));
		break;
	case PIPE_SEND:
		pipe_send(w);
		break;
	case PIPE_RECV:
		pipe_recv(w);
		break;
	case PAIR_CLIENT:
		pair_client(w);
		break;
	case PAIR_SERVER:
		pair_server(w);
		break;
	case FORKSTORM:
		forkstorm(w);
		break;
	case ODIRECT:
		odirect(w);
		break;
	}
}

static void *worker_main(void *argument)
{
	struct worker *w = argument;
	struct rusage usage;
	cpu_set_t mask;

	w->tid = gettid();
	w->policy = sched_getscheduler(0);
	w->cpu = sched_getcpu();
	if (w->policy < 0 || w->cpu < 0 || sched_getaffinity(0, sizeof(mask), &mask))
		check(errno, "worker scheduling state");
	w->allowed_cpus = CPU_COUNT(&mask);
	errno = 0;
	w->nice = getpriority(PRIO_PROCESS, 0);
	check(errno, "worker priority");
	if (pthread_barrier_wait(&ready) > 0)
		check(EINVAL, "pthread_barrier_wait");
	sleep_to(start);
	w->cpu_mark = now(CLOCK_THREAD_CPUTIME_ID);
	run(w);
	/* A worker that never accounted work after measure had an empty window. */
	if (!w->warm)
		open_window(w);
	w->service_ns = now(CLOCK_THREAD_CPUTIME_ID) - w->window_cpu;
	if (getrusage(RUSAGE_THREAD, &usage))
		check(errno, "getrusage");
	w->nvcsw = usage.ru_nvcsw - w->nvcsw_mark;
	w->nivcsw = usage.ru_nivcsw - w->nivcsw_mark;
	return NULL;
}

static struct worker *add(unsigned int group, unsigned int kind, unsigned int count,
			  unsigned int steps, uint64_t interval_ns)
{
	struct worker *first = &workers[worker_count];

	if (worker_count + count > MAX_WORKERS || !count)
		check(EINVAL, "worker population outside 1 to 128");
	for (unsigned int i = 0; i < count; i++) {
		struct worker *w = &workers[worker_count];

		w->index = worker_count++;
		w->rng = opt.seed * UINT64_C(1000003) + w->index;
		w->group = group;
		w->kind = kind;
		w->steps = steps;
		w->interval_ns = interval_ns;
		w->limit = MAX_PENDING;
	}
	return first;
}

static void add_hogs(unsigned int count)
{
	if (count)
		add(1, HOG, count, CHUNK_STEPS, 0);
}

/* Arrivals and sizes of one open-loop worker, relative to start; counts when out is NULL. */
static size_t generate(const struct worker *w, double mean_gap_ns, unsigned int low_steps,
		       unsigned int high_steps, struct request *out)
{
	uint64_t rng = w->rng;
	size_t n = 0;
	double t = 0;

	for (uint64_t k = 0;; k++) {
		uint32_t size;

		if (w->kind == RPC)
			t += suite_exponential(&rng, mean_gap_ns);
		else
			t = (double)k * (double)w->interval_ns;
		if (t >= (double)(opt.warmup_ns + opt.horizon_ns))
			break;
		if (w->kind == CYCLE &&
		    ((uint64_t)t + phase_shift_ns) / (opt.phase_ms * MS) % 2 == 1)
			continue;
		size = low_steps + (high_steps > low_steps ?
			(uint32_t)(suite_next(&rng) % (high_steps - low_steps + 1)) : 0);
		if (out) {
			out[n].release = (uint64_t)t;
			out[n].size_steps = size;
		}
		n++;
	}
	return n;
}

static void arrivals(struct worker *w, double mean_gap_ns, unsigned int low_steps,
		     unsigned int high_steps)
{
	size_t n = generate(w, mean_gap_ns, low_steps, high_steps, NULL);

	if (!n || n > MAX_TOTAL_SAMPLES)
		check(EOVERFLOW, "horizon and rate give no arrivals or too many samples");
	w->requests = calloc(n, sizeof(*w->requests));
	if (!w->requests)
		check(ENOMEM, "calloc");
	generate(w, mean_gap_ns, low_steps, high_steps, w->requests);
	w->capacity = n;
}

static void rpc_sizes(struct worker *w)
{
	/* A stream independent of the arrival times drawn from the same seed. */
	uint64_t rng = w->rng ^ UINT64_C(0x5bd1e9955bd1e995);

	for (size_t i = 0; i < w->capacity; i++) {
		struct request *r = &w->requests[i];
		double us;

		if (!strcmp(opt.dist, "fixed")) {
			us = 50;
		} else if (!strcmp(opt.dist, "exp")) {
			us = suite_exponential(&rng, 50);
		} else if (!strcmp(opt.dist, "bimodal")) {
			r->cls = (uint8_t)(suite_unit(&rng) <= 0.1);
			us = r->cls ? 5000 : 50;
		} else {
			us = suite_bounded_pareto(&rng, 1.5, 50, 50000);
		}
		r->size_steps = steps_for_ns(us < 1 ? 1000 : us * 1000);
	}
}

static double rpc_mean_us(void)
{
	if (!strcmp(opt.dist, "fixed") || !strcmp(opt.dist, "exp"))
		return 50;
	if (!strcmp(opt.dist, "bimodal"))
		return 0.9 * 50 + 0.1 * 5000;
	if (!strcmp(opt.dist, "pareto"))
		return suite_bounded_pareto_mean(1.5, 50, 50000);
	check(EINVAL, "--dist must be fixed, exp, bimodal or pareto");
	return 0;
}

static unsigned int or_default(unsigned int value, unsigned int fallback)
{
	return value ? value : fallback;
}

static void configure(void)
{
	const char *p = opt.preset;
	struct worker *w;

	if (!strcmp(p, "work0-hog-alone")) {
		add(0, HOG, 1, CHUNK_STEPS, 0);
	} else if (!strcmp(p, "work0-sleeper-alone")) {
		w = add(0, PERIODIC, 1, CHUNK_STEPS, 10 * MS);
		w->deadline_ns = w->interval_ns;
	} else if (!strcmp(p, "work1-hogs")) {
		add(0, HOG, or_default(opt.count, 2), CHUNK_STEPS, 0);
	} else if (!strcmp(p, "work2-timer")) {
		w = add(0, PERIODIC, 1, 3000, opt.interval_ns ? opt.interval_ns : MS);
		w->deadline_ns = w->interval_ns;
		add_hogs(or_default(opt.hogs, 1));
	} else if (!strcmp(p, "work3-think")) {
		need_calibration();
		add(0, THINK, or_default(opt.count, 16), CHUNK_STEPS,
		    (uint64_t)(or_default(opt.ratio, 9) * (double)CHUNK_STEPS * opt.ns_per_step));
		add_hogs(1);
	} else if (!strcmp(p, "work4-rpc")) {
		unsigned int count = or_default(opt.count, 8);
		double load = or_default(opt.load_pct, 50) / 100.0;

		if (!opt.dist)
			opt.dist = "exp";
		w = add(0, RPC, count, 0, 0);
		for (unsigned int i = 0; i < count; i++)
			w[i].limit = MAX_PENDING;
		add_hogs(opt.hogs);
		for (unsigned int i = 0; i < count; i++) {
			arrivals(&w[i], rpc_mean_us() * 1000.0 * count / load, 0, 0);
			rpc_sizes(&w[i]);
		}
	} else if (!strcmp(p, "work5-pair")) {
		w = add(0, PAIR_CLIENT, 1, 3000, 0);
		add(0, PAIR_SERVER, 1, 150000, 0);
		if (!opt.count)
			opt.count = 16;
	} else if (!strcmp(p, "work6-mutex") || !strcmp(p, "work6-yieldlock")) {
		add(0, strcmp(p, "work6-mutex") ? YIELDLOCK : MUTEX, or_default(opt.count, 4),
		    300000, 0);
		if (!opt.cs_us)
			opt.cs_us = 10;
		need_calibration();
		w = add(1, PERIODIC, 1, 3000, 10 * MS);
		w->deadline_ns = w->interval_ns;
	} else if (!strcmp(p, "work6-forkramp")) {
		/*
		 * Paper §5.2: a creator that slept (like the shell launching Sysbench) then
		 * computes between creates. Under ULE child k inherits a score of about k, so
		 * about 30 interactive sleepers at ~28% duty saturate the CPU ahead of the rest.
		 */
		add(0, THINK, or_default(opt.count, 48), CHUNK_STEPS, 100000);
		creator_sleep_ns = 100 * MS;
		creator_spin_steps = 6000000;
	} else if (!strcmp(p, "work6-chain")) {
		creator_spin_steps = 3000000;
		w = add(0, CHAIN, or_default(opt.count, 64), 3000, 0);
		shared.chain_first = w->index;
		shared.chain_count = or_default(opt.count, 64);
		shared.chain_turn[0] = 1;
	} else if (!strcmp(p, "work6-barrier")) {
		shared.barrier_parties = or_default(opt.count, 4);
		add(0, BARRIER, shared.barrier_parties, 300000, 0);
	} else if (!strcmp(p, "work6-pipe")) {
		if (!opt.count)
			opt.count = 1;
		w = add(0, PIPE_SEND, 1, 3000, 0);
		w->peer = worker_count;
		add(0, PIPE_RECV, opt.count, 30000, 0);
	} else if (!strcmp(p, "work7-cycle")) {
		if (!opt.phase_ms)
			opt.phase_ms = 2000;
		w = add(0, CYCLE, 1, CHUNK_STEPS, 10 * MS);
		w->deadline_ns = 10 * MS;
		add_hogs(1);
	} else if (!strcmp(p, "work8-microsleep")) {
		add(0, MICROSLEEP, 1, steps_for_ns(1e6), 10000);
		add_hogs(1);
	} else if (!strcmp(p, "work8-mimic")) {
		add(0, BURST, 1, steps_for_ns(200e6), 400 * MS);
		add_hogs(1);
	} else if (!strcmp(p, "work8-churn")) {
		add(0, CHURN, 1, steps_for_ns(1e6), 0);
		add_hogs(1);
	} else if (!strcmp(p, "work9-app")) {
		add(0, HOG, or_default(opt.count, 1), CHUNK_STEPS, 0);
	} else if (!strcmp(p, "work10-forkstorm")) {
		add(0, FORKSTORM, 1, 0, 0);
		add_hogs(opt.hogs);
	} else if (!strcmp(p, "work11-audio") || !strcmp(p, "work11-frame")) {
		bool audio = !strcmp(p, "work11-audio");

		w = add(0, PERIODIC, 1, 0, audio ? 5 * MS : UINT64_C(16666667));
		w->deadline_ns = w->interval_ns;
		add_hogs(or_default(opt.hogs, 1));
		if (opt.count)
			add(2, THINK, opt.count, CHUNK_STEPS, MS);
		arrivals(w, 0, steps_for_ns(audio ? 0.5e6 : 4e6), steps_for_ns(audio ? 0.5e6 : 10e6));
	} else if (!strcmp(p, "work13-odirect")) {
		add(0, ODIRECT, 1, 0, 0);
		add_hogs(1);
	} else {
		check(EINVAL, "unknown preset (see --list)");
	}
}

static const char *const presets[] = {
	"work0-hog-alone", "work0-sleeper-alone", "work1-hogs", "work2-timer", "work3-think",
	"work4-rpc", "work5-pair", "work6-mutex", "work6-chain", "work6-forkramp", "work6-barrier",
	"work6-yieldlock", "work6-pipe", "work7-cycle", "work8-microsleep", "work8-mimic",
	"work8-churn", "work9-app", "work10-forkstorm", "work11-audio", "work11-frame",
	"work13-odirect",
};

static void prepare_shared(void)
{
	for (unsigned int i = 0; i < worker_count; i++) {
		struct worker *w = &workers[i];

		if (w->kind == PIPE_RECV && pipe(shared.pipes[i]))
			check(errno, "pipe");
		if (w->kind == PAIR_CLIENT && (pipe(shared.request_pipe) || pipe(shared.reply_pipe)))
			check(errno, "pipe");
		if (w->kind == ODIRECT) {
			int fd = open(opt.file, O_RDWR | O_CREAT, 0600);
			struct stat st;

			if (fd < 0 || fstat(fd, &st))
				check(errno, "open O_DIRECT file");
			/* Filled once outside the measured interval; later runs reuse it. */
			if (st.st_size < (off_t)ODIRECT_BYTES) {
				char block[4096];

				memset(block, 0x5a, sizeof(block));
				for (unsigned int b = 0; b < ODIRECT_BYTES / sizeof(block); b++)
					if (write(fd, block, sizeof(block)) != (ssize_t)sizeof(block))
						check(errno ? errno : EIO, "fill O_DIRECT file");
				if (fsync(fd))
					check(errno, "fsync");
			}
			close(fd);
			shared.odirect_fd = open(opt.file, O_RDONLY | O_DIRECT);
			if (shared.odirect_fd < 0)
				check(errno, "open O_DIRECT");
		}
	}
}

/* Closed-loop kinds whose operations are sampled into a reservoir. */
static bool sampled_kind(unsigned int kind)
{
	return kind == THINK || kind == MUTEX || kind == YIELDLOCK || kind == CHAIN ||
	       kind == PIPE_RECV || kind == PAIR_CLIENT || kind == ODIRECT;
}

/* Sample buffers: exact arrays for open-loop kinds, reservoirs for closed loops. */
static void allocate_samples(void)
{
	size_t total = 0, closed = 0;

	for (unsigned int i = 0; i < worker_count; i++)
		if (workers[i].requests)
			total += workers[i].capacity;
		else if (sampled_kind(workers[i].kind))
			closed++;
	if (total > MAX_TOTAL_SAMPLES)
		check(EOVERFLOW, "horizon and rate need too many samples");
	for (unsigned int i = 0; i < worker_count; i++) {
		struct worker *w = &workers[i];
		size_t share;

		w->buckets = calloc(bucket_count, sizeof(*w->buckets));
		if (!w->buckets)
			check(ENOMEM, "calloc");
		if (w->requests || !sampled_kind(w->kind))
			continue;
		share = (MAX_TOTAL_SAMPLES - total) / closed;
		w->capacity = share < RESERVOIR ? share : RESERVOIR;
		w->reservoir = true;
		w->requests = calloc(w->capacity, sizeof(*w->requests));
		if (!w->requests)
			check(ENOMEM, "calloc");
	}
}

/*
 * Thread creation order matters to ULE, whose threads inherit their creator's history.
 * Some presets first let the creator sleep in 10 ms naps, then compute between creates.
 */
static void create_workers(void)
{
	for (uint64_t slept = 0; slept < creator_sleep_ns; slept += 10 * MS)
		relative_sleep(10 * MS);
	for (unsigned int i = 0; i < worker_count; i++) {
		struct worker *w = &workers[i];

		w->checksum = 7 + i;
		if (creator_spin_steps)
			w->checksum = fibo_work(w->checksum, creator_spin_steps);
		check(pthread_create(&w->thread, NULL, worker_main, w), "pthread_create");
	}
}

/*
 * Busy time of a CPU so far: CLOCK_MONOTONIC minus its exact idle time (tick-sched
 * idle_sleeptime plus iowait_sleeptime in /proc/timer_list, in ns). The caller runs on that
 * CPU, so no idle period is in progress and the counters are current. Unlike rq_cpu_time,
 * which is credited when a task switches out, it has no error at the window edges however
 * long a policy's slices are (decision D13).
 */
static uint64_t cpu_busy(int cpu)
{
	char line[256], key[64];
	unsigned long long value, now = 0, idle = 0;
	int section = -1, fields = 0;
	FILE *file = fopen("/proc/timer_list", "r");

	if (!file)
		check(errno, "open /proc/timer_list");
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "now at %llu", &now) == 1)
			continue;
		if (sscanf(line, "cpu: %d", &section) == 1 || section != cpu)
			continue;
		if (sscanf(line, " %63[^ :] : %llu", key, &value) == 2 &&
		    (!strcmp(key, ".idle_sleeptime") || !strcmp(key, ".iowait_sleeptime"))) {
			idle += value;
			fields++;
		}
	}
	fclose(file);
	if (!now || fields != 2 || idle > now)
		check(ENOENT, "CPU idle time in /proc/timer_list");
	return now - idle;
}

/* CPU time of reaped child processes (work10's forked programs). */
static uint64_t children_cpu(void)
{
	struct rusage children;

	if (getrusage(RUSAGE_CHILDREN, &children))
		check(errno, "getrusage");
	return ((uint64_t)children.ru_utime.tv_sec + (uint64_t)children.ru_stime.tv_sec) * SECOND +
	       ((uint64_t)children.ru_utime.tv_usec + (uint64_t)children.ru_stime.tv_usec) * 1000;
}

/* Requests of a worker released inside the measured window, the only ones reported. */
static size_t window_requests(const struct worker *w)
{
	size_t n = 0;

	for (size_t j = 0; j < w->n; j++)
		n += w->requests[j].release >= measure;
	return n;
}

static void print_results(void)
{
	/* start_ns is the start of the measured window, after the warm-up. */
	printf("suite preset=%s start_ns=%" PRIu64 " warmup_ns=%" PRIu64 " horizon_ns=%" PRIu64
	       " seed=%" PRIu64 " ns_per_step=%.6f count=%u hogs=%u load_pct=%u dist=%s"
	       " cs_us=%u spin_us=%u phase_ms=%u interval_ns=%" PRIu64 " ratio=%u"
	       " bucket_ns=%" PRIu64 " cpu_busy_ns=%" PRIu64 " children_cpu_ns=%" PRIu64
	       " window_raw_ns=%" PRIu64 "\n",
	       opt.preset, measure, opt.warmup_ns, opt.horizon_ns, opt.seed, opt.ns_per_step,
	       opt.count, opt.hogs, opt.load_pct, opt.dist ? opt.dist : "-", opt.cs_us,
	       opt.spin_us, opt.phase_ms, opt.interval_ns, opt.ratio, BUCKET_NS, cpu_busy_ns,
	       children_cpu_ns, window_raw_ns);
	puts("task,group,kind,steps,completed,cpu_ns,checksum,tid,policy,cpu,allowed_cpus,nice,"
	     "nvcsw,nivcsw,operations,recorded,sampled");
	for (unsigned int i = 0; i < worker_count; i++) {
		struct worker *w = &workers[i];

		printf("%u,%u,%s,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d,%d,%d,%d,%d,%ld,%ld,"
		       "%" PRIu64 ",%zu,%d\n", i, w->group, kind_names[w->kind], w->steps,
		       w->completed, w->service_ns, w->checksum, w->tid, w->policy, w->cpu,
		       w->allowed_cpus, w->nice, w->nvcsw, w->nivcsw,
		       /* Open loops report every arrival in the window, so none can vanish. */
		       w->reservoir ? w->operations : (uint64_t)window_requests(w),
		       window_requests(w), w->reservoir);
	}
	puts("task,request,release_ns,first_ns,finish_ns,cpu_ns,size_steps,class,deadline_ns,outcome");
	for (unsigned int i = 0; i < worker_count; i++) {
		struct worker *w = &workers[i];

		for (size_t j = 0; j < w->n; j++) {
			struct request *r = &w->requests[j];

			if (r->release < measure)
				continue;
			printf("%u,%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%" PRIu64 ",%u\n",
			       i, j, r->release, r->first, r->finish, r->cpu_ns, r->size_steps,
			       r->cls, w->deadline_ns, r->outcome);
		}
	}
	puts("task,bucket,service_ns");
	for (unsigned int i = 0; i < worker_count; i++)
		for (unsigned int b = 0; b < bucket_count; b++)
			if (workers[i].buckets[b])
				printf("%u,%u,%u\n", i, b, workers[i].buckets[b]);
	puts("counter,task,name,value");
	for (unsigned int i = 0; i < worker_count; i++)
		for (unsigned int c = 0; c < COUNTERS; c++)
			if (counter_names[workers[i].kind][c])
				printf("counter,%u,%s,%" PRIu64 "\n", i,
				       counter_names[workers[i].kind][c], workers[i].counter[c]);
}

static void usage(FILE *stream)
{
	fputs("Usage: suite PRESET [--horizon-ns N] [--warmup-ns N] [--count N] [--hogs N]\n"
	      "             [--load-pct N]\n"
	      "             [--dist fixed|exp|bimodal|pareto] [--cs-us N] [--spin-us N]\n"
	      "             [--phase-ms N] [--interval-ns N] [--ratio N] [--seed N]\n"
	      "             [--ns-per-step X] [--file PATH]\n"
	      "       suite --list\n"
	      "Runs one workload preset (docs/workload-suite.md) and prints CSV tables.\n"
	      "--ns-per-step is the platform's frozen calibration; presets whose work is\n"
	      "defined in time refuse to run without it. The workers run --warmup-ns\n"
	      "(default 1 s) before the measured --horizon-ns window, and only the window\n"
	      "is reported.\n", stream);
}

int main(int argc, char **argv)
{
	opt.horizon_ns = 10 * SECOND;
	opt.warmup_ns = SECOND;
	opt.seed = 1;
	opt.file = "suite-odirect.dat";
	if (argc == 2 && !strcmp(argv[1], "--list")) {
		for (size_t i = 0; i < sizeof(presets) / sizeof(presets[0]); i++)
			puts(presets[i]);
		return EXIT_SUCCESS;
	}
	if (argc < 2 || argv[1][0] == '-') {
		usage(argc == 2 && !strcmp(argv[1], "--help") ? stdout : stderr);
		return argc == 2 && !strcmp(argv[1], "--help") ? EXIT_SUCCESS : EXIT_FAILURE;
	}
	opt.preset = argv[1];
	for (int i = 2; i < argc; i += 2) {
		const char *name = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;

		if (!value) {
			usage(stderr);
			return EXIT_FAILURE;
		}
		if (!strcmp(name, "--dist")) {
			opt.dist = value;
		} else if (!strcmp(name, "--file")) {
			opt.file = value;
		} else if (!strcmp(name, "--ns-per-step")) {
			char *tail;

			opt.ns_per_step = strtod(value, &tail);
			if (*tail || !(opt.ns_per_step > 0 && opt.ns_per_step < 1000))
				check(EINVAL, "--ns-per-step");
		} else {
			uint64_t number = parse_u64(value, name);

			if (!strcmp(name, "--horizon-ns"))
				opt.horizon_ns = number;
			else if (!strcmp(name, "--warmup-ns"))
				opt.warmup_ns = number;
			else if (!strcmp(name, "--interval-ns"))
				opt.interval_ns = number;
			else if (!strcmp(name, "--seed"))
				opt.seed = number;
			else if (number > 1000000)
				check(ERANGE, name);
			else if (!strcmp(name, "--count"))
				opt.count = (unsigned int)number;
			else if (!strcmp(name, "--hogs"))
				opt.hogs = (unsigned int)number;
			else if (!strcmp(name, "--load-pct"))
				opt.load_pct = (unsigned int)number;
			else if (!strcmp(name, "--cs-us"))
				opt.cs_us = (unsigned int)number;
			else if (!strcmp(name, "--spin-us"))
				opt.spin_us = (unsigned int)number;
			else if (!strcmp(name, "--phase-ms"))
				opt.phase_ms = (unsigned int)number;
			else if (!strcmp(name, "--ratio"))
				opt.ratio = (unsigned int)number;
			else
				check(EINVAL, "unknown option");
		}
	}
	if (opt.horizon_ns < 100 * MS || opt.horizon_ns > MAX_HORIZON)
		check(EINVAL, "horizon outside 100 ms to 120 s");
	if (opt.warmup_ns > 10 * SECOND)
		check(EINVAL, "warm-up above 10 s");
	bucket_count = (unsigned int)(opt.horizon_ns / BUCKET_NS + 1);
	/* A writer whose reader has exited sees EPIPE instead of a fatal signal. */
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		check(errno, "signal");
	configure();
	if (opt.phase_ms) {
		uint64_t cycle_ns = 2 * (uint64_t)opt.phase_ms * MS;

		phase_shift_ns = (cycle_ns - opt.warmup_ns % cycle_ns) % cycle_ns;
	}
	for (unsigned int i = 0; i < worker_count; i++)
		if (workers[i].kind == CYCLE)
			arrivals(&workers[i], 0, workers[i].steps, workers[i].steps);
		else if (workers[i].kind == PERIODIC && !workers[i].requests)
			arrivals(&workers[i], 0, workers[i].steps, workers[i].steps);
	allocate_samples();
	prepare_shared();
	check(pthread_barrier_init(&ready, NULL, worker_count + 1), "pthread_barrier_init");
	create_workers();
	/*
	 * The main thread only measures the window. It leaves the policy under test, whose
	 * workers inherited it, so a starving policy cannot delay a reading (ULE kept it
	 * queued for a whole 30 s window). Its two wakeups count as foreign time.
	 */
	check(sched_setscheduler(0, SCHED_OTHER, &(struct sched_param){ 0 }) ? errno : 0,
	      "leave the policy under test");
	start = now(CLOCK_MONOTONIC) + 100 * MS;
	measure = start + opt.warmup_ns;
	end = measure + opt.horizon_ns;
	if (pthread_barrier_wait(&ready) > 0)
		check(EINVAL, "pthread_barrier_wait");
	/* All runtime on this CPU during the measured window; the rest of it is foreign. */
	sleep_to(measure);
	cpu_busy_ns = cpu_busy(sched_getcpu());
	window_raw_ns = now(CLOCK_MONOTONIC_RAW);
	/* Children reaped during the warm-up are not the window's (work10). */
	children_cpu_ns = children_cpu();
	sleep_to(end);
	cpu_busy_ns = cpu_busy(sched_getcpu()) - cpu_busy_ns;
	window_raw_ns = now(CLOCK_MONOTONIC_RAW) - window_raw_ns;
	/*
	 * Busy time is in CLOCK_MONOTONIC, which NTP may slew; task CPU time follows the raw
	 * counter. Express busy time in raw ns over the same window (decision D15).
	 */
	cpu_busy_ns = (uint64_t)((double)cpu_busy_ns * (double)window_raw_ns /
				 (double)opt.horizon_ns);
	for (unsigned int i = 0; i < worker_count; i++)
		check(pthread_join(workers[i].thread, NULL), "pthread_join");
	children_cpu_ns = children_cpu() - children_cpu_ns;
	print_results();
	check(pthread_barrier_destroy(&ready), "pthread_barrier_destroy");
	return EXIT_SUCCESS;
}
