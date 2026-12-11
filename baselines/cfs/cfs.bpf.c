// SPDX-License-Identifier: GPL-2.0
/*
 * The per-core policy of Linux 4.9 CFS (kernel/sched/fair.c, tag v4.9) as a sched_ext
 * scheduler, so that it runs in the same kernel as BWB. Ported: two levels of fairness
 * (cgroup, then task) with equal nice-0 weights, sched_slice(), START_DEBIT and gentle
 * sleeper placement, check_preempt_wakeup(), check_preempt_tick(), min_vruntime, and
 * the last and skip buddies. Not ported: placement and load balancing (one CPU),
 * nice weights, bandwidth control. docs/same-kernel-schedulers.md lists the choices.
 *
 * Each group has a vtime-ordered DSQ whose id is its slot. The running task is not in
 * a DSQ (sched_ext removes it), so dispatch compares the retained previous task
 * explicitly, as CFS compares curr with the leftmost entity.
 */
#include <scx/common.bpf.h>

#include "model_common.bpf.h"
#include "cfs_policy.h"

#define MAX_GROUPS 32
/* A backstop only: check_preempt_tick() at each tick ends the slice. */
#define CFS_SLICE_NS SCX_SLICE_DFL
/* Origin far from zero, so placement behind min_vruntime never wraps. The tunables are
 * recomputed from online_cpus where used: clang splits a static struct global into
 * scalars whose BTF the kernel rejects. */
#define VRUNTIME_BASE (1ULL << 40)
/* Positions searched for a buddy in a group's queue. */
#define BUDDY_SCAN 32
#define NO_GROUP MAX_GROUPS

struct task_state {
	struct model_task model;
	u64 vruntime_ns;
	u64 pick_runtime_ns;	/* prev_sum_exec_runtime: service when last picked */
	u64 fork_vruntime_ns;	/* the parent's vruntime at fork */
	u64 fork_cgroup_id;	/* cgroup given at fork; p->cgroups is not yet the child's own */
	u32 group;
	bool forked;
	bool slept;
	bool woken;		/* placed as a waker; enqueue checks wakeup preemption */
};

struct group_state {
	u64 cgroup_id;
	u64 vruntime_ns;	/* the group entity in the root queue */
	u64 min_vruntime_ns;	/* floor of the group's own queue */
	u64 sum_exec_ns;
	u64 pick_sum_ns;	/* sum_exec_ns when the group entity was last picked */
	u32 nr_runnable;	/* runnable tasks, the running one included */
	bool used;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_state);
} task_states SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_GROUPS);
	__type(key, u64);
	__type(value, u32);
} cgroup_slots SEC(".maps");

const volatile u64 online_cpus = 1;
const volatile bool group_by_cgroup;

static struct group_state groups[MAX_GROUPS];
/* All state below changes only in callbacks holding the target CPU's runqueue lock. */
static u64 root_min_vruntime_ns = VRUNTIME_BASE;
static u32 slots_used;
static s32 running_pid;
/* Groups with a runnable task: the root queue's nr_running. */
static u32 nr_groups_runnable;
static u32 running_group = NO_GROUP;
static s32 last_pid, skip_pid;

static __always_inline struct task_state *state_of(struct task_struct *p)
{
	return bpf_task_storage_get(&task_states, p, 0, 0);
}

static __always_inline struct model_task *model_task_of(struct task_struct *p)
{
	struct task_state *s = state_of(p);

	return s ? &s->model : NULL;
}

static __always_inline struct group_state *group_at(u32 g)
{
	if (g >= MAX_GROUPS) {
		scx_bpf_error("invalid group slot %u", g);
		return NULL;
	}
	return &groups[g];
}

static __always_inline void init_group(u32 g, u64 cgroup_id)
{
	struct group_state *group = group_at(g);

	if (!group)
		return;
	group->cgroup_id = cgroup_id;
	group->vruntime_ns = root_min_vruntime_ns;
	group->min_vruntime_ns = VRUNTIME_BASE;
	group->used = true;
}

/*
 * The slot of the task's cgroup v2 group, allocated on first use. A forked task uses
 * the cgroup from init_task: at enable its css_set may still be the root's.
 */
static __always_inline s32 group_slot(struct task_struct *p, struct task_state *s)
{
	u64 id;
	u32 *slot, fresh;

	if (!group_by_cgroup)
		return 0;
	id = s->fork_cgroup_id ? s->fork_cgroup_id : BPF_CORE_READ(p, cgroups, dfl_cgrp, kn, id);
	slot = bpf_map_lookup_elem(&cgroup_slots, &id);
	if (slot)
		return (s32)*slot;
	fresh = slots_used++;
	if (fresh >= MAX_GROUPS) {
		scx_bpf_error("more than %d cgroups", MAX_GROUPS);
		return -1;
	}
	if (bpf_map_update_elem(&cgroup_slots, &id, &fresh, BPF_NOEXIST)) {
		scx_bpf_error("cannot record cgroup %llu", id);
		return -1;
	}
	init_group(fresh, id);
	return (s32)fresh;
}

/* Service the running task has received since it was last charged (update_curr()). */
static __always_inline u64 pending_service(struct task_struct *p, struct task_state *s)
{
	return p->se.sum_exec_runtime > s->model.runtime_cursor_ns ?
	       p->se.sum_exec_runtime - s->model.runtime_cursor_ns : 0;
}

/* Live vruntimes of the running managed task and of its group. */
static __always_inline bool running_vruntime(u64 *task_ns, u64 *group_ns, u32 *group)
{
	struct task_struct *curr;
	struct task_state *s;
	struct group_state *g;
	u64 pending;

	if (!running_pid)
		return false;
	curr = __COMPAT_scx_bpf_cpu_curr(target_cpu);
	if (!curr || curr->pid != running_pid)
		return false;
	s = state_of(curr);
	if (!s || !(g = group_at(s->group)))
		return false;
	pending = pending_service(curr, s);
	*task_ns = s->vruntime_ns + pending;
	*group_ns = g->vruntime_ns + pending;
	*group = s->group;
	return true;
}

/* update_curr(): nice-0 entities advance vruntime by actual service at both levels. */
static __always_inline void account(struct task_state *s, struct group_state *g, u64 delta_ns)
{
	s->vruntime_ns += delta_ns;
	g->vruntime_ns += delta_ns;
	g->sum_exec_ns += delta_ns;
}

static __always_inline bool charge(struct task_struct *p, struct task_state *s)
{
	struct group_state *g = group_at(s->group);
	u64 delta_ns;

	if (!g || !model_charge(p, &s->model, &delta_ns))
		return false;
	account(s, g, delta_ns);
	return true;
}

/* The first two tasks of a group's queue, in vruntime order. */
static __always_inline u32 queue_heads(u32 g, u64 *vruntime, s32 *pid)
{
	struct task_struct *p;
	u32 n = 0;

	bpf_for_each(scx_dsq, p, g, 0) {
		if (n >= 2)
			break;
		vruntime[n] = p->scx.dsq_vtime;
		pid[n] = p->pid;
		n++;
	}
	return n;
}

/*
 * update_min_vruntime() for group g's queue and for the root queue. Only the queue an
 * operation touches can move its floor, so one group is updated per call.
 */
static __always_inline void update_mins(u32 g)
{
	u64 curr_ns = 0, curr_group_ns = 0, head_ns[2] = {}, left_ns = 0;
	u32 other, curr_group = NO_GROUP;
	s32 head_pid[2] = {};
	bool curr, has_left = false, queued;

	curr = running_vruntime(&curr_ns, &curr_group_ns, &curr_group);
	if (g < MAX_GROUPS && groups[g].used) {
		queued = queue_heads(g, head_ns, head_pid) > 0;
		groups[g].min_vruntime_ns = cfs_update_min(groups[g].min_vruntime_ns,
							   curr && curr_group == g, curr_ns,
							   queued, head_ns[0]);
	}
	/*
	 * The running group's entity is curr, not part of the root queue. Open-coded
	 * iterators keep these scans verifiable: they carry only values loaded from memory.
	 */
	bpf_for(other, 0, MAX_GROUPS) {
		if ((curr && curr_group == other) || scx_bpf_dsq_nr_queued(other) <= 0)
			continue;
		if (!has_left || cfs_before(groups[other].vruntime_ns, left_ns))
			left_ns = groups[other].vruntime_ns;
		has_left = true;
	}
	root_min_vruntime_ns = cfs_update_min(root_min_vruntime_ns, curr, curr_group_ns,
					      has_left, left_ns);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(cfs_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	struct task_state *s = bpf_task_storage_get(&task_states, p, 0,
						     BPF_LOCAL_STORAGE_GET_F_CREATE);
	struct task_struct *parent;
	struct task_state *ps;

	if (!s)
		return -12;
	/* task_fork_fair(): the child starts from its running parent's vruntime. */
	if (args->fork) {
		s->fork_cgroup_id = args->cgroup ? BPF_CORE_READ(args, cgroup, kn, id) : 0;
		parent = bpf_get_current_task_btf();
		ps = bpf_task_storage_get(&task_states, parent, 0, 0);
		if (ps && ps->model.ran) {
			s->fork_vruntime_ns = ps->vruntime_ns + pending_service(parent, ps);
			s->forked = true;
		}
	}
	return 0;
}

void BPF_STRUCT_OPS(cfs_enable, struct task_struct *p)
{
	struct cfs_tunables tun = cfs_tunables(online_cpus);
	struct task_state *s = state_of(p);
	struct group_state *g;
	u64 vslice_ns;
	s32 slot;

	if (!s) {
		scx_bpf_error("missing task state for %d", p->pid);
		return;
	}
	if (!model_valid_scope(p) || (slot = group_slot(p, s)) < 0)
		return;
	s->group = (u32)slot;
	if (!(g = group_at(s->group)))
		return;
	model_enable(p, &s->model);
	update_mins(s->group);
	if (s->forked) {
		/* place_entity(initial): one virtual slice of the enlarged queue behind. */
		vslice_ns = cfs_slice(&tun, g->nr_runnable + 1,
				      nr_groups_runnable + (g->nr_runnable == 0));
		s->vruntime_ns = cfs_place(&tun, s->fork_vruntime_ns, g->min_vruntime_ns,
					   true, vslice_ns);
		s->woken = true;
	} else {
		/* A task switching into the class keeps a zero relative vruntime. */
		s->vruntime_ns = g->min_vruntime_ns;
	}
}

void BPF_STRUCT_OPS(cfs_runnable, struct task_struct *p, u64 enq_flags)
{
	struct cfs_tunables tun = cfs_tunables(online_cpus);
	struct task_state *s = state_of(p);
	struct group_state *g;
	u64 residual_ns;

	if (!s || !(g = group_at(s->group)) ||
	    !model_charge_residual(p, &s->model, &residual_ns))
		return;
	account(s, g, residual_ns);
	update_mins(s->group);
	/* A group entity rejoining the root queue is placed as a sleeper too. */
	if (g->nr_runnable++ == 0) {
		nr_groups_runnable++;
		if (group_by_cgroup)
			g->vruntime_ns = cfs_place(&tun, g->vruntime_ns, root_min_vruntime_ns,
						   false, 0);
	}
	if ((enq_flags & SCX_ENQ_WAKEUP) && s->slept) {
		s->vruntime_ns = cfs_place(&tun, s->vruntime_ns, g->min_vruntime_ns, false, 0);
		s->woken = true;
	}
	s->slept = false;
}

void BPF_STRUCT_OPS(cfs_quiescent, struct task_struct *p, u64 deq_flags)
{
	struct task_state *s = state_of(p);
	struct group_state *g;

	if (!s || !(g = group_at(s->group)))
		return;
	if (g->nr_runnable && --g->nr_runnable == 0 && nr_groups_runnable)
		nr_groups_runnable--;
	s->slept = (deq_flags & SCX_DEQ_SLEEP) != 0;
}

/* check_preempt_wakeup(): compare at the first level where the two tasks differ. */
static __always_inline bool wakeup_preempts(struct task_state *s)
{
	struct cfs_tunables tun = cfs_tunables(online_cpus);
	u64 curr_ns, curr_group_ns;
	u32 curr_group;
	struct group_state *g = group_at(s->group);

	if (!g || !running_vruntime(&curr_ns, &curr_group_ns, &curr_group))
		return false;
	if (curr_group != s->group)
		return cfs_wakeup_preempt(&tun, curr_group_ns, g->vruntime_ns) == 1;
	if (cfs_wakeup_preempt(&tun, curr_ns, s->vruntime_ns) != 1)
		return false;
	/* LAST_BUDDY: return the CPU to the preempted task when the queue is long. */
	if (g->nr_runnable >= tun.nr_latency)
		last_pid = running_pid;
	return true;
}

void BPF_STRUCT_OPS(cfs_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_state *s = state_of(p);

	if (!s) {
		scx_bpf_error("missing enqueue state for task %d", p->pid);
		return;
	}
	if (!model_valid_scope(p))
		return;
	model_queued(&s->model);
	scx_bpf_dsq_insert_vtime(p, s->group, CFS_SLICE_NS, s->vruntime_ns, enq_flags);
	if (s->woken) {
		s->woken = false;
		if (wakeup_preempts(s)) {
			counters.preempt_kicks++;
			scx_bpf_kick_cpu(target_cpu, SCX_KICK_PREEMPT);
			return;
		}
	}
	model_kick(enq_flags);
}

/*
 * pick_next_entity() at one level: the leftmost of curr and the queue, then the skip
 * and last buddies when choosing them is within one wakeup granularity of fair.
 */
struct choice {
	u64 vruntime_ns;
	s32 id;
	bool present;
};

static __always_inline struct choice pick_entity(struct choice curr, struct choice first,
						 struct choice second, struct choice last,
						 s32 skip_id)
{
	struct cfs_tunables tun = cfs_tunables(online_cpus);
	struct choice left = first, se, other;

	if (!left.present || (curr.present && cfs_before(curr.vruntime_ns, left.vruntime_ns)))
		left = curr;
	se = left;
	if (left.present && left.id == skip_id) {
		if (left.present && curr.present && left.id == curr.id) {
			other = first;
		} else {
			other = second;
			if (!other.present ||
			    (curr.present && cfs_before(curr.vruntime_ns, other.vruntime_ns)))
				other = curr;
		}
		if (other.present && cfs_wakeup_preempt(&tun, other.vruntime_ns,
							left.vruntime_ns) < 1)
			se = other;
	}
	if (last.present && cfs_wakeup_preempt(&tun, last.vruntime_ns, left.vruntime_ns) < 1)
		se = last;
	return se;
}

/* The group-level view of a task buddy: its group, if that group can run now. */
static __always_inline struct choice group_buddy(s32 pid, u32 curr_group)
{
	/* An absent buddy has an id no group or task uses. */
	struct choice c = { .id = -1 };
	struct task_struct *p;
	struct task_state *s;
	u32 g;

	if (!pid || !(p = bpf_task_from_pid(pid)))
		return c;
	s = state_of(p);
	/* Read the slot once: a re-read from task storage would lose the bound check. */
	g = s ? s->group : NO_GROUP;
	bpf_task_release(p);
	if (g < MAX_GROUPS && (g == curr_group || scx_bpf_dsq_nr_queued(g) > 0)) {
		c.vruntime_ns = groups[g].vruntime_ns;
		c.id = (s32)g;
		c.present = true;
	}
	return c;
}

/* A task buddy among the first BUDDY_SCAN queued tasks of group g, or the previous task. */
static __always_inline struct choice task_buddy(s32 pid, u32 g, struct choice prev)
{
	struct choice c = {};
	struct task_struct *p;
	u32 n = 0;

	if (!pid)
		return c;
	if (prev.present && prev.id == pid)
		return prev;
	bpf_for_each(scx_dsq, p, g, 0) {
		if (++n > BUDDY_SCAN)
			break;
		if (p->pid == pid) {
			c.vruntime_ns = p->scx.dsq_vtime;
			c.id = pid;
			c.present = true;
			break;
		}
	}
	return c;
}

static __always_inline bool move_task(u32 g, s32 pid)
{
	struct task_struct *p;
	u32 n = 0;

	bpf_for_each(scx_dsq, p, g, 0) {
		if (++n > BUDDY_SCAN)
			break;
		if (p->pid != pid)
			continue;
		scx_bpf_dsq_move_set_slice(BPF_FOR_EACH_ITER, CFS_SLICE_NS);
		return scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p, SCX_DSQ_LOCAL, 0);
	}
	return false;
}

static __always_inline void clear_buddies(s32 pid)
{
	if (last_pid == pid)
		last_pid = 0;
	if (skip_pid == pid)
		skip_pid = 0;
}

static __always_inline bool dispatch_task(struct task_struct *prev)
{
	struct choice curr_group = {}, first_group = {}, second_group = {}, chosen_group;
	struct choice curr_task = {}, heads[2] = {}, chosen;
	struct task_state *ps = NULL;
	u64 head_ns[2] = {};
	s32 head_pid[2] = {};
	u32 g, n;

	if (prev && (prev->scx.flags & SCX_TASK_QUEUED) && (ps = state_of(prev)) &&
	    ps->model.ran) {
		struct group_state *pg = group_at(ps->group);

		if (!pg || !charge(prev, ps))
			return true;
		curr_task.vruntime_ns = ps->vruntime_ns;
		curr_task.id = prev->pid;
		curr_task.present = true;
		curr_group.vruntime_ns = pg->vruntime_ns;
		curr_group.id = (s32)ps->group;
		curr_group.present = true;
	} else {
		ps = NULL;
	}
	update_mins(ps ? ps->group : NO_GROUP);

	/* Root level: the queued group entities, and the previous task's group as curr. */
	bpf_for(g, 0, MAX_GROUPS) {
		struct choice c;

		if ((curr_group.present && curr_group.id == (s32)g) ||
		    scx_bpf_dsq_nr_queued(g) <= 0)
			continue;
		c.vruntime_ns = groups[g].vruntime_ns;
		c.id = (s32)g;
		c.present = true;
		if (!first_group.present || cfs_before(c.vruntime_ns, first_group.vruntime_ns)) {
			second_group = first_group;
			first_group = c;
		} else if (!second_group.present ||
			   cfs_before(c.vruntime_ns, second_group.vruntime_ns)) {
			second_group = c;
		}
	}
	if (!first_group.present && !curr_group.present)
		return true;
	chosen_group = pick_entity(curr_group, first_group, second_group,
				   group_buddy(last_pid, curr_group.present ? (u32)curr_group.id :
					       NO_GROUP),
				   group_buddy(skip_pid, curr_group.present ? (u32)curr_group.id :
					       NO_GROUP).id);
	g = (u32)chosen_group.id;
	if (g >= MAX_GROUPS)
		return true;

	/* Task level inside the chosen group. */
	if (!(curr_group.present && curr_group.id == (s32)g))
		curr_task.present = false;
	n = queue_heads(g, head_ns, head_pid);
	for (u32 i = 0; i < 2 && i < n; i++) {
		heads[i].vruntime_ns = head_ns[i];
		heads[i].id = head_pid[i];
		heads[i].present = true;
	}
	chosen = pick_entity(curr_task, heads[0], heads[1],
			     task_buddy(last_pid, g, curr_task), skip_pid);
	if (!chosen.present)
		return true;
	clear_buddies(chosen.id);
	counters.decisions++;
	if (ps && chosen.id == prev->pid) {
		prev->scx.slice = CFS_SLICE_NS;
		ps->pick_runtime_ns = prev->se.sum_exec_runtime;
		counters.retained++;
		return true;
	}
	return move_task(g, chosen.id);
}

void BPF_STRUCT_OPS(cfs_dispatch, s32 cpu, struct task_struct *prev)
{
	if (cpu != target_cpu)
		return;
	if (dispatch_task(prev))
		return;
	counters.failed_moves++;
	if (!dispatch_task(prev)) {
		counters.failed_moves++;
		scx_bpf_error("repeated failure to move the selected DSQ task");
	}
}

void BPF_STRUCT_OPS(cfs_running, struct task_struct *p)
{
	struct task_state *s = state_of(p);
	struct group_state *g;

	if (!s || bpf_get_smp_processor_id() != (u32)target_cpu || !(g = group_at(s->group))) {
		scx_bpf_error("unexpected running task %d", p->pid);
		return;
	}
	model_running(p, &s->model);
	running_pid = p->pid;
	s->pick_runtime_ns = p->se.sum_exec_runtime;
	/* set_next_entity() at the root level runs only when the group changes. */
	if (s->group != running_group) {
		g->pick_sum_ns = g->sum_exec_ns;
		running_group = s->group;
	}
}

void BPF_STRUCT_OPS(cfs_stopping, struct task_struct *p, bool runnable)
{
	struct task_state *s = state_of(p);

	if (!s || bpf_get_smp_processor_id() != (u32)target_cpu) {
		scx_bpf_error("unexpected stopping task %d", p->pid);
		return;
	}
	charge(p, s);
	if (running_pid == p->pid)
		running_pid = 0;
	/* A slice interrupted by a higher class is not resumed from the local DSQ. */
	if (runnable && p->scx.slice)
		p->scx.slice = 0;
}

/* entity_tick() at the task level, then at the group level. */
void BPF_STRUCT_OPS(cfs_tick, struct task_struct *p)
{
	struct cfs_tunables tun = cfs_tunables(online_cpus);
	struct task_state *s = state_of(p);
	struct group_state *g;
	u64 head_ns[2] = {}, ideal_ns, delta_ns, left_ns = 0;
	s32 head_pid[2] = {};
	u32 groups_runnable, other;
	bool has_left = false;

	if (!s || p->pid != running_pid || !(g = group_at(s->group)) || !charge(p, s))
		return;
	update_mins(s->group);
	groups_runnable = nr_groups_runnable;
	if (g->nr_runnable > 1) {
		ideal_ns = cfs_slice(&tun, g->nr_runnable, groups_runnable);
		delta_ns = p->se.sum_exec_runtime - s->pick_runtime_ns;
		has_left = queue_heads(s->group, head_ns, head_pid) > 0;
		if (cfs_tick_preempt(&tun, delta_ns, ideal_ns, s->vruntime_ns, has_left,
				     head_ns[0])) {
			if (delta_ns > ideal_ns)
				clear_buddies(p->pid);
			p->scx.slice = 0;
			return;
		}
	}
	if (!group_by_cgroup || groups_runnable < 2)
		return;
	ideal_ns = cfs_slice(&tun, groups_runnable, 1);
	delta_ns = g->sum_exec_ns - g->pick_sum_ns;
	has_left = false;
	bpf_for(other, 0, MAX_GROUPS) {
		if (other == s->group || scx_bpf_dsq_nr_queued(other) <= 0)
			continue;
		if (!has_left || cfs_before(groups[other].vruntime_ns, left_ns))
			left_ns = groups[other].vruntime_ns;
		has_left = true;
	}
	if (cfs_tick_preempt(&tun, delta_ns, ideal_ns, g->vruntime_ns, has_left, left_ns))
		p->scx.slice = 0;
}

/* yield_task_fair(): make the yielding task the skip buddy, then reschedule. */
bool BPF_STRUCT_OPS(cfs_yield, struct task_struct *from, struct task_struct *to)
{
	clear_buddies(from->pid);
	skip_pid = from->pid;
	/* With ops.yield defined, the core no longer ends the slice itself. */
	from->scx.slice = 0;
	return false;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(cfs_init)
{
	u32 g;
	s32 err;

	bpf_for(g, 0, MAX_GROUPS) {
		err = scx_bpf_create_dsq(g, -1);
		if (err)
			return err;
	}
	if (!group_by_cgroup) {
		init_group(0, 0);
		groups[0].min_vruntime_ns = VRUNTIME_BASE;
	}
	return 0;
}

void BPF_STRUCT_OPS(cfs_exit, struct scx_exit_info *ei)
{
	model_exit(ei);
}

SEC(".struct_ops.link")
struct sched_ext_ops cfs_ops = {
	.init_task = (void *)cfs_init_task,
	.enable = (void *)cfs_enable,
	.runnable = (void *)cfs_runnable,
	.quiescent = (void *)cfs_quiescent,
	.enqueue = (void *)cfs_enqueue,
	.dispatch = (void *)cfs_dispatch,
	.running = (void *)cfs_running,
	.stopping = (void *)cfs_stopping,
	.tick = (void *)cfs_tick,
	.yield = (void *)cfs_yield,
	.init = (void *)cfs_init,
	.exit = (void *)cfs_exit,
	.flags = SCX_OPS_SWITCH_PARTIAL | SCX_OPS_ENQ_EXITING |
		 SCX_OPS_ENQ_MIGRATION_DISABLED | SCX_OPS_ENQ_LAST,
	.dispatch_max_batch = 1,
	.name = "cfs",
};

char LICENSE[] SEC("license") = "GPL";
