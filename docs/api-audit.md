# sched_ext API audit

Status: upstream reference review. Installed-kernel validation is pending.

- Linux 7.0 documents partial switching via `SCX_OPS_SWITCH_PARTIAL`, with explicit `SCHED_EXT` enrollment and higher precedence for normal fair-class work. Verify both an enrolled and an unenrolled thread with the installed kernel's per-thread scheduling state.
- Inspect installed BTF and matching kernel source for the signatures and callback allowlists for task storage, DSQ iteration and moves, per-move slice changes, idle kicks and preempt kicks. The chosen task must be the one moved, even when a queue head changes between inspection and transfer.
- Audit whether `dispatch` observes a charged, still-runnable previous task before `stopping`. Verify slice renewal, whether `running` repeats on retention, and that subsequent accounting observes only new service.
- Verify the sleep indication in `quiescent` and the matching wake flag. Test initial enrollment, yield, ordinary preemption and property changes separately.
- Verify singleton target affinity, enrollment lifetime and inheritance, the watchdog timeout, and independent recovery before a finite attach. Capture scheduler identity and enable sequence around the attach/detach smoke test.

Reference: [Linux 7.0 sched_ext documentation](https://docs.kernel.org/7.0/scheduler/sched-ext.html).

## Live compatibility exercised

The policy object compiled against `vmlinux.h` generated from the running Ubuntu kernel. The loader uses the pinned reference helper to initialize compatibility enums and the hotplug sequence. The kernel accepted the programs and exercised task storage, DSQ iterator moves, per-move slices, and partial switching during the smoke runs. Retention counters show that the retention branch executed. A per-decision trace is still required to verify exact callback order, dispatch minima and runtime conservation. The default watchdog remained enabled. The loader link was detached by a normal signal and kernel state was checked afterward.
