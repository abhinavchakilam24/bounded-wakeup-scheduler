// SPDX-License-Identifier: GPL-2.0
#ifndef BWB_TRACE_H
#define BWB_TRACE_H

#include "bwb_policy.h"

#define BWB_TRACE_MAGIC 0x4257425452414345ULL
/* Version 2 adds residual charges (BWB_T_RESIDUAL); version 1 traces never contain them. */
#define BWB_TRACE_VERSION 2
#define BWB_TRACE_LIMIT 100000
#define BWB_TRACE_FIELDS 10

enum bwb_trace_type {
	BWB_T_ENABLE = 1, BWB_T_SLEEP, BWB_T_ENQUEUE, BWB_T_DECISION,
	BWB_T_RUN, BWB_T_CHARGE, BWB_T_STOP, BWB_T_REFILL, BWB_T_END,
	BWB_T_DEADLINE,
};

enum bwb_trace_flags {
	BWB_T_BOOST = 1, BWB_T_ELIGIBLE = 2, BWB_T_COMPETITION = 4,
	BWB_T_RETAINED = 8, BWB_T_WAKEUP = 16, BWB_T_INTERRUPTED = 32,
	BWB_T_CONTINUED = 64, BWB_T_WAKE_PREEMPT = 128, BWB_T_RESIDUAL = 256,
};

struct bwb_trace_header {
	u64 magic, version, mode, cpu, slice_ns, period_ns, budget_ns, floor_ns;
};

struct bwb_trace_event {
	u64 type, cpu, tid, birth_ns, flags, time_ns;
	s64 credit_ns;
	u64 field[BWB_TRACE_FIELDS];
};

#endif
