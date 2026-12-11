// SPDX-License-Identifier: GPL-2.0
#ifndef MODEL_COUNTERS_H
#define MODEL_COUNTERS_H

/* The BPF caller includes its generated vmlinux.h first. */
#ifndef __BPF__
#include <stdint.h>
typedef uint64_t u64;
#endif

/* Counters every baseline port exports in its .bss; the loader prints them by name. */
struct model_counters {
	u64 decisions;		/* dispatches that selected a task, including a retained one */
	u64 retained;		/* decisions that kept the still-runnable previous task */
	u64 preempt_kicks;	/* SCX_KICK_PREEMPT requests made by a wakeup rule */
	u64 failed_moves;	/* DSQ moves that lost a race and were retried */
	u64 service_ns;		/* CPU service charged to managed tasks */
	u64 unaccounted_gaps;	/* runs that began with uncharged service (BWB rule D4) */
	u64 unaccounted_ns;
	u64 residual_charges;	/* service accounted after a stopping callback, charged later */
	u64 residual_ns;
	u64 guard_events;	/* tasks dispatched by the starvation guard */
	u64 max_wait_ns;	/* longest queued wait observed before a task ran */
	u64 interactive_picks;	/* ULE: picks from the interactive run queue */
	u64 batch_picks;	/* ULE: picks from the timeshare run queue */
};

#endif
