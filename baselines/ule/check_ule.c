// SPDX-License-Identifier: GPL-2.0
/*
 * Differential test of ule_policy.h against FreeBSD 11.1's own functions (included
 * verbatim from ule_reference.c) over a million random histories, plus hand-worked
 * calendar examples. Any disagreement prints the inputs and fails.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ule_policy.h"
#include "suite_math.h"

/* The reference is FreeBSD kernel code: compile it as written, without our warnings. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wshadow"
#include "ule_reference.c"
#pragma GCC diagnostic pop

static uint64_t rng = 2017;

static u32 below(u32 bound)
{
	return (u32)(suite_next(&rng) % bound);
}

/* Give the FreeBSD thread the same history as the port's. */
static void load(struct thread *td, const struct ule_sched *ts)
{
	memset(td, 0, sizeof(*td));
	td->td_sched.ts_runtime = ts->runtime;
	td->td_sched.ts_slptime = ts->slptime;
	td->td_sched.ts_ltick = ts->ltick;
	td->td_sched.ts_ftick = ts->ftick;
	td->td_sched.ts_ticks = ts->ticks;
	td->td_pri_class = PRI_TIMESHARE;
}

/* A plausible td_sched: ftick < ltick <= now, ticks within the recorded window. */
static void random_history(struct ule_sched *ts, struct thread *td, s32 now)
{
	ts->runtime = below(3 * ULE_SLP_RUN_MAX);
	ts->slptime = below(4) == 0 ? ts->runtime : below(3 * ULE_SLP_RUN_MAX);
	if (below(8) == 0)
		ts->runtime = ts->slptime = 0;
	ts->ltick = now - (s32)below(2 * ULE_TICK_TARG);
	ts->ftick = ts->ltick - 1 - (s32)below(ULE_TICK_MAX);
	ts->ticks = (s32)below((u32)(ts->ltick - ts->ftick) << ULE_TICK_SHIFT);
	load(td, ts);
}

static void same(const struct ule_sched *ts, const struct thread *td, const char *what)
{
	if (ts->runtime == td->td_sched.ts_runtime && ts->slptime == td->td_sched.ts_slptime &&
	    ts->ticks == td->td_sched.ts_ticks && ts->ltick == td->td_sched.ts_ltick &&
	    ts->ftick == td->td_sched.ts_ftick)
		return;
	fprintf(stderr, "%s differs: port %u %u %d %d %d, FreeBSD %u %u %d %d %d\n", what,
		ts->runtime, ts->slptime, ts->ticks, ts->ltick, ts->ftick,
		td->td_sched.ts_runtime, td->td_sched.ts_slptime, td->td_sched.ts_ticks,
		td->td_sched.ts_ltick, td->td_sched.ts_ftick);
	assert(0);
}

static void differential(void)
{
	static struct proc nice0;

	for (int i = 0; i < 1000000; i++) {
		struct ule_sched ts, start;
		struct thread td;
		s32 now = 100000 + (s32)below(1000000), slice = (s32)below(16), port_slice;
		u32 sysload = below(12), idx = below(ULE_RQ_NQS), ridx = below(ULE_RQ_NQS);
		bool ridx_empty = below(2), port_end;

		random_history(&ts, &td, now);
		td.td_proc = &nice0;
		start = ts;

		assert(ule_interact_score(&ts) == sched_interact_score(&td));
		sched_priority(&td);
		assert(ule_priority(&ts) == td.td_priority);

		ule_interact_update(&ts);
		sched_interact_update(&td);
		same(&ts, &td, "sched_interact_update");

		ule_interact_fork(&ts);
		sched_interact_fork(&td);
		same(&ts, &td, "sched_interact_fork");

		ticks = now;
		ule_pctcpu_update(&ts, now, i & 1);
		sched_pctcpu_update(&td.td_sched, i & 1);
		same(&ts, &td, "sched_pctcpu_update");

		ref_tdq.tdq_sysload = (int)sysload;
		assert(ule_slice(sysload) == tdq_slice(&ref_tdq));

		/* sched_clock(): the port adds actual service where FreeBSD adds tickincr. */
		ts = start;
		load(&td, &start);
		td.td_proc = &nice0;
		td.td_sched.ts_slice = slice;
		port_slice = slice;
		ref_tdq.tdq_idx = (u_char)idx;
		ref_tdq.tdq_ridx = (u_char)ridx;
		ref_tdq.tdq_timeshare.rq_queues[ridx] = ridx_empty ? 0 : 1;
		sched_clock(&td);
		ts.runtime += ULE_TICKINCR;
		ule_advance_index(&idx, &ridx, ridx_empty);
		port_end = ule_stat_tick(&ts, &port_slice, now, sysload);
		same(&ts, &td, "sched_clock");
		assert(idx == ref_tdq.tdq_idx && ridx == ref_tdq.tdq_ridx);
		assert(port_slice == td.td_sched.ts_slice);
		assert(port_end == ((td.td_flags & TDF_SLICEEND) != 0));
		ref_tdq.tdq_timeshare.rq_queues[ridx] = 0;

		/* tdq_runq_add(): calendar slot of a batch priority, or the realtime queue. */
		td.td_priority = (u_char)(ULE_PRI_MIN_TIMESHARE + below(ULE_PRI_TIMESHARE_RANGE));
		ref_tdq.tdq_idx = (u_char)idx;
		ref_tdq.tdq_ridx = (u_char)ridx;
		tdq_runq_add(&ref_tdq, &td, 0);
		if (ule_interactive(td.td_priority))
			assert(ref_runq_slot == -1);
		else
			assert((s32)ule_timeshare_slot(td.td_priority, idx, ridx) == ref_runq_slot);
	}
}

static void worked_examples(void)
{
	struct ule_sched sleeper = { .runtime = 1000, .slptime = 9000 };
	struct ule_sched hog = { .runtime = 9000, .slptime = 1000 };

	/* Ranges derived in sched_ule.c from sys/priority.h. */
	assert(ULE_PRI_MAX_INTERACT == 151 && ULE_PRI_MIN_BATCH == 152);
	assert(ULE_SCHED_PRI_MIN == 172 && ULE_SCHED_PRI_RANGE == 32);
	assert(ULE_SLICE == 12 && ULE_SLICE_MIN == 2 && ULE_TICKINCR == 8062);

	/*
	 * Sleeping 90% scores 1000 / (9000 / 50) = 5. A thread that runs at least as much as
	 * it sleeps cannot be interactive at threshold 30, so FreeBSD returns 50 for it
	 * without computing 50 + 50 - 1000 / 180.
	 */
	assert(ule_interact_score(&sleeper) == 5);
	assert(ule_interact_score(&hog) == 50);
	assert(ule_priority(&sleeper) == 125 && ule_interactive(ule_priority(&sleeper)));
	assert(!ule_interactive(ule_priority(&hog)));

	/* Calendar: the best batch priority lands at the insert index, the worst just behind. */
	assert(ule_timeshare_slot(152, 10, 10) == 10);
	assert(ule_timeshare_slot(223, 10, 10) == 9);
	/* While ridx trails idx, a slot landing on ridx moves back one: 222 maps to offset 63,
	 * (63 + 7) % 64 = 6 = ridx, so it goes to 5. */
	assert(ule_timeshare_slot(152, 6, 6) == 6);
	assert(ule_timeshare_slot(222, 7, 6) == 5);

	/* Load: one thread keeps 12 ticks, three share 6 each, seven or more get 2. */
	assert(ule_slice(1) == 12 && ule_slice(3) == 6 && ule_slice(7) == 2);
}

/*
 * The calendar must keep rotating. A thread at the worst priority goes to the farthest slot
 * while a hog (priority 202) is requeued after every 12-tick slice and short batch threads come
 * and go. FreeBSD's indices bring its turn within about one rotation; without
 * ule_drain_index() they freeze once they differ, and it never runs.
 */
static int farthest_wait_ticks(void)
{
	unsigned int queued[ULE_RQ_NQS] = { 0 };
	u32 idx = 0, ridx = 0, target, slot;

	for (int tick = 0; tick < 100; tick++)
		ule_advance_index(&idx, &ridx, !queued[ridx]);
	/* A thread still queued at ridx when the index advances makes the two differ. */
	queued[ridx]++;
	ule_advance_index(&idx, &ridx, !queued[ridx]);
	assert(idx != ridx);
	target = ule_timeshare_slot(ULE_PRI_MAX_TIMESHARE, idx, ridx);
	queued[target]++;
	queued[ule_timeshare_slot(202, idx, ridx)]++;
	for (int tick = 0; tick < 5000; tick += 12) {
		for (slot = ridx; !queued[slot]; slot = (slot + 1) % ULE_RQ_NQS)
			;
		queued[slot]--;
		ule_drain_index(idx, &ridx, slot, !queued[slot]);
		if (slot == target && !queued[slot])
			return tick;
		for (int i = 0; i < 12; i++)
			ule_advance_index(&idx, &ridx, !queued[ridx]);
		queued[ule_timeshare_slot(202, idx, ridx)]++;
	}
	return -1;
}

int main(void)
{
	int wait = farthest_wait_ticks();

	worked_examples();
	assert(wait >= 0 && wait <= 2 * ULE_RQ_NQS);
	differential();
	puts("ULE policy checks passed (1,000,000 random histories match FreeBSD 11.1)");
	return 0;
}
