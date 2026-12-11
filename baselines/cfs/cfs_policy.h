// SPDX-License-Identifier: GPL-2.0
/*
 * Per-core rules of the Linux 4.9 CFS (kernel/sched/fair.c, tag v4.9), as pure
 * arithmetic. Every managed task is nice 0, so every task and group weight is
 * NICE_0_LOAD and calc_delta_fair() is the identity. Comparisons use signed
 * differences, as max_vruntime() and entity_before() do.
 */
#ifndef CFS_POLICY_H
#define CFS_POLICY_H

/* The BPF caller includes its generated vmlinux.h first. */
#ifndef __BPF__
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t u64;
typedef int64_t s64;
#endif

/* Normalized defaults of v4.9, before tunable scaling. */
#define CFS_LATENCY_NS 6000000ULL
#define CFS_MIN_GRANULARITY_NS 750000ULL
#define CFS_WAKEUP_GRANULARITY_NS 1000000ULL

struct cfs_tunables {
	u64 latency_ns;
	u64 min_granularity_ns;
	u64 wakeup_granularity_ns;
	u64 nr_latency;
};

/* get_update_sysctl_factor() with the default SCHED_TUNABLESCALING_LOG. */
static inline struct cfs_tunables cfs_tunables(u64 online_cpus)
{
	u64 cpus = online_cpus < 8 ? online_cpus : 8, factor = 1;
	struct cfs_tunables t;

	while (cpus >>= 1)
		factor++;
	t.latency_ns = factor * CFS_LATENCY_NS;
	t.min_granularity_ns = factor * CFS_MIN_GRANULARITY_NS;
	t.wakeup_granularity_ns = factor * CFS_WAKEUP_GRANULARITY_NS;
	/* sched_nr_latency = DIV_ROUND_UP(latency, min_granularity), unchanged by scaling. */
	t.nr_latency = (CFS_LATENCY_NS + CFS_MIN_GRANULARITY_NS - 1) / CFS_MIN_GRANULARITY_NS;
	return t;
}

/* __sched_period() */
static inline u64 cfs_period(const struct cfs_tunables *t, u64 nr_running)
{
	return nr_running > t->nr_latency ? nr_running * t->min_granularity_ns : t->latency_ns;
}

/*
 * sched_slice() for a task in a group, with equal weights: the period of the task's
 * own queue (task_nr counts it even if not yet queued) times its share there, times
 * its group's share of the root queue.
 */
static inline u64 cfs_slice(const struct cfs_tunables *t, u64 task_nr, u64 group_nr)
{
	if (!task_nr || !group_nr)
		return 0;
	return cfs_period(t, task_nr) / task_nr / group_nr;
}

static inline bool cfs_before(u64 a, u64 b)
{
	return (s64)(a - b) < 0;
}

static inline u64 cfs_max_vruntime(u64 a, u64 b)
{
	return (s64)(b - a) > 0 ? b : a;
}

/*
 * place_entity(): a new task starts one virtual slice behind (START_DEBIT); a waking
 * one at most half a latency behind min_vruntime (GENTLE_FAIR_SLEEPERS). Neither may
 * move backwards.
 */
static inline u64 cfs_place(const struct cfs_tunables *t, u64 vruntime_ns, u64 min_vruntime_ns,
			    bool initial, u64 vslice_ns)
{
	u64 base = min_vruntime_ns;

	if (initial)
		base += vslice_ns;
	else
		base -= t->latency_ns >> 1;
	return cfs_max_vruntime(vruntime_ns, base);
}

/* wakeup_preempt_entity(): 1 when se is more than one wakeup granularity behind curr. */
static inline int cfs_wakeup_preempt(const struct cfs_tunables *t, u64 curr_vruntime_ns,
				     u64 se_vruntime_ns)
{
	s64 vdiff = (s64)(curr_vruntime_ns - se_vruntime_ns);

	if (vdiff <= 0)
		return -1;
	return vdiff > (s64)t->wakeup_granularity_ns ? 1 : 0;
}

/* check_preempt_tick(): has the running entity used its slice, or fallen far behind? */
static inline bool cfs_tick_preempt(const struct cfs_tunables *t, u64 delta_exec_ns,
				    u64 ideal_runtime_ns, u64 curr_vruntime_ns, bool has_left,
				    u64 left_vruntime_ns)
{
	s64 delta;

	if (delta_exec_ns > ideal_runtime_ns)
		return true;
	if (delta_exec_ns < t->min_granularity_ns || !has_left)
		return false;
	delta = (s64)(curr_vruntime_ns - left_vruntime_ns);
	return delta > 0 && (u64)delta > ideal_runtime_ns;
}

/* update_min_vruntime(): the queue's floor follows its minimum, never moving backwards. */
static inline u64 cfs_update_min(u64 min_vruntime_ns, bool has_curr, u64 curr_vruntime_ns,
				 bool has_left, u64 left_vruntime_ns)
{
	u64 vruntime = min_vruntime_ns;

	if (has_curr)
		vruntime = curr_vruntime_ns;
	if (has_left)
		vruntime = has_curr && cfs_before(vruntime, left_vruntime_ns) ?
			   vruntime : left_vruntime_ns;
	return cfs_max_vruntime(min_vruntime_ns, vruntime);
}

#endif
