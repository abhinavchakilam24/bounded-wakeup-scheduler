// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal FIFO policy. It measures the cost of the sched_ext framework, task storage
 * and service accounting that every port pays, with no ordering logic of its own.
 */
#include <scx/common.bpf.h>

#include "model_common.bpf.h"

#define FLOOR_DSQ 0
/* Same maximum slice as BWB, so switch rates stay comparable. */
#define FLOOR_SLICE_NS 4000000ULL

struct task_state {
	struct model_task model;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_state);
} task_states SEC(".maps");

static __always_inline struct model_task *model_task_of(struct task_struct *p)
{
	struct task_state *state = bpf_task_storage_get(&task_states, p, 0, 0);

	return state ? &state->model : NULL;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(floor_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	return bpf_task_storage_get(&task_states, p, 0,
				    BPF_LOCAL_STORAGE_GET_F_CREATE) ? 0 : -12;
}

void BPF_STRUCT_OPS(floor_enable, struct task_struct *p)
{
	struct model_task *t = model_task_of(p);

	if (!t) {
		scx_bpf_error("missing task state for %d", p->pid);
		return;
	}
	if (model_valid_scope(p))
		model_enable(p, t);
}

void BPF_STRUCT_OPS(floor_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct model_task *t = model_task_of(p);
	u64 residual_ns;

	if (!t) {
		scx_bpf_error("missing enqueue state for task %d", p->pid);
		return;
	}
	if (!model_valid_scope(p) || !model_charge_residual(p, t, &residual_ns))
		return;
	model_queued(t);
	scx_bpf_dsq_insert(p, FLOOR_DSQ, FLOOR_SLICE_NS, enq_flags);
	model_kick(enq_flags);
}

void BPF_STRUCT_OPS(floor_dispatch, s32 cpu, struct task_struct *prev)
{
	if (cpu != target_cpu)
		return;
	if (model_guard_due()) {
		if (model_guard_move(FLOOR_DSQ, true)) {
			counters.decisions++;
			return;
		}
		model_guard_done();
	}
	if (scx_bpf_dsq_move_to_local(FLOOR_DSQ))
		counters.decisions++;
}

void BPF_STRUCT_OPS(floor_running, struct task_struct *p)
{
	struct model_task *t = model_task_of(p);

	if (!t || bpf_get_smp_processor_id() != (u32)target_cpu) {
		scx_bpf_error("unexpected running task %d", p->pid);
		return;
	}
	model_running(p, t);
}

void BPF_STRUCT_OPS(floor_stopping, struct task_struct *p, bool runnable)
{
	struct model_task *t = model_task_of(p);
	u64 delta_ns;

	if (!t || bpf_get_smp_processor_id() != (u32)target_cpu) {
		scx_bpf_error("unexpected stopping task %d", p->pid);
		return;
	}
	model_charge(p, t, &delta_ns);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(floor_init)
{
	return scx_bpf_create_dsq(FLOOR_DSQ, -1);
}

void BPF_STRUCT_OPS(floor_exit, struct scx_exit_info *ei)
{
	model_exit(ei);
}

SEC(".struct_ops.link")
struct sched_ext_ops floor_ops = {
	.init_task = (void *)floor_init_task,
	.enable = (void *)floor_enable,
	.enqueue = (void *)floor_enqueue,
	.dispatch = (void *)floor_dispatch,
	.running = (void *)floor_running,
	.stopping = (void *)floor_stopping,
	.init = (void *)floor_init,
	.exit = (void *)floor_exit,
	.flags = SCX_OPS_SWITCH_PARTIAL | SCX_OPS_ENQ_EXITING |
		 SCX_OPS_ENQ_MIGRATION_DISABLED | SCX_OPS_ENQ_LAST,
	.dispatch_max_batch = 1,
	.name = "floor",
};

char LICENSE[] SEC("license") = "GPL";
