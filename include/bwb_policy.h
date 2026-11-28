// SPDX-License-Identifier: GPL-2.0
#ifndef BWB_POLICY_H
#define BWB_POLICY_H

/* The BPF caller includes its generated vmlinux.h first. */
#ifndef __BPF__
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t u64;
typedef int64_t s64;
#endif

#define BWB_S64_MAX ((s64)(~(u64)0 >> 1))
#define BWB_S64_MIN (-BWB_S64_MAX - 1)

enum bwb_mode {
	BWB_FAIR_ONLY,
	BWB_BOUNDED,
	BWB_UNCAPPED,
	BWB_BOUNDED_OVERRIDE,
};

static inline bool bwb_is_bounded(u64 mode)
{
	return mode == BWB_BOUNDED || mode == BWB_BOUNDED_OVERRIDE;
}

enum bwb_slot {
	BWB_NO_TASK,
	BWB_ORDINARY_HEAD,
	BWB_WAKE_HEAD,
	BWB_PREVIOUS,
};

struct bwb_candidate {
	u64 vruntime_ns;
	bool present;
	bool wake_opportunity;
};

struct bwb_decision {
	enum bwb_slot selected;
	enum bwb_slot fair;
	u64 slice_ns;
	bool boosted;
};

struct bwb_budget {
	u64 epoch_start_ns;
	s64 credit_ns;
};

static inline u64 bwb_min(u64 a, u64 b)
{
	return a < b ? a : b;
}

static inline u64 bwb_sleeper_vruntime(u64 vruntime_ns, u64 floor_ns,
				     u64 slice_ns)
{
	u64 minimum_ns = floor_ns - bwb_min(floor_ns, slice_ns);

	return vruntime_ns < minimum_ns ? minimum_ns : vruntime_ns;
}

/* period_ns > budget_ns > 0, budget_ns <= BWB_S64_MAX. */
static inline bool bwb_refill(struct bwb_budget *budget, u64 now_ns,
			      u64 period_ns, u64 budget_ns)
{
	u64 elapsed_ns, periods, room_ns, added_ns;

	if (now_ns < budget->epoch_start_ns || period_ns <= budget_ns ||
	    !budget_ns || budget_ns > (u64)BWB_S64_MAX ||
	    budget->credit_ns > (s64)budget_ns)
		return false;

	elapsed_ns = now_ns - budget->epoch_start_ns;
	periods = elapsed_ns / period_ns;
	if (!periods)
		return true;

	budget->epoch_start_ns = now_ns - elapsed_ns % period_ns;
	/* Unsigned subtraction gives the full distance even at maximum debt. */
	room_ns = budget_ns - (u64)budget->credit_ns;
	if (periods > room_ns / budget_ns) {
		budget->credit_ns = (s64)budget_ns;
		return true;
	}

	added_ns = periods * budget_ns;
	if (added_ns > (u64)BWB_S64_MAX)
		budget->credit_ns = (s64)(added_ns - ((u64)0 - (u64)budget->credit_ns));
	else
		budget->credit_ns += (s64)added_ns;
	return true;
}

/* A single cursor commits the observed CPU-service delta once. */
static inline bool bwb_charge(u64 runtime_ns, u64 *cursor_ns, u64 *vruntime_ns,
			      s64 *boost_credit_ns)
{
	u64 delta_ns;

	if (runtime_ns < *cursor_ns)
		return false;
	delta_ns = runtime_ns - *cursor_ns;
	if (delta_ns > ~(u64)0 - *vruntime_ns)
		return false;
	if (boost_credit_ns) {
		if (delta_ns > (u64)BWB_S64_MAX ||
		    *boost_credit_ns < BWB_S64_MIN + (s64)delta_ns)
			return false;
		*boost_credit_ns -= (s64)delta_ns;
	}
	*vruntime_ns += delta_ns;
	*cursor_ns = runtime_ns;
	return true;
}

/* competition includes tasks behind either head, as well as previous. */
static inline struct bwb_decision bwb_choose(struct bwb_candidate ordinary,
					     struct bwb_candidate wake,
					     struct bwb_candidate previous,
					     bool competition, enum bwb_mode mode,
					     u64 slice_ns, s64 credit_ns,
					     u64 period_left_ns, u64 grant_floor_ns)
{
	struct bwb_decision decision = { .slice_ns = slice_ns };
	enum bwb_slot boost = BWB_NO_TASK;
	u64 fair_key = ~(u64)0;
	u64 grant_ns = slice_ns;

	if (ordinary.present) {
		decision.fair = BWB_ORDINARY_HEAD;
		fair_key = ordinary.vruntime_ns;
	}
	if (wake.present) {
		boost = BWB_WAKE_HEAD;
		if (!ordinary.present || wake.vruntime_ns < fair_key) {
			decision.fair = BWB_WAKE_HEAD;
			fair_key = wake.vruntime_ns;
		}
	}
	if (previous.present) {
		if (previous.vruntime_ns <= fair_key)
			decision.fair = BWB_PREVIOUS;
		if (previous.wake_opportunity &&
		    (!wake.present || previous.vruntime_ns <= wake.vruntime_ns))
			boost = BWB_PREVIOUS;
	}
	decision.selected = decision.fair;
	if (!competition || boost == BWB_NO_TASK || mode == BWB_FAIR_ONLY)
		return decision;

	/* A fair winner gets an ordinary slice and spends no override credit. */
	if (mode == BWB_BOUNDED_OVERRIDE && boost == decision.fair)
		return decision;

	if (bwb_is_bounded(mode)) {
		if (credit_ns <= 0)
			return decision;
		grant_ns = bwb_min(grant_ns, (u64)credit_ns);
		grant_ns = bwb_min(grant_ns, period_left_ns);
		if (!grant_ns || grant_ns < grant_floor_ns)
			return decision;
	}

	decision.selected = boost;
	decision.slice_ns = grant_ns;
	decision.boosted = true;
	return decision;
}

#endif
