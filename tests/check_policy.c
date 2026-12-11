// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include <stdlib.h>

#include "bwb_policy.h"

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

static void check_accounting(void)
{
	struct bwb_budget budget = { .epoch_start_ns = 100, .credit_ns = 4 };
	u64 cursor = 20, vruntime = 6;

	CHECK(bwb_charge(26, &cursor, &vruntime, &budget.credit_ns));
	CHECK(cursor == 26 && vruntime == 12 && budget.credit_ns == -2);
	CHECK(bwb_charge(26, &cursor, &vruntime, &budget.credit_ns));
	CHECK(!bwb_charge(25, &cursor, &vruntime, &budget.credit_ns));
	CHECK(vruntime == 12 && budget.credit_ns == -2);
	CHECK(bwb_refill(&budget, 119, 20, 4));
	CHECK(budget.epoch_start_ns == 100 && budget.credit_ns == -2);
	CHECK(bwb_refill(&budget, 121, 20, 4));
	CHECK(budget.epoch_start_ns == 120 && budget.credit_ns == 2);
	CHECK(bwb_charge(30, &cursor, &vruntime, NULL));
	CHECK(vruntime == 16 && budget.credit_ns == 2);
	CHECK(bwb_refill(&budget, 165, 20, 4));
	CHECK(budget.epoch_start_ns == 160 && budget.credit_ns == 4);
	CHECK(!bwb_refill(&budget, 159, 20, 4));

	budget.credit_ns = BWB_S64_MIN;
	CHECK(!bwb_charge(31, &cursor, &vruntime, &budget.credit_ns));
	CHECK(cursor == 30 && vruntime == 16 && budget.credit_ns == BWB_S64_MIN);
	budget.epoch_start_ns = 0;
	CHECK(bwb_refill(&budget, 2 * ((u64)BWB_S64_MAX + 1) - 2,
			 (u64)BWB_S64_MAX, (u64)BWB_S64_MAX - 1));
	CHECK(budget.credit_ns == BWB_S64_MAX - 3);
	CHECK(bwb_sleeper_vruntime(0, 9, 3) == 6);
	CHECK(bwb_sleeper_vruntime(15, 9, 3) == 15);
	CHECK(bwb_sleeper_vruntime(0, 2, 3) == 0);
}

/* Revision 2: the wakeup preemption request depends on credit, never on period position. */
static void check_preempt_request(void)
{
	struct bwb_budget budget = { .epoch_start_ns = 100, .credit_ns = 4 };

	/* 1 ns left in a 20 ns period: revision 1 refused; a fair decision is still due. */
	CHECK(bwb_may_request_preempt(BWB_BOUNDED, budget, 119, 20, 4, 2));
	CHECK(bwb_may_request_preempt(BWB_BOUNDED_OVERRIDE, budget, 119, 20, 4, 2));
	/* Too little credit and no refill due: the budget withholds the request. */
	budget.credit_ns = 1;
	CHECK(!bwb_may_request_preempt(BWB_BOUNDED, budget, 119, 20, 4, 2));
	/* A due refill counts, and debt survives it: -3 + 4 = 1 is still below 2. */
	budget.credit_ns = -3;
	CHECK(!bwb_may_request_preempt(BWB_BOUNDED, budget, 121, 20, 4, 2));
	CHECK(bwb_may_request_preempt(BWB_BOUNDED, budget, 141, 20, 4, 2));
	/* A sampled epoch slightly ahead of now applies no refill. */
	budget.epoch_start_ns = 150;
	CHECK(!bwb_may_request_preempt(BWB_BOUNDED, budget, 149, 20, 4, 2));
	/* The snapshot is a copy: the caller's budget is never refilled here. */
	CHECK(budget.credit_ns == -3 && budget.epoch_start_ns == 150);
	CHECK(!bwb_may_request_preempt(BWB_FAIR_ONLY, budget, 141, 20, 4, 2));
	CHECK(bwb_may_request_preempt(BWB_FAIR_WAKE, budget, 141, 20, 4, 2));
	CHECK(bwb_may_request_preempt(BWB_UNCAPPED, budget, 141, 20, 4, 2));
}

static void check_selection(void)
{
	struct bwb_candidate ordinary = { .present = true, .vruntime_ns = 3 };
	struct bwb_candidate wake = { .present = true, .vruntime_ns = 5 };
	struct bwb_candidate previous = { .present = true, .vruntime_ns = 3 };
	struct bwb_decision d;

	d = bwb_choose(ordinary, wake, previous, true, BWB_FAIR_ONLY, 5, 4, 8, 1);
	CHECK(d.selected == BWB_PREVIOUS && !d.boosted && d.slice_ns == 5);
	d = bwb_choose(ordinary, wake, previous, true, BWB_BOUNDED, 5, 4, 2, 1);
	CHECK(d.selected == BWB_WAKE_HEAD && d.fair == BWB_PREVIOUS &&
	      d.boosted && d.slice_ns == 2);
	/* fair-wake requests wakeup preemption but never changes the selection. */
	d = bwb_choose(ordinary, wake, previous, true, BWB_FAIR_WAKE, 5, 4, 8, 1);
	CHECK(d.selected == BWB_PREVIOUS && d.fair == BWB_PREVIOUS && !d.boosted &&
	      d.slice_ns == 5);
	CHECK(bwb_kicks_on_wakeup(BWB_FAIR_WAKE) && !bwb_prefers_wakeups(BWB_FAIR_WAKE));
	CHECK(!bwb_kicks_on_wakeup(BWB_FAIR_ONLY) && bwb_kicks_on_wakeup(BWB_BOUNDED_OVERRIDE));
	d = bwb_choose(ordinary, wake, previous, true, BWB_BOUNDED, 5, 4, 2, 3);
	CHECK(d.selected == BWB_PREVIOUS && !d.boosted);
	d = bwb_choose(ordinary, wake, previous, true, BWB_BOUNDED, 5, 2, 8, 1);
	CHECK(d.boosted && d.slice_ns == 2);
	d = bwb_choose(ordinary, wake, previous, true, BWB_BOUNDED_OVERRIDE, 5, 4, 2, 1);
	CHECK(d.selected == BWB_WAKE_HEAD && d.fair == BWB_PREVIOUS &&
	      d.boosted && d.slice_ns == 2);
	previous.wake_opportunity = true;
	d = bwb_choose(ordinary, wake, previous, true, BWB_BOUNDED_OVERRIDE, 5, 4, 2, 1);
	CHECK(d.selected == BWB_PREVIOUS && !d.boosted && d.slice_ns == 5);
	previous.present = false;
	wake.vruntime_ns = 3;
	d = bwb_choose(ordinary, wake, previous, true, BWB_BOUNDED, 5, 0, 8, 1);
	CHECK(d.selected == BWB_ORDINARY_HEAD && !d.boosted);
	wake.vruntime_ns = 2;
	d = bwb_choose(ordinary, wake, previous, true, BWB_BOUNDED, 5, -1, 8, 1);
	CHECK(d.selected == BWB_WAKE_HEAD && !d.boosted);
	d = bwb_choose(ordinary, wake, previous, true, BWB_BOUNDED_OVERRIDE, 5, 4, 2, 1);
	CHECK(d.selected == BWB_WAKE_HEAD && !d.boosted && d.slice_ns == 5);
	d = bwb_choose(ordinary, wake, previous, true, BWB_UNCAPPED, 5, 0, 0, 1);
	CHECK(d.selected == BWB_WAKE_HEAD && d.boosted && d.slice_ns == 5);
	ordinary.present = false;
	d = bwb_choose(ordinary, wake, previous, false, BWB_UNCAPPED, 5, 0, 0, 1);
	CHECK(d.selected == BWB_WAKE_HEAD && !d.boosted);
	wake.present = false;
	d = bwb_choose(ordinary, wake, previous, false, BWB_FAIR_ONLY, 5, 0, 0, 1);
	CHECK(d.selected == BWB_NO_TASK && !d.boosted);
}

int main(void)
{
	check_accounting();
	check_preempt_request();
	check_selection();
	puts("BWB policy checks passed");
	return 0;
}
