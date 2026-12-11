// SPDX-License-Identifier: GPL-2.0
/* Worked examples for the 4.9 CFS rules in cfs_policy.h, derived from fair.c. */
#include <assert.h>
#include <stdio.h>

#include "cfs_policy.h"

#define MS 1000000ULL
#define US 1000ULL

int main(void)
{
	struct cfs_tunables one = cfs_tunables(1), two = cfs_tunables(2);
	struct cfs_tunables many = cfs_tunables(16);
	u64 base = 1ULL << 40;

	/* Scaling: factor 1 + ilog2(min(cpus, 8)); sched_nr_latency stays 8. */
	assert(one.latency_ns == 6 * MS && one.min_granularity_ns == 750 * US &&
	       one.wakeup_granularity_ns == 1 * MS && one.nr_latency == 8);
	assert(two.latency_ns == 12 * MS && two.wakeup_granularity_ns == 2 * MS);
	assert(many.latency_ns == 24 * MS && many.nr_latency == 8);

	/* Period: the latency up to 8 tasks, then 0.75 ms per task. */
	assert(cfs_period(&one, 1) == 6 * MS && cfs_period(&one, 8) == 6 * MS);
	assert(cfs_period(&one, 10) == 7500 * US);

	/* Slices: two tasks in one group get 3 ms each. With groups, a lone task in
	 * group A gets half the latency while each of four tasks in group B gets
	 * 6 ms / 4 / 2. */
	assert(cfs_slice(&one, 2, 1) == 3 * MS);
	assert(cfs_slice(&one, 1, 2) == 3 * MS);
	assert(cfs_slice(&one, 4, 2) == 750 * US);
	assert(cfs_slice(&one, 0, 1) == 0);

	/* Wakeup placement: at most latency/2 = 3 ms behind min_vruntime. */
	assert(cfs_place(&one, base + 10 * MS, base + 20 * MS, false, 0) == base + 17 * MS);
	assert(cfs_place(&one, base + 19 * MS, base + 20 * MS, false, 0) == base + 19 * MS);
	/* Fork placement: one virtual slice after min_vruntime, or the parent's later value. */
	assert(cfs_place(&one, base + 0, base + 20 * MS, true, 3 * MS) == base + 23 * MS);
	assert(cfs_place(&one, base + 25 * MS, base + 20 * MS, true, 3 * MS) == base + 25 * MS);
	/* Placement never moves a task backwards, even across the unsigned wrap. */
	assert(cfs_place(&one, 1 * MS, 2 * MS, false, 0) == 1 * MS);

	/* Wakeup preemption needs more than one granularity of vruntime lead. */
	assert(cfs_wakeup_preempt(&one, base + 5 * MS, base + 3500 * US) == 1);
	assert(cfs_wakeup_preempt(&one, base + 5 * MS, base + 4500 * US) == 0);
	assert(cfs_wakeup_preempt(&one, base + 5 * MS, base + 4 * MS) == 0);
	assert(cfs_wakeup_preempt(&one, base + 5 * MS, base + 6 * MS) == -1);
	assert(cfs_wakeup_preempt(&two, base + 5 * MS, base + 3500 * US) == 0);

	/* Tick preemption: the slice is used up, or the leftmost is a slice behind. */
	assert(cfs_tick_preempt(&one, 4 * MS, 3 * MS, base, false, 0));
	assert(!cfs_tick_preempt(&one, 500 * US, 3 * MS, base + 10 * MS, true, base));
	assert(cfs_tick_preempt(&one, 1 * MS, 3 * MS, base + 4 * MS, true, base));
	assert(!cfs_tick_preempt(&one, 1 * MS, 3 * MS, base + 2 * MS, true, base));
	assert(!cfs_tick_preempt(&one, 1 * MS, 3 * MS, base, true, base + 4 * MS));

	/* min_vruntime follows min(curr, leftmost) and never decreases. */
	assert(cfs_update_min(base + 5 * MS, true, base + 7 * MS, true, base + 6 * MS) ==
	       base + 6 * MS);
	assert(cfs_update_min(base + 5 * MS, true, base + 4 * MS, false, 0) == base + 5 * MS);
	assert(cfs_update_min(base + 5 * MS, false, 0, true, base + 9 * MS) == base + 9 * MS);
	assert(cfs_update_min(base + 5 * MS, false, 0, false, 0) == base + 5 * MS);

	puts("CFS policy checks passed");
	return 0;
}
