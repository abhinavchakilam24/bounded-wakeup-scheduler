// SPDX-License-Identifier: GPL-2.0
/*
 * The per-core policy of FreeBSD 11.1 ULE (sys/kern/sched_ule.c, releng/11.1) as a
 * sched_ext scheduler, so that it runs in the same kernel as BWB. Ported: run/sleep
 * history and the interactivity score, interactive priorities served strictly before
 * batch ones, the 64-slot timeshare calendar with tdq_idx/tdq_ridx, stathz slices
 * that shrink with load, fork inheritance, sched_setpreempt(), and sched_relinquish().
 * Not ported: placement and balancing (one CPU), nice values, kernel and interrupt
 * threads, and returning an exiting child's runtime to its parent.
 *
 * Interactive threads share one DSQ keyed (run queue << 32 | arrival), so each run
 * queue is FIFO and better queues come first. Batch threads use one FIFO DSQ per
 * calendar slot. Run and sleep history follow FreeBSD's tick units (ule_policy.h).
 *
 * Derived from sched_ule.c: Copyright (c) 2002-2007, Jeffrey Roberson
 * <jeff@freebsd.org>, distributed under the BSD-2-Clause notice reproduced in full in
 * ule_policy.h.
 */
#include <scx/common.bpf.h>

#include "model_common.bpf.h"
#include "ule_policy.h"

#define REALTIME_DSQ 0
#define TIMESHARE_DSQ(slot) (1 + (u64)(slot))
#define NR_DSQS (1 + ULE_RQ_NQS)
/* A backstop only: the emulated stat clock ends slices of up to 12 ticks (~94 ms). */
#define ULE_BACKSTOP_SLICE_NS 250000000ULL
#define TRACE_INTERVAL_NS 100000000ULL

struct task_state {
	struct model_task model;
	struct ule_sched sched;
	s32 priority;		/* td_priority */
	s32 slice_ticks;	/* ts_slice: stat ticks used */
	s32 slptick;		/* td_slptick: hz tick at sleep, 0 while awake */
	u64 trace_ns;
	bool forked;
	bool woken;		/* sched_add() from a wakeup or fork: check preemption */
};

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

const volatile bool trace_enabled;
const volatile u64 trace_submit_flags;
u64 trace_dropped;

/* All state below changes only in callbacks holding the target CPU's runqueue lock. */
static u32 tdq_idx, tdq_ridx;
static u32 sysload;		/* runnable managed threads, the running one included */
static u64 arrival_seq;
static u64 next_stat_ns;
static s32 running_pid;
static s32 running_priority = ULE_PRI_MAX_TIMESHARE;

static __always_inline struct task_state *state_of(struct task_struct *p)
{
	return bpf_task_storage_get(&task_states, p, 0, 0);
}

static __always_inline struct model_task *model_task_of(struct task_struct *p)
{
	struct task_state *s = state_of(p);

	return s ? &s->model : NULL;
}

/* FreeBSD's ticks counter at hz = 1000. */
static __always_inline s32 now_ticks(void)
{
	return (s32)(bpf_ktime_get_ns() / ULE_NS_PER_TICK);
}

static __always_inline void trace(struct task_struct *p, struct task_state *s)
{
	struct ule_trace_event *event;
	u64 now = bpf_ktime_get_ns();

	if (!trace_enabled || now - s->trace_ns < TRACE_INTERVAL_NS)
		return;
	s->trace_ns = now;
	event = bpf_ringbuf_reserve(&trace_ring, sizeof(*event), 0);
	if (!event) {
		trace_dropped++;
		return;
	}
	event->time_ns = now;
	event->pid = p->pid;
	event->score = ule_interact_score(&s->sched);
	event->priority = s->priority;
	event->runtime = s->sched.runtime;
	event->slptime = s->sched.slptime;
	bpf_ringbuf_submit(event, trace_submit_flags);
}

/* Actual service since the last charge, in ts_runtime units. */
static __always_inline bool charge(struct task_struct *p, struct task_state *s)
{
	u64 delta_ns;

	if (!model_charge(p, &s->model, &delta_ns))
		return false;
	s->sched.runtime += ule_service_units(delta_ns);
	return true;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(ule_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	struct task_state *s = bpf_task_storage_get(&task_states, p, 0,
						     BPF_LOCAL_STORAGE_GET_F_CREATE);
	struct task_struct *parent;
	struct task_state *ps;

	if (!s)
		return -12;
	if (!args->fork)
		return 0;
	parent = bpf_get_current_task_btf();
	ps = bpf_task_storage_get(&task_states, parent, 0, 0);
	if (!ps || !ps->model.ran)
		return 0;
	/* sched_fork_thread(): a new thread inherits its creator's history and CPU use. */
	if (p->tgid != parent->tgid)
		ule_pctcpu_update(&ps->sched, now_ticks(), true);
	s->sched = ps->sched;
	s->slice_ticks = ule_slice(sysload) - ULE_SLICE_MIN;
	s->forked = true;
	/* sched_fork(): a new process keeps less history, and the parent pays a tick. */
	if (p->tgid != parent->tgid) {
		ule_interact_fork(&s->sched);
		ps->sched.runtime += ULE_TICKINCR;
		ule_interact_update(&ps->sched);
		ps->priority = ule_priority(&ps->sched);
	}
	return 0;
}

void BPF_STRUCT_OPS(ule_enable, struct task_struct *p)
{
	struct task_state *s = state_of(p);
	s32 now = now_ticks();

	if (!s) {
		scx_bpf_error("missing task state for %d", p->pid);
		return;
	}
	if (!model_valid_scope(p))
		return;
	model_enable(p, &s->model);
	/* A thread entering the class through enroll starts with no history: score 0. */
	if (!s->forked) {
		s->sched.runtime = 0;
		s->sched.slptime = 0;
		s->sched.ticks = 0;
		s->sched.ltick = now;
		s->sched.ftick = now;
		s->slice_ticks = 0;
	}
	s->priority = ule_priority(&s->sched);
	s->woken = s->forked;
}

void BPF_STRUCT_OPS(ule_runnable, struct task_struct *p, u64 enq_flags)
{
	struct task_state *s = state_of(p);
	s32 slptick, now = now_ticks();
	u64 residual_ns;

	sysload++;
	if (!s || !model_charge_residual(p, &s->model, &residual_ns))
		return;
	s->sched.runtime += ule_service_units(residual_ns);
	if (!(enq_flags & SCX_ENQ_WAKEUP))
		return;
	/* sched_wakeup(): sleep counts only if it spanned a tick boundary. */
	slptick = s->slptick;
	s->slptick = 0;
	if (slptick && slptick != now) {
		s->sched.slptime += (u32)(now - slptick) << ULE_TICK_SHIFT;
		ule_interact_update(&s->sched);
		ule_pctcpu_update(&s->sched, now, false);
	}
	s->slice_ticks = 0;
	s->woken = true;
	trace(p, s);
}

void BPF_STRUCT_OPS(ule_quiescent, struct task_struct *p, u64 deq_flags)
{
	struct task_state *s = state_of(p);

	if (sysload)
		sysload--;
	/* sched_sleep() */
	if (s && (deq_flags & SCX_DEQ_SLEEP))
		s->slptick = now_ticks();
}

/* sched_add(): recompute the priority, queue the thread, then sched_setpreempt(). */
void BPF_STRUCT_OPS(ule_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_state *s = state_of(p);
	s32 pri;

	if (!s) {
		scx_bpf_error("missing enqueue state for task %d", p->pid);
		return;
	}
	if (!model_valid_scope(p))
		return;
	s->priority = ule_priority(&s->sched);
	pri = s->priority;
	model_queued(&s->model);
	if (ule_interactive(pri))
		scx_bpf_dsq_insert_vtime(p, REALTIME_DSQ, ULE_BACKSTOP_SLICE_NS,
					 ((u64)ule_realtime_queue(pri) << 32) |
					 (u32)arrival_seq++, enq_flags);
	else
		scx_bpf_dsq_insert(p, TIMESHARE_DSQ(ule_timeshare_slot(pri, tdq_idx, tdq_ridx)),
				   ULE_BACKSTOP_SLICE_NS, enq_flags);
	/*
	 * A strictly better priority sets TDF_NEEDRESCHED on the running thread, which
	 * switches at its next return to user mode. Kernel-level preemption (owepreempt)
	 * needs priorities at or below PRI_MIN_KERN and never applies to these threads.
	 */
	if (s->woken) {
		s->woken = false;
		if (running_pid && pri < running_priority) {
			counters.preempt_kicks++;
			scx_bpf_kick_cpu(target_cpu, SCX_KICK_PREEMPT);
			return;
		}
	}
	model_kick(enq_flags);
}

/* Position of a calendar slot in runq_choose_from() order, starting at tdq_ridx. */
static __always_inline u32 scan_position(u32 slot)
{
	return (slot + ULE_RQ_NQS - tdq_ridx) % ULE_RQ_NQS;
}

static __always_inline bool move_head(u64 dsq_id)
{
	struct task_struct *p;
	bool moved = false;

	bpf_for_each(scx_dsq, p, dsq_id, 0) {
		scx_bpf_dsq_move_set_slice(BPF_FOR_EACH_ITER, ULE_BACKSTOP_SLICE_NS);
		moved = scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p, SCX_DSQ_LOCAL, 0);
		break;
	}
	return moved;
}

/* A thread left this timeshare slot to run. */
static __always_inline void drained(u32 slot)
{
	ule_drain_index(tdq_idx, &tdq_ridx, slot,
			scx_bpf_dsq_nr_queued(TIMESHARE_DSQ(slot)) <= 0);
}

static __always_inline bool realtime_head(u32 *queue)
{
	struct task_struct *p;
	bool found = false;

	bpf_for_each(scx_dsq, p, REALTIME_DSQ, 0) {
		*queue = (u32)(p->scx.dsq_vtime >> 32);
		found = true;
		break;
	}
	return found;
}

/*
 * tdq_choose() after sched_switch() put a still-runnable previous thread back at the
 * tail of its queue: it runs again only if no queued thread is ahead of that position.
 */
static __always_inline bool dispatch_task(struct task_struct *prev)
{
	struct task_state *ps = NULL;
	u32 queue = 0, slot = 0, position = ULE_RQ_NQS, i;
	bool realtime, timeshare = false, keep = false;

	if (prev && (prev->scx.flags & SCX_TASK_QUEUED) && (ps = state_of(prev)) &&
	    ps->model.ran) {
		if (!charge(prev, ps))
			return true;
	} else {
		ps = NULL;
	}
	realtime = realtime_head(&queue);
	if (!realtime) {
		bpf_for(i, 0, ULE_RQ_NQS) {
			if (scx_bpf_dsq_nr_queued(TIMESHARE_DSQ((tdq_ridx + i) % ULE_RQ_NQS)) > 0) {
				slot = (tdq_ridx + i) % ULE_RQ_NQS;
				timeshare = true;
				break;
			}
		}
		position = scan_position(slot);
	}
	if (ps) {
		s32 pri = ps->priority;

		if (ule_interactive(pri))
			keep = !realtime || ule_realtime_queue(pri) < queue;
		else
			keep = !realtime && (!timeshare ||
				scan_position(ule_timeshare_slot(pri, tdq_idx, tdq_ridx)) < position);
	}
	if (keep) {
		prev->scx.slice = ULE_BACKSTOP_SLICE_NS;
		counters.decisions++;
		counters.retained++;
		if (ule_interactive(ps->priority)) {
			counters.interactive_picks++;
		} else {
			/* FreeBSD queues the thread and takes it straight off again. */
			drained(ule_timeshare_slot(ps->priority, tdq_idx, tdq_ridx));
			counters.batch_picks++;
		}
		return true;
	}
	if (!realtime && !timeshare)
		return true;
	if (!move_head(realtime ? REALTIME_DSQ : TIMESHARE_DSQ(slot)))
		return false;
	counters.decisions++;
	if (realtime) {
		counters.interactive_picks++;
	} else {
		drained(slot);
		counters.batch_picks++;
	}
	return true;
}

/* The starvation guard over every run queue, at most once per scan interval. */
static __always_inline bool guard(void)
{
	u32 i;

	if (!model_guard_due())
		return false;
	if (model_guard_move(REALTIME_DSQ, false))
		return true;
	bpf_for(i, 0, ULE_RQ_NQS) {
		if (model_guard_move(TIMESHARE_DSQ(i), true)) {
			drained(i);
			return true;
		}
	}
	model_guard_done();
	return false;
}

void BPF_STRUCT_OPS(ule_dispatch, s32 cpu, struct task_struct *prev)
{
	if (cpu != target_cpu)
		return;
	if (guard()) {
		counters.decisions++;
		return;
	}
	if (dispatch_task(prev))
		return;
	counters.failed_moves++;
	if (!dispatch_task(prev)) {
		counters.failed_moves++;
		scx_bpf_error("repeated failure to move the selected DSQ task");
	}
}

void BPF_STRUCT_OPS(ule_running, struct task_struct *p)
{
	struct task_state *s = state_of(p);

	if (!s || bpf_get_smp_processor_id() != (u32)target_cpu) {
		scx_bpf_error("unexpected running task %d", p->pid);
		return;
	}
	model_running(p, &s->model);
	running_pid = p->pid;
	running_priority = s->priority;
	/* sched_switch() updates the incoming thread's CPU-use window without running time. */
	ule_pctcpu_update(&s->sched, now_ticks(), false);
}

void BPF_STRUCT_OPS(ule_stopping, struct task_struct *p, bool runnable)
{
	struct task_state *s = state_of(p);

	if (!s || bpf_get_smp_processor_id() != (u32)target_cpu) {
		scx_bpf_error("unexpected stopping task %d", p->pid);
		return;
	}
	charge(p, s);
	ule_pctcpu_update(&s->sched, now_ticks(), true);
	if (running_pid == p->pid)
		running_pid = 0;
	if (runnable && p->scx.slice)
		p->scx.slice = 0;
}

/*
 * sched_clock() at stathz (127 Hz) on top of the 1 kHz tick: the calendar index moves
 * once per stat tick, including ticks that passed while no managed thread ran.
 */
void BPF_STRUCT_OPS(ule_tick, struct task_struct *p)
{
	struct task_state *s = state_of(p);
	u64 now = bpf_ktime_get_ns();
	bool stat_tick = false;
	u32 i;

	if (!s || p->pid != running_pid)
		return;
	if (!next_stat_ns)
		next_stat_ns = now + ULE_NS_PER_STATTICK;
	bpf_for(i, 0, ULE_RQ_NQS) {
		if (now < next_stat_ns)
			break;
		ule_advance_index(&tdq_idx, &tdq_ridx,
				  scx_bpf_dsq_nr_queued(TIMESHARE_DSQ(tdq_ridx)) <= 0);
		next_stat_ns += ULE_NS_PER_STATTICK;
		stat_tick = true;
	}
	/* More than 64 stat ticks behind: the calendar has wrapped, so skip the rest. */
	if (now >= next_stat_ns)
		next_stat_ns = now + ULE_NS_PER_STATTICK;
	if (!stat_tick || !charge(p, s))
		return;
	if (ule_stat_tick(&s->sched, &s->slice_ticks, now_ticks(), sysload))
		p->scx.slice = 0;
	s->priority = ule_priority(&s->sched);
	running_priority = s->priority;
	trace(p, s);
}

/*
 * sched_yield() is sched_relinquish(): switch, requeueing at the thread's own priority.
 * Only FreeBSD's separate yield(2) drops to PRI_MAX_TIMESHARE. With ops.yield defined,
 * the core no longer ends the slice itself.
 */
bool BPF_STRUCT_OPS(ule_yield, struct task_struct *from, struct task_struct *to)
{
	from->scx.slice = 0;
	return false;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(ule_init)
{
	u32 i;
	s32 err;

	bpf_for(i, 0, NR_DSQS) {
		err = scx_bpf_create_dsq(i, -1);
		if (err)
			return err;
	}
	return 0;
}

void BPF_STRUCT_OPS(ule_exit, struct scx_exit_info *ei)
{
	model_exit(ei);
}

SEC(".struct_ops.link")
struct sched_ext_ops ule_ops = {
	.init_task = (void *)ule_init_task,
	.enable = (void *)ule_enable,
	.runnable = (void *)ule_runnable,
	.quiescent = (void *)ule_quiescent,
	.enqueue = (void *)ule_enqueue,
	.dispatch = (void *)ule_dispatch,
	.running = (void *)ule_running,
	.stopping = (void *)ule_stopping,
	.tick = (void *)ule_tick,
	.yield = (void *)ule_yield,
	.init = (void *)ule_init,
	.exit = (void *)ule_exit,
	.flags = SCX_OPS_SWITCH_PARTIAL | SCX_OPS_ENQ_EXITING |
		 SCX_OPS_ENQ_MIGRATION_DISABLED | SCX_OPS_ENQ_LAST,
	.timeout_ms = 30000,
	.dispatch_max_batch = 1,
	.name = "ule",
};

char LICENSE[] SEC("license") = "GPL";
