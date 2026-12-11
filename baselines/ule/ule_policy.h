// SPDX-License-Identifier: GPL-2.0
/*
 * Per-core rules of FreeBSD 11.1 ULE (sys/kern/sched_ule.c, branch releng/11.1) as pure
 * arithmetic, in FreeBSD's own integer types and units: run and sleep time are hz ticks
 * shifted by SCHED_TICK_SHIFT, with hz = 1000 and stathz = 127 as on FreeBSD. Every
 * managed thread is nice 0 and in the timeshare class. ule_reference.c holds the
 * original functions; check_ule.c compares the two.
 *
 * Derived from sched_ule.c, which carries this notice:
 *
 * Copyright (c) 2002-2007, Jeffrey Roberson <jeff@freebsd.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
#ifndef ULE_POLICY_H
#define ULE_POLICY_H

/* The BPF caller includes its generated vmlinux.h first. */
#ifndef __BPF__
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t u64;
typedef uint32_t u32;
typedef int32_t s32;
#endif

#define ULE_HZ 1000
#define ULE_STATHZ 127
#define ULE_TICK_SHIFT 10
#define ULE_TICK_TARG (ULE_HZ * 10)			/* SCHED_TICK_TARG */
#define ULE_TICK_MAX (ULE_TICK_TARG + ULE_HZ)		/* SCHED_TICK_MAX */
#define ULE_SLP_RUN_MAX ((ULE_HZ * 5) << ULE_TICK_SHIFT)
#define ULE_SLP_RUN_FORK ((ULE_HZ / 2) << ULE_TICK_SHIFT)
#define ULE_INTERACT_HALF 50
#define ULE_INTERACT_THRESH 30				/* sched_interact */
/* sys/priority.h and the derived ranges of sched_ule.c. */
#define ULE_PRI_MIN_TIMESHARE 120
#define ULE_PRI_MAX_TIMESHARE 223
#define ULE_PRI_NRESV 40				/* PRIO_MAX - PRIO_MIN */
#define ULE_PRI_TIMESHARE_RANGE (ULE_PRI_MAX_TIMESHARE - ULE_PRI_MIN_TIMESHARE + 1)
#define ULE_PRI_INTERACT_RANGE ((ULE_PRI_TIMESHARE_RANGE - ULE_PRI_NRESV) / 2)
#define ULE_PRI_BATCH_RANGE (ULE_PRI_TIMESHARE_RANGE - ULE_PRI_INTERACT_RANGE)
#define ULE_PRI_MIN_INTERACT ULE_PRI_MIN_TIMESHARE
#define ULE_PRI_MAX_INTERACT (ULE_PRI_MIN_TIMESHARE + ULE_PRI_INTERACT_RANGE - 1)
#define ULE_PRI_MIN_BATCH (ULE_PRI_MIN_TIMESHARE + ULE_PRI_INTERACT_RANGE)
#define ULE_PRI_MAX_BATCH ULE_PRI_MAX_TIMESHARE
#define ULE_SCHED_PRI_MIN (ULE_PRI_MIN_BATCH + ULE_PRI_NRESV / 2)
#define ULE_SCHED_PRI_MAX (ULE_PRI_MAX_BATCH - ULE_PRI_NRESV / 2)
#define ULE_SCHED_PRI_RANGE (ULE_SCHED_PRI_MAX - ULE_SCHED_PRI_MIN + 1)
#define ULE_RQ_NQS 64
#define ULE_RQ_PPQ 4
/* sched_initticks(): 12 stat ticks (~94 ms), and a sixth of that under load. */
#define ULE_SLICE (ULE_STATHZ / 10)
#define ULE_SLICE_MIN (ULE_SLICE / 6)
#define ULE_SLICE_MIN_DIVISOR 6
/* One stathz tick in shifted hz ticks. */
#define ULE_TICKINCR ((ULE_HZ << ULE_TICK_SHIFT) / ULE_STATHZ)
#define ULE_NS_PER_TICK 1000000ULL
#define ULE_NS_PER_STATTICK (1000000000ULL / ULE_STATHZ)

/* One sample of a thread's interactivity, for the paper's penalty-over-time figures. */
struct ule_trace_event {
	u64 time_ns;
	s32 pid;
	s32 score;
	s32 priority;
	u32 runtime;
	u32 slptime;
};

/* The fields of struct td_sched that the per-core rules read and write. */
struct ule_sched {
	u32 runtime;	/* ts_runtime */
	u32 slptime;	/* ts_slptime */
	s32 ticks;	/* ts_ticks */
	s32 ltick;	/* ts_ltick */
	s32 ftick;	/* ts_ftick */
};

/* Actual CPU service in ts_runtime units. FreeBSD samples a tick; this charges exactly. */
static inline u32 ule_service_units(u64 ns)
{
	return (u32)(ns * (1U << ULE_TICK_SHIFT) / ULE_NS_PER_TICK);
}

/*
 * FreeBSD divides ints here, but both operands are never negative: ts_ticks and the
 * tick window stay non-negative. Classic BPF has no signed division, and unsigned
 * division gives the same result for these operands (check_ule.c compares both).
 */
static inline s32 ule_div(s32 a, s32 b)
{
	return (s32)((u32)a / (u32)b);
}

static inline u32 ule_max_u32(u32 a, u32 b)
{
	return a > b ? a : b;
}

/* sched_interact_score(); sched_interact equals SCHED_INTERACT_THRESH (30). */
static inline s32 ule_interact_score(const struct ule_sched *ts)
{
	u32 div;

	if (ULE_INTERACT_THRESH <= ULE_INTERACT_HALF && ts->runtime >= ts->slptime)
		return ULE_INTERACT_HALF;
	if (ts->runtime > ts->slptime) {
		div = ule_max_u32(1, ts->runtime / ULE_INTERACT_HALF);
		return (s32)(ULE_INTERACT_HALF + (ULE_INTERACT_HALF - (ts->slptime / div)));
	}
	if (ts->slptime > ts->runtime) {
		div = ule_max_u32(1, ts->slptime / ULE_INTERACT_HALF);
		return (s32)(ts->runtime / div);
	}
	return ts->runtime ? ULE_INTERACT_HALF : 0;
}

/* sched_interact_update(): keep run + sleep history near SCHED_SLP_RUN_MAX (5 s). */
static inline void ule_interact_update(struct ule_sched *ts)
{
	u32 sum = ts->runtime + ts->slptime;

	if (sum < ULE_SLP_RUN_MAX)
		return;
	if (sum > ULE_SLP_RUN_MAX * 2) {
		if (ts->runtime > ts->slptime) {
			ts->runtime = ULE_SLP_RUN_MAX;
			ts->slptime = 1;
		} else {
			ts->slptime = ULE_SLP_RUN_MAX;
			ts->runtime = 1;
		}
		return;
	}
	if (sum > (ULE_SLP_RUN_MAX / 5) * 6) {
		ts->runtime /= 2;
		ts->slptime /= 2;
		return;
	}
	ts->runtime = (ts->runtime / 5) * 4;
	ts->slptime = (ts->slptime / 5) * 4;
}

/* sched_interact_fork(): a child inherits at most SCHED_SLP_RUN_FORK of history. */
static inline void ule_interact_fork(struct ule_sched *ts)
{
	s32 sum = (s32)(ts->runtime + ts->slptime), ratio;

	if (sum > ULE_SLP_RUN_FORK) {
		ratio = ule_div(sum, ULE_SLP_RUN_FORK);
		ts->runtime /= (u32)ratio;
		ts->slptime /= (u32)ratio;
	}
}

/* sched_pctcpu_update(): the recent CPU-use estimate behind batch priorities. */
static inline void ule_pctcpu_update(struct ule_sched *ts, s32 now_ticks, bool run)
{
	if ((u32)(now_ticks - ts->ltick) >= ULE_TICK_TARG) {
		ts->ticks = 0;
		ts->ftick = now_ticks - ULE_TICK_TARG;
	} else if (now_ticks - ts->ftick >= ULE_TICK_MAX) {
		ts->ticks = ule_div(ts->ticks, ts->ltick - ts->ftick) *
			    (ts->ltick - (now_ticks - ULE_TICK_TARG));
		ts->ftick = now_ticks - ULE_TICK_TARG;
	}
	if (run)
		ts->ticks += (now_ticks - ts->ltick) << ULE_TICK_SHIFT;
	ts->ltick = now_ticks;
}

/* sched_priority() for a nice-0 timeshare thread. */
static inline s32 ule_priority(const struct ule_sched *ts)
{
	s32 score = ule_interact_score(ts), pri, total, ticks_pri;

	if (score < 0)
		score = 0;
	if (score < ULE_INTERACT_THRESH)
		return ULE_PRI_MIN_INTERACT +
		       ((ULE_PRI_MAX_INTERACT - ULE_PRI_MIN_INTERACT + 1) / ULE_INTERACT_THRESH) *
		       score;
	pri = ULE_SCHED_PRI_MIN;
	if (ts->ticks) {
		/* SCHED_PRI_TICKS(): recent CPU use spread over SCHED_PRI_RANGE levels. */
		total = ts->ltick - ts->ftick > ULE_HZ ? ts->ltick - ts->ftick : ULE_HZ;
		total = ule_div(total + ULE_SCHED_PRI_RANGE - 1, ULE_SCHED_PRI_RANGE) *
			ULE_SCHED_PRI_RANGE;
		ticks_pri = ule_div(ts->ticks >> ULE_TICK_SHIFT, ule_div(total, ULE_SCHED_PRI_RANGE));
		pri += ticks_pri < ULE_SCHED_PRI_RANGE - 1 ? ticks_pri : ULE_SCHED_PRI_RANGE - 1;
	}
	return pri;
}

static inline bool ule_interactive(s32 pri)
{
	return pri < ULE_PRI_MIN_BATCH;
}

/* tdq_slice(): stat ticks a thread may run, from the CPU's load including itself. */
static inline s32 ule_slice(u32 sysload)
{
	s32 load = (s32)sysload - 1;

	if (load >= ULE_SLICE_MIN_DIVISOR)
		return ULE_SLICE_MIN;
	if (load <= 1)
		return ULE_SLICE;
	return ule_div(ULE_SLICE, load);
}

/* Run queue of an interactive priority: runq_add() uses td_priority / RQ_PPQ. */
static inline u32 ule_realtime_queue(s32 pri)
{
	return (u32)pri / ULE_RQ_PPQ;
}

/* tdq_runq_add() for the timeshare calendar: offset by priority from the insert index. */
static inline u32 ule_timeshare_slot(s32 pri, u32 idx, u32 ridx)
{
	u32 slot = (u32)(ULE_RQ_NQS * (pri - ULE_PRI_MIN_BATCH) / ULE_PRI_BATCH_RANGE);

	slot = (slot + idx) % ULE_RQ_NQS;
	/* One slot between idx and ridx stays free while the old slots drain. */
	if (ridx != idx && slot == ridx)
		slot = (u32)(unsigned char)(slot - 1) % ULE_RQ_NQS;
	return slot;
}

/*
 * sched_clock() for the running thread, without its ts_runtime += tickincr: the port
 * charges actual service instead. Returns true when the thread has used its slice.
 */
static inline bool ule_stat_tick(struct ule_sched *ts, s32 *slice_ticks, s32 now_ticks,
				 u32 sysload)
{
	ule_pctcpu_update(ts, now_ticks, true);
	ule_interact_update(ts);
	if (++*slice_ticks >= ule_slice(sysload)) {
		*slice_ticks = 0;
		return true;
	}
	return false;
}

/* sched_clock(): each stat tick advances the insert index past a drained removal index. */
static inline void ule_advance_index(u32 *idx, u32 *ridx, bool ridx_empty)
{
	if (*idx == *ridx) {
		*idx = (*idx + 1) % ULE_RQ_NQS;
		if (ridx_empty)
			*ridx = *idx;
	}
}

/*
 * tdq_runq_rem() through runq_remove_idx(): while the indices differ, removing the last
 * thread of the ridx slot moves ridx on. Without this the calendar stops rotating.
 */
static inline void ule_drain_index(u32 idx, u32 *ridx, u32 slot, bool slot_empty)
{
	if (idx != *ridx && slot == *ridx && slot_empty)
		*ridx = (slot + 1) % ULE_RQ_NQS;
}

#endif
