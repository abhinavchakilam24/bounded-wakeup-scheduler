// SPDX-License-Identifier: GPL-2.0
#include <scx/common.bpf.h>

#include "bwb_trace.h"

enum {
	ORDINARY_DSQ,
	WAKE_DSQ,
};

struct task_state {
	u64 vruntime_ns;
	u64 runtime_cursor_ns;
	u64 pending_grant_ns;
	u64 pending_epoch_ns;
	u64 active_grant_ns;
	u64 active_epoch_ns;
	u64 boost_service_in_grant_ns;
	bool slept;
	bool ran;
	bool wake_opportunity;
	bool pending_boost;
	bool boosted;
	bool stopped_boosted;	/* path of the last episode, for its residual service */
};

enum episode { EPISODE_IDLE, EPISODE_FAIR, EPISODE_BOOST };

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_state);
} task_states SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 1 << 20);
} trace_ring SEC(".maps");

struct boost_deadline {
	struct bpf_timer timer;
	u64 deadline_ns;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct boost_deadline);
} boost_deadline_map SEC(".maps");

const volatile s32 target_cpu;
const volatile u64 slice_ns;
const volatile u32 mode;
const volatile u64 period_ns;
const volatile u64 budget_ns;
const volatile u64 grant_floor_ns;
const volatile bool trace_enabled;
const volatile u64 trace_submit_flags;
u64 run_callbacks;
u64 fair_service_ns;
u64 boost_service_ns;
u64 boost_episodes;
u64 preempt_requests;
u64 retained_decisions;
u64 failed_moves;
u64 interrupted_slices;
u64 changed_candidates;
u64 trace_dropped;
u64 deadline_kicks;
/* Fair episodes that ended runnable while a wakeup preemption request was outstanding. */
u64 wake_preemptions;
/* Wakeup requests after which dispatch retained the running task. */
u64 wake_kicks_retained;
/* CPU service observed between a task's episodes, which no episode charged. */
u64 unaccounted_gaps;
u64 unaccounted_ns;
/* Service accounted after a stopping callback and charged at the next enqueue (D11). */
u64 residual_charges;
u64 residual_ns;
struct bwb_budget budget;
s32 exit_kind;
char exit_reason[128];
char exit_message[128];

/* The target CPU alone advances the floor. Enrollment and wakeups sample it. */
static u64 fair_floor_ns;
static u32 current_episode;
/* Set by a wakeup preemption request; consumed when the target CPU next stops a task. */
static u32 wake_kick_pending;

static __always_inline struct bwb_trace_event *trace(u64 type, struct task_struct *p,
						    u64 flags)
{
	struct bwb_trace_event *event;

	if (!trace_enabled)
		return NULL;
	event = bpf_ringbuf_reserve(&trace_ring, sizeof(*event), 0);
	if (!event) {
		__sync_fetch_and_add(&trace_dropped, 1);
		return NULL;
	}
	__builtin_memset(event, 0, sizeof(*event));
	event->type = type;
	event->cpu = bpf_get_smp_processor_id();
	event->time_ns = bpf_ktime_get_ns();
	event->flags = flags;
	if (p) {
		event->tid = p->pid;
		event->birth_ns = p->start_boottime;
	}
	return event;
}

static __always_inline struct task_state *state_of(struct task_struct *p)
{
	return bpf_task_storage_get(&task_states, p, 0, 0);
}

static __always_inline struct boost_deadline *deadline_state(void)
{
	u32 key = 0;

	return bpf_map_lookup_elem(&boost_deadline_map, &key);
}

/* Both the timer and the deadline are owned by the target CPU. */
static int expire_boost(void *map, u32 *key, struct boost_deadline *deadline)
{
	struct bwb_trace_event *event;
	u64 now = bpf_ktime_get_ns();
	u64 due = deadline->deadline_ns;

	if (bpf_get_smp_processor_id() != (u32)target_cpu ||
	    current_episode != EPISODE_BOOST || !due || now < due)
		return 0;

	deadline->deadline_ns = 0;
	deadline_kicks++;
	event = trace(BWB_T_DEADLINE, NULL, 0);
	if (event) {
		event->field[0] = due;
		event->field[1] = now;
		bpf_ringbuf_submit(event, trace_submit_flags);
	}
	scx_bpf_kick_cpu(target_cpu, SCX_KICK_PREEMPT);
	return 0;
}

static __always_inline void arm_boost_deadline(struct task_state *state)
{
	struct boost_deadline *deadline = deadline_state();
	u64 remaining;
	int err;

	if (!deadline) {
		scx_bpf_error("missing boost deadline timer");
		return;
	}

	/* Wall time requests reevaluation. Only charge() spends CPU credit. */
	remaining = state->active_grant_ns > state->boost_service_in_grant_ns ?
		    state->active_grant_ns - state->boost_service_in_grant_ns : 1;
	deadline->deadline_ns = bpf_ktime_get_ns() + remaining;
	err = bpf_timer_start(&deadline->timer, deadline->deadline_ns,
			      BPF_F_TIMER_CPU_PIN | BPF_F_TIMER_ABS);
	if (err)
		scx_bpf_error("start boost deadline timer: %d", err);
}

static __always_inline bool valid_scope(struct task_struct *p)
{
	if (p->nr_cpus_allowed == 1 && p->static_prio == 120 &&
	    bpf_cpumask_test_cpu(target_cpu, p->cpus_ptr))
		return true;
	scx_bpf_error("task %d outside BWB scope (allowed CPUs=%d static priority=%d)",
		      p->pid, p->nr_cpus_allowed, p->static_prio);
	return false;
}

/* Charge service since the cursor to fair vtime and, for a boost path, the budget. */
static __always_inline bool charge_service(struct task_struct *p, struct task_state *state,
					   bool boost, bool residual)
{
	u64 before = state->runtime_cursor_ns, delta_ns;
	s64 *credit = 0;
	struct bwb_trace_event *event;

	if (boost && bwb_is_bounded(mode))
		credit = &budget.credit_ns;

	if (!bwb_charge(p->se.sum_exec_runtime, &state->runtime_cursor_ns,
			&state->vruntime_ns, credit)) {
		scx_bpf_error("invalid runtime for task %d", p->pid);
		return false;
	}
	delta_ns = state->runtime_cursor_ns - before;
	if (boost) {
		boost_service_ns += delta_ns;
		if (!residual)
			state->boost_service_in_grant_ns += delta_ns;
	} else {
		fair_service_ns += delta_ns;
	}
	if (residual) {
		residual_charges++;
		residual_ns += delta_ns;
	}
	if (delta_ns) {
		event = trace(BWB_T_CHARGE, p, (boost ? BWB_T_BOOST : 0) |
					      (residual ? BWB_T_RESIDUAL : 0));
		if (event) {
			event->field[0] = before;
			event->field[1] = state->runtime_cursor_ns;
			event->field[2] = state->vruntime_ns;
			event->credit_ns = budget.credit_ns;
			bpf_ringbuf_submit(event, trace_submit_flags);
		}
	}
	return true;
}

static __always_inline bool charge(struct task_struct *p, struct task_state *state)
{
	return charge_service(p, state, state->boosted, false);
}

/*
 * A task that blocks gets ops.stopping() from dequeue_task_scx() while it is still
 * rq->curr. If __schedule() then drops the rq lock for newidle balancing and another
 * CPU advances this rq's clock, update_curr_scx() charges that time to the task after
 * its last callback (decision D11). Commit it before the task is placed again, to the
 * path of the episode that produced it.
 */
static __always_inline bool charge_residual(struct task_struct *p, struct task_state *state)
{
	if (!state->ran || p->se.sum_exec_runtime == state->runtime_cursor_ns)
		return true;
	return charge_service(p, state, state->stopped_boosted, true);
}

static __always_inline void start_episode(struct task_struct *p, struct task_state *state,
					   bool boost, u64 path)
{
	struct bwb_trace_event *event;
	u64 flags = path | (boost ? BWB_T_BOOST : 0) |
		    (state->wake_opportunity ? BWB_T_ELIGIBLE : 0);

	if (path != BWB_T_CONTINUED) {
		state->active_grant_ns = state->pending_grant_ns;
		state->active_epoch_ns = state->pending_epoch_ns;
		state->boost_service_in_grant_ns = 0;
	}
	event = trace(BWB_T_RUN, p, flags);
	if (event) {
		event->field[0] = state->runtime_cursor_ns;
		event->field[1] = state->vruntime_ns;
		event->field[2] = state->active_grant_ns;
		event->field[3] = state->active_epoch_ns;
		event->field[4] = p->scx.slice;
		event->field[5] = 1; /* Kernel slice present in this trace. */
		event->credit_ns = budget.credit_ns;
		bpf_ringbuf_submit(event, trace_submit_flags);
	}
	state->boosted = boost;
	state->pending_boost = false;
	state->pending_grant_ns = 0;
	state->pending_epoch_ns = 0;
	state->wake_opportunity = false;
	state->ran = true;
	current_episode = boost ? EPISODE_BOOST : EPISODE_FAIR;
	if (boost && path != BWB_T_CONTINUED)
		boost_episodes++;
	if (boost)
		arm_boost_deadline(state);
}

static __always_inline bool can_request_preempt(void)
{
	struct bwb_budget snapshot;

	if (*(volatile u32 *)&current_episode != EPISODE_FAIR)
		return false;
	/* These samples are hints. Dispatch charges and refills authoritatively. */
	snapshot.epoch_start_ns = *(volatile u64 *)&budget.epoch_start_ns;
	snapshot.credit_ns = *(volatile s64 *)&budget.credit_ns;
	return bwb_may_request_preempt(mode, snapshot, bpf_ktime_get_ns(), period_ns,
				       budget_ns, grant_floor_ns);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(bwb_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	return bpf_task_storage_get(&task_states, p, 0,
				    BPF_LOCAL_STORAGE_GET_F_CREATE) ? 0 : -12;
}

void BPF_STRUCT_OPS(bwb_enable, struct task_struct *p)
{
	struct task_state *state = state_of(p);
	struct bwb_trace_event *event;

	if (!state) {
		scx_bpf_error("missing task state for %d", p->pid);
		return;
	}
	if (!valid_scope(p))
		return;
	*state = (struct task_state) {
		.vruntime_ns = *(volatile u64 *)&fair_floor_ns,
		.runtime_cursor_ns = p->se.sum_exec_runtime,
	};
	event = trace(BWB_T_ENABLE, p, 0);
	if (event) {
		event->field[0] = state->runtime_cursor_ns;
		event->field[1] = state->vruntime_ns;
		bpf_ringbuf_submit(event, trace_submit_flags);
	}
}

void BPF_STRUCT_OPS(bwb_quiescent, struct task_struct *p, u64 deq_flags)
{
	struct task_state *state = state_of(p);
	struct bwb_trace_event *event;

	if (state) {
		state->slept = (deq_flags & SCX_DEQ_SLEEP) != 0;
		if (state->slept) {
			state->active_grant_ns = 0;
			state->boosted = false;
			event = trace(BWB_T_SLEEP, p, 0);
			if (event)
				bpf_ringbuf_submit(event, trace_submit_flags);
		}
	}
}

void BPF_STRUCT_OPS(bwb_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_state *state = state_of(p);
	bool woke = false;
	u64 floor_ns = *(volatile u64 *)&fair_floor_ns;
	struct bwb_trace_event *event;

	if (!state) {
		scx_bpf_error("missing enqueue state for task %d", p->pid);
		return;
	}
	if (!valid_scope(p) || !charge_residual(p, state))
		return;

	if (enq_flags & SCX_ENQ_WAKEUP) {
		if (state->slept) {
			woke = true;
			state->wake_opportunity = true;
			state->vruntime_ns = bwb_sleeper_vruntime(
				state->vruntime_ns, floor_ns, slice_ns);
		}
		state->slept = false;
	}

	state->pending_boost = false;
	state->pending_grant_ns = 0;
	state->pending_epoch_ns = 0;
	state->active_grant_ns = 0;
	state->boosted = false;
	event = trace(BWB_T_ENQUEUE, p, (woke ? BWB_T_WAKEUP : 0) |
				       (state->wake_opportunity ? BWB_T_ELIGIBLE : 0));
	if (event) {
		event->field[0] = state->vruntime_ns;
		event->field[1] = floor_ns;
		bpf_ringbuf_submit(event, trace_submit_flags);
	}
	scx_bpf_dsq_insert_vtime(p, state->wake_opportunity ? WAKE_DSQ : ORDINARY_DSQ,
				slice_ns, state->vruntime_ns, enq_flags);
	if (woke && can_request_preempt()) {
		__sync_fetch_and_add(&preempt_requests, 1);
		*(volatile u32 *)&wake_kick_pending = 1;
		scx_bpf_kick_cpu(target_cpu, SCX_KICK_PREEMPT);
	} else if (enq_flags & SCX_ENQ_LAST) {
		scx_bpf_kick_cpu(target_cpu, 0);
	} else {
		scx_bpf_kick_cpu(target_cpu, SCX_KICK_IDLE);
	}
}

void BPF_STRUCT_OPS(bwb_running, struct task_struct *p)
{
	struct task_state *state = state_of(p);

	if (!state || bpf_get_smp_processor_id() != (u32)target_cpu) {
		scx_bpf_error("unexpected running task %d", p->pid);
		return;
	}
	/*
	 * Every earlier episode was charged at stopping or retention, and its residual
	 * at enqueue, so a task that already ran should show no new service here.
	 * Count rather than hide a gap.
	 * The first run after enrollment may include the launcher's own service.
	 */
	if (state->ran && p->se.sum_exec_runtime != state->runtime_cursor_ns) {
		unaccounted_gaps++;
		if (p->se.sum_exec_runtime > state->runtime_cursor_ns)
			unaccounted_ns += p->se.sum_exec_runtime - state->runtime_cursor_ns;
	}
	state->runtime_cursor_ns = p->se.sum_exec_runtime;
	if (!state->pending_grant_ns && state->active_grant_ns)
		start_episode(p, state, state->boosted, BWB_T_CONTINUED);
	else
		start_episode(p, state, state->pending_boost && state->wake_opportunity, 0);
	run_callbacks++;
}

void BPF_STRUCT_OPS(bwb_stopping, struct task_struct *p, bool runnable)
{
	struct task_state *state = state_of(p);
	struct bwb_trace_event *event;
	u64 flags = 0;

	if (!state || bpf_get_smp_processor_id() != (u32)target_cpu) {
		scx_bpf_error("unexpected stopping task %d", p->pid);
		return;
	}
	charge(p, state);
	state->stopped_boosted = state->boosted;
	if (state->boosted) {
		struct boost_deadline *deadline = deadline_state();

		if (deadline)
			deadline->deadline_ns = 0;
	}
	/* The core otherwise preserves an interrupted grant on the local DSQ. */
	if (runnable && p->scx.slice) {
		p->scx.slice = 0;
		interrupted_slices++;
		flags = BWB_T_INTERRUPTED;
	}
	/*
	 * A still-runnable fair episode ending while a wakeup request is pending is
	 * attributed to that request. A concurrent slice expiry is indistinguishable.
	 */
	if (wake_kick_pending) {
		if (runnable && current_episode == EPISODE_FAIR) {
			wake_preemptions++;
			flags |= BWB_T_WAKE_PREEMPT;
		}
		wake_kick_pending = 0;
	}
	event = trace(BWB_T_STOP, p, flags);
	if (event)
		bpf_ringbuf_submit(event, trace_submit_flags);
	current_episode = EPISODE_IDLE;
}

static __always_inline void advance_floor(u64 vruntime_ns)
{
	if (vruntime_ns > fair_floor_ns)
		fair_floor_ns = vruntime_ns;
}

static __always_inline void record_decision(struct task_struct *chosen,
	struct bwb_decision decision, struct bwb_candidate a,
	struct bwb_candidate b, struct bwb_candidate retained, bool competition,
	u64 queued_tids, u64 prev_tid, u64 period_left_ns)
{
	struct bwb_trace_event *event;
	u64 flags = (decision.boosted ? BWB_T_BOOST : 0) |
		    (competition ? BWB_T_COMPETITION : 0) |
		    (retained.wake_opportunity ? BWB_T_ELIGIBLE : 0);

	if (decision.selected != decision.fair)
		changed_candidates++;
	event = trace(BWB_T_DECISION, chosen, flags);
	if (!event)
		return;
	event->credit_ns = budget.credit_ns;
	event->field[0] = a.vruntime_ns;
	event->field[1] = b.vruntime_ns;
	event->field[2] = retained.vruntime_ns;
	event->field[3] = decision.slice_ns;
	event->field[4] = budget.epoch_start_ns;
	event->field[5] = period_left_ns;
	event->field[6] = decision.selected;
	event->field[7] = decision.fair;
	event->field[8] = queued_tids;
	event->field[9] = prev_tid;
	bpf_ringbuf_submit(event, trace_submit_flags);
}

static __always_inline bool replenish(u64 *period_left_ns)
{
	u64 now = bpf_ktime_get_ns(), old_epoch = budget.epoch_start_ns;
	s64 old_credit = budget.credit_ns;
	struct bwb_trace_event *event;

	if (!bwb_refill(&budget, now, period_ns, budget_ns)) {
		scx_bpf_error("invalid budget state");
		return false;
	}
	*period_left_ns = period_ns - (now - budget.epoch_start_ns);
	if (old_epoch != budget.epoch_start_ns) {
		event = trace(BWB_T_REFILL, NULL, 0);
		if (event) {
			event->field[0] = old_epoch;
			event->field[1] = budget.epoch_start_ns;
			event->field[2] = now;
			event->field[3] = (u64)old_credit;
			event->credit_ns = budget.credit_ns;
			bpf_ringbuf_submit(event, trace_submit_flags);
		}
	}
	return true;
}

/* Keep both iterators alive so a move refers to the task actually compared. */
static __always_inline bool dispatch_task(struct task_struct *prev)
{
	struct bpf_iter_scx_dsq ordinary_it, wake_it;
	struct task_struct *ordinary, *wake;
	struct bwb_candidate a = {}, b = {}, retained = {};
	struct task_state *prev_state = 0;
	struct bwb_decision decision;
	struct task_state *chosen_state;
	struct task_struct *chosen;
	u64 queued_tids = 0, prev_tid = 0;
	u64 period_left_ns = 0;
	bool competition;
	bool selected = true;

	if (prev && (prev->scx.flags & SCX_TASK_QUEUED)) {
		prev_state = state_of(prev);
		if (!prev_state) {
			scx_bpf_error("missing retained state for task %d", prev->pid);
			return true;
		}
		if (!charge(prev, prev_state))
			return true;
		retained.present = true;
		retained.vruntime_ns = prev_state->vruntime_ns;
		retained.wake_opportunity = prev_state->wake_opportunity;
		prev_tid = prev->pid;
	}
	if (bwb_is_bounded(mode) && !replenish(&period_left_ns))
		return true;

	bpf_iter_scx_dsq_new(&ordinary_it, ORDINARY_DSQ, 0);
	bpf_iter_scx_dsq_new(&wake_it, WAKE_DSQ, 0);
	ordinary = bpf_iter_scx_dsq_next(&ordinary_it);
	wake = bpf_iter_scx_dsq_next(&wake_it);
	if (ordinary) {
		a.present = true;
		a.vruntime_ns = ordinary->scx.dsq_vtime;
		queued_tids = (u32)ordinary->pid;
	}
	if (wake) {
		b.present = true;
		b.vruntime_ns = wake->scx.dsq_vtime;
		queued_tids |= (u64)(u32)wake->pid << 32;
	}

	competition = (a.present && b.present) ||
		      (retained.present && (a.present || b.present)) ||
		      (b.present && scx_bpf_dsq_nr_queued(WAKE_DSQ) > 1);
	decision = bwb_choose(a, b, retained, competition, mode, slice_ns,
			      budget.credit_ns, period_left_ns, grant_floor_ns);
	switch (decision.selected) {
	case BWB_PREVIOUS:
		if (prev && prev_state) {
			record_decision(prev, decision, a, b, retained, competition,
					queued_tids, prev_tid, period_left_ns);
			prev->scx.slice = decision.slice_ns;
			prev_state->pending_grant_ns = decision.slice_ns;
			prev_state->pending_epoch_ns = budget.epoch_start_ns;
			start_episode(prev, prev_state, decision.boosted, BWB_T_RETAINED);
			if (!decision.boosted)
				advance_floor(retained.vruntime_ns);
			retained_decisions++;
			/* A wakeup request that kept the same task did not cause a switch. */
			if (wake_kick_pending) {
				wake_kicks_retained++;
				wake_kick_pending = 0;
			}
		}
		break;
	case BWB_ORDINARY_HEAD:
	case BWB_WAKE_HEAD:
		chosen = decision.selected == BWB_WAKE_HEAD ? wake : ordinary;
		if (!chosen) {
			selected = false;
			break;
		}
		chosen_state = state_of(chosen);
		if (!chosen_state) {
			scx_bpf_error("missing queued task state");
			break;
		}
		if (decision.selected == BWB_WAKE_HEAD) {
			scx_bpf_dsq_move_set_slice(&wake_it, decision.slice_ns);
			selected = scx_bpf_dsq_move(&wake_it, chosen, SCX_DSQ_LOCAL, 0);
		} else {
			selected = scx_bpf_dsq_move(&ordinary_it, chosen, SCX_DSQ_LOCAL, 0);
		}
		if (!selected)
			break;
		chosen_state->pending_boost = decision.boosted;
		chosen_state->pending_grant_ns = decision.slice_ns;
		chosen_state->pending_epoch_ns = budget.epoch_start_ns;
		record_decision(chosen, decision, a, b, retained, competition,
				queued_tids, prev_tid, period_left_ns);
		if (!decision.boosted)
			advance_floor(decision.selected == BWB_WAKE_HEAD ?
				      b.vruntime_ns : a.vruntime_ns);
		break;
	default:
		break;
	}

	bpf_iter_scx_dsq_destroy(&wake_it);
	bpf_iter_scx_dsq_destroy(&ordinary_it);
	return selected;
}

void BPF_STRUCT_OPS(bwb_dispatch, s32 cpu, struct task_struct *prev)
{
	if (cpu != target_cpu)
		return;
	if (dispatch_task(prev))
		return;

	failed_moves++;
	if (!dispatch_task(prev)) {
		failed_moves++;
		scx_bpf_error("repeated failure to move the selected DSQ task");
	}
}

s32 BPF_STRUCT_OPS_SLEEPABLE(bwb_init)
{
	s32 err = scx_bpf_create_dsq(ORDINARY_DSQ, -1);

	if (err)
		return err;
	if (bwb_prefers_wakeups(mode)) {
		struct boost_deadline *deadline = deadline_state();

		if (!deadline)
			return -2;
		/* CLOCK_MONOTONIC is 1 in the Linux clock ABI. */
		err = bpf_timer_init(&deadline->timer, &boost_deadline_map, 1);
		if (err)
			return err;
		err = bpf_timer_set_callback(&deadline->timer, expire_boost);
		if (err)
			return err;
	}
	if (bwb_is_bounded(mode)) {
		budget.epoch_start_ns = bpf_ktime_get_ns();
		budget.credit_ns = (s64)budget_ns;
	}
	return scx_bpf_create_dsq(WAKE_DSQ, -1);
}

void BPF_STRUCT_OPS(bwb_exit, struct scx_exit_info *ei)
{
	if (bwb_prefers_wakeups(mode)) {
		struct boost_deadline *deadline = deadline_state();

		/* Drain the timer before another scheduler can attach. */
		if (deadline)
			bpf_timer_cancel(&deadline->timer);
	}
	bpf_probe_read_kernel_str(exit_reason, sizeof(exit_reason), ei->reason);
	bpf_probe_read_kernel_str(exit_message, sizeof(exit_message), ei->msg);
	exit_kind = ei->kind;
}

SEC(".struct_ops.link")
struct sched_ext_ops bwb_ops = {
	.init_task = (void *)bwb_init_task,
	.enable = (void *)bwb_enable,
	.quiescent = (void *)bwb_quiescent,
	.enqueue = (void *)bwb_enqueue,
	.running = (void *)bwb_running,
	.stopping = (void *)bwb_stopping,
	.dispatch = (void *)bwb_dispatch,
	.init = (void *)bwb_init,
	.exit = (void *)bwb_exit,
	.flags = SCX_OPS_SWITCH_PARTIAL | SCX_OPS_ENQ_EXITING |
		 SCX_OPS_ENQ_MIGRATION_DISABLED | SCX_OPS_ENQ_LAST,
	.dispatch_max_batch = 1,
	.name = "bwb",
};

char LICENSE[] SEC("license") = "GPL";
