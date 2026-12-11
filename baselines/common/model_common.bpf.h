// SPDX-License-Identifier: GPL-2.0
/*
 * Rules shared by the baseline sched_ext ports (floor, cfs, ule). Like BWB, each
 * manages explicitly enrolled nice-0 tasks pinned to target_cpu and charges actual
 * CPU service from se.sum_exec_runtime through one cursor per task. BWB keeps its
 * own validated copies of these rules; this file is not shared with it.
 *
 * A program embeds struct model_task in its task storage and defines
 * model_task_of() before including this header.
 */
#ifndef MODEL_COMMON_BPF_H
#define MODEL_COMMON_BPF_H

#include "model_counters.h"

/* A guard scan runs at most this often, from dispatch on the target CPU. */
#define MODEL_GUARD_SCAN_NS 100000000ULL
/* A task dispatched by the guard runs for this long before the policy resumes. */
#define MODEL_GUARD_SLICE_NS 1000000ULL

struct model_task {
	u64 runtime_cursor_ns;
	u64 queued_at_ns;	/* when the task last entered a policy DSQ */
	bool ran;
};

const volatile s32 target_cpu;
/* Longest queued wait the sched_ext watchdog lets us reproduce; 0 disables the guard. */
const volatile u64 guard_ns;

struct model_counters counters;
s32 exit_kind;
char exit_reason[128];
char exit_message[128];

static u64 last_guard_scan_ns;

static __always_inline struct model_task *model_task_of(struct task_struct *p);

static __always_inline bool model_valid_scope(struct task_struct *p)
{
	if (p->nr_cpus_allowed == 1 && p->static_prio == 120 &&
	    bpf_cpumask_test_cpu(target_cpu, p->cpus_ptr))
		return true;
	scx_bpf_error("task %d outside model scope (allowed CPUs=%d static priority=%d)",
		      p->pid, p->nr_cpus_allowed, p->static_prio);
	return false;
}

static __always_inline void model_enable(struct task_struct *p, struct model_task *t)
{
	t->runtime_cursor_ns = p->se.sum_exec_runtime;
	t->queued_at_ns = 0;
	t->ran = false;
}

static __always_inline void model_queued(struct model_task *t)
{
	t->queued_at_ns = bpf_ktime_get_ns();
}

/* Commit the service since the cursor once; returns false after reporting an error. */
static __always_inline bool model_charge(struct task_struct *p, struct model_task *t,
					 u64 *delta_ns)
{
	u64 runtime_ns = p->se.sum_exec_runtime;

	if (runtime_ns < t->runtime_cursor_ns) {
		scx_bpf_error("runtime of task %d moved backwards", p->pid);
		return false;
	}
	*delta_ns = runtime_ns - t->runtime_cursor_ns;
	t->runtime_cursor_ns = runtime_ns;
	counters.service_ns += *delta_ns;
	return true;
}

/*
 * A task that blocks gets ops.stopping() from dequeue_task_scx() while it is still
 * rq->curr. If __schedule() then drops the rq lock for newidle balancing and another
 * CPU advances this rq's clock, update_curr_scx() charges that time to the task after
 * its last callback (decision D11). Commit it when the task next becomes runnable,
 * before any placement, so every nanosecond the kernel accounts is charged once.
 */
static __always_inline bool model_charge_residual(struct task_struct *p, struct model_task *t,
						  u64 *delta_ns)
{
	*delta_ns = 0;
	if (!t->ran || p->se.sum_exec_runtime == t->runtime_cursor_ns)
		return true;
	if (!model_charge(p, t, delta_ns))
		return false;
	counters.residual_charges++;
	counters.residual_ns += *delta_ns;
	return true;
}

/*
 * Every earlier run was charged at stopping, retention or by the residual rule, so a
 * task that already ran shows no new service here. Count rather than hide a gap. The first run after
 * enrollment may include the launcher's own service.
 */
static __always_inline void model_running(struct task_struct *p, struct model_task *t)
{
	u64 now = bpf_ktime_get_ns();

	if (t->ran && p->se.sum_exec_runtime != t->runtime_cursor_ns) {
		counters.unaccounted_gaps++;
		if (p->se.sum_exec_runtime > t->runtime_cursor_ns)
			counters.unaccounted_ns += p->se.sum_exec_runtime - t->runtime_cursor_ns;
	}
	t->runtime_cursor_ns = p->se.sum_exec_runtime;
	t->ran = true;
	if (t->queued_at_ns && now > t->queued_at_ns &&
	    now - t->queued_at_ns > counters.max_wait_ns)
		counters.max_wait_ns = now - t->queued_at_ns;
	t->queued_at_ns = 0;
}

/*
 * The sched_ext watchdog aborts a scheduler that leaves a runnable task waiting past
 * its timeout (at most 30 s). A policy that starves by design (ULE) would lose the
 * whole run, so a task queued longer than guard_ns runs once for a short slice and
 * the event is counted: the reported starvation is then a lower bound. A scan is due
 * at most every MODEL_GUARD_SCAN_NS; a policy scans each of its DSQs while one is due.
 */
static __always_inline bool model_guard_due(void)
{
	return guard_ns && bpf_ktime_get_ns() - last_guard_scan_ns >= MODEL_GUARD_SCAN_NS;
}

/*
 * Dispatch the first task in dsq_id that has waited past the guard. A FIFO queue's head
 * waited longest, so only it is checked; a priority-ordered queue's head is its best
 * task, not its longest waiter, so that queue is scanned in full (fifo false).
 */
static __always_inline bool model_guard_move(u64 dsq_id, bool fifo)
{
	struct task_struct *p;
	struct model_task *t;
	u64 now = bpf_ktime_get_ns();
	bool moved = false;

	/* Leave the iterator with break: returning from inside it confuses the verifier. */
	bpf_for_each(scx_dsq, p, dsq_id, 0) {
		t = model_task_of(p);
		if (t && t->queued_at_ns && now - t->queued_at_ns >= guard_ns) {
			scx_bpf_dsq_move_set_slice(BPF_FOR_EACH_ITER, MODEL_GUARD_SLICE_NS);
			moved = scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p, SCX_DSQ_LOCAL, 0);
			break;
		}
		if (fifo)
			break;
	}
	if (moved)
		counters.guard_events++;
	return moved;
}

/* Every DSQ was scanned and nothing had waited too long. */
static __always_inline void model_guard_done(void)
{
	last_guard_scan_ns = bpf_ktime_get_ns();
}

static __always_inline void model_kick(u64 enq_flags)
{
	if (enq_flags & SCX_ENQ_LAST)
		scx_bpf_kick_cpu(target_cpu, 0);
	else
		scx_bpf_kick_cpu(target_cpu, SCX_KICK_IDLE);
}

static __always_inline void model_exit(struct scx_exit_info *ei)
{
	bpf_probe_read_kernel_str(exit_reason, sizeof(exit_reason), ei->reason);
	bpf_probe_read_kernel_str(exit_message, sizeof(exit_message), ei->msg);
	exit_kind = ei->kind;
}

#endif
