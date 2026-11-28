# BWB implementation and guest validation

November 10, 2026. The single-CPU BWB implementation runs on the two-vCPU UTM guest with Ubuntu kernel `7.0.0-38-generic`. The operational checks cover fair-only, bounded, and uncapped scheduling. The timing acceptance gate remains open. See the [guest console screenshot](../../results/utm-correctness.5TBgy5yb/bwb-console.png), [console transcript](../../results/utm-correctness.5TBgy5yb/demo-console.log), and [raw validation directory](../../results/utm-correctness.5TBgy5yb/).

## Policy and kernel integration

- Tasks use kernel task storage and one of two virtual-time dispatch queues. Fair dispatch compares both queue heads and the retained previous task. An exact tie favors the previous task, then the ordinary head. Waking tasks can receive one boost after a genuine sleep. Execution consumes the opportunity even when fair scheduling selected the task.
- A dispatch records the proposed grant with the selected task. A run commits the grant. Retaining the previous task commits its next grant without depending on a fresh running callback. A single runtime cursor charges actual CPU service before a new decision or when execution stops. Fair virtual runtime advances on both paths.
- Bounded mode clips a boost to the smallest of the slice, positive credit, and time remaining in the period. Refills are lazy and capped. Overshoot becomes signed debt and reduces later refills. Changed-candidate counts distinguish choices that differ from fair selection from choices that use the boost path but would select the same task.
- Under partial switching, Linux can interrupt a BWB task. The pinned kernel normally leaves an interrupted task with slice remaining on its local queue. BWB charges that segment and clears the runnable task's remaining slice so the next scheduling decision goes through BWB. When kernel callback pairs resume an existing grant without enqueueing, BWB preserves its accounting mode. The loader uses the other available CPU for diagnostics.
- The launcher checks BWB identity and the enable sequence around enrollment. It starts a fresh command tree at nice 0 on the configured CPU. The BPF policy checks placement and priority at enable and enqueue. A scope violation invalidates the run and lets sched_ext fall back. The unpinned loader link also allows recovery on loader exit. This experiment uses explicit `SCHED_EXT` enrollment in a dedicated guest. It relies on the launcher and the guest workload configuration to define which commands participate.

## Evidence for the progress report

The screenshot is a capture of the guest's active tty1 framebuffer after executing the bounded smoke workload and replaying its trace. It shows **201 running callbacks**, **191 recorded decisions**, **14 boost grants**, **3 choices that differed from the fair choice**, and a final `disabled` state. The enable sequence advanced from 22 to 23 and stayed at 23 through detach. These are observations from that demonstration. [Raw demo trace](../../results/utm-correctness.5TBgy5yb/demo.bin)

| Check | Observed result |
|---|---|
| Build and unit tests | Guest compilation against its kernel BTF and the pinned sched_ext headers passed. Host and guest policy fixtures passed. |
| Fair-only | The trace checker verified 217 decisions and 9 retained selections with zero boost service in the validation trial. |
| Bounded and uncapped | The checker verified actual boost service and observed choices that differed from the fair choice in both modes. |
| Debt and refill | The intentional 1 ns diagnostic reached −19,374 ns and observed 85 refills while in debt. Fair work progressed during that run. |
| Interruption and yield | A normal Linux CPU worker interrupted two BWB tasks. Both workloads finished, and the trace checker verified the accounting. The exercised BWB workload completed 30 sleep, CPU-service, and yield cycles. |
| Scope and recovery | Inactive enrollment and wrong-CPU enrollment were rejected. Wrong-CPU enrollment produced a failed loader exit and restored Linux scheduling. SIGKILL also detached the loader. |
| Trace validity | The checker rejected a truncated trace and a deliberately corrupted fair-service total. The loader rejected an existing trace path and its checksum stayed unchanged. |

The validation files are retained under [validated](../../results/utm-correctness.5TBgy5yb/validated/). Development attempts are in separate directories, including the initial recovery test that expected a more specific kernel error message than the implementation emitted. The final scope check reports the failure at enrollment.

## Timing gate

In the interruption trial, the largest recorded overrun was **0.927 ms on a 4 ms grant**, or **23.2%**. Sixteen of 18 boost episodes exceeded 10% of their requested grant. The guest reports `CONFIG_HZ=1000`. The separate CPU-clock probe found 125 ns minimum and 209 ns p95 positive read increments. That probe measures clock observations. The grant enforcement envelope remains unresolved. The trace confirms that actual service and resulting debt were accounted for. Report the scheduler as operational and the timing measurements as diagnostic. The earlier 120-trial study used the previous build and remains screening evidence. [Interruption replay](../../results/utm-correctness.5TBgy5yb/validated/interruption.check) · [Clock probe](../../results/utm-correctness.5TBgy5yb/validated/clock.log)

## Reproduce inside the UTM guest

```sh
make check-environment check-policy scheduler workloads
sudo make check-scheduler RESULT_DIR=results/new-validation
```

For a shorter demonstration, start with sched_ext disabled.

```sh
make scheduler build/check-trace
sudo sh scripts/check-fair.sh 0 --mode bounded \
    --period-ns 100000000 --budget-ns 20000000 --grant-floor-ns 1000000 \
    --trace /tmp/bwb-demo-new.bin
build/check-trace /tmp/bwb-demo-new.bin
cat /sys/kernel/sched_ext/state
```

Tracing is opt-in. The v1 trace stores the configuration, per-task identities and events, candidate heads and grants, service deltas, refills, and final counters. The writer bounds capture at 100,000 events. The independent checker rejects loss, truncation, failed detach, inconsistent grants, invalid service deltas, and budget or counter mismatches. The checker replays the recorded kernel queue heads. It does not infer runnable-to-run latency or independently reconstruct every queue member. The trace is for correctness checking, so use a separate untraced run for performance measurements.

## Final regression pass

The final run repeated the correctness suite with the checker requiring a single active task on the target CPU. It also killed the loader while an enrolled Fibonacci workload was live. The link detached and the worker completed under Linux. The [final checks](../../results/utm-correctness.5TBgy5yb/final-check/) include the worker output and the expected wrong-affinity error.

The same build then completed **16 synthetic regression trials** across S0-two, S1, S2-sixteen and S6-over, plus **eight application regression trials** across isolated Fibonacci and the two-client MySQL co-run. Each MySQL snapshot during the co-run checked all 28 server threads. These runs establish integration on the revised implementation. Each configuration had one observation in this regression pass. The guest ended with sched_ext disabled, enable sequence 48, and no MySQL process. [Synthetic regression](../../results/utm-correctness.5TBgy5yb/regression-synthetic/) · [MySQL regression](../../results/utm-correctness.5TBgy5yb/regression-db/) · [Final guest state](../../results/utm-correctness.5TBgy5yb/final-state.log)

The repeat of the interruption fixture verified 20 boost grants, 17 overruns above 10%, and a worst overrun of **1.000 ms on a 4 ms grant**. The intentionally tiny-budget fixture reached −18,666 ns and replayed 90 refills while credit was negative. Both traces passed the accounting invariants. [Final interruption trace check](../../results/utm-correctness.5TBgy5yb/final-check/interruption.check) · [Final debt trace check](../../results/utm-correctness.5TBgy5yb/final-check/debt.check)

## Follow-up on slice timing

The [boost deadline follow-up](boost-deadline.md) adds a high-resolution rescheduling timer. In five repeated UTM tests, the original 4 ms profile met the 10% target on all 108 grants. The separate 1 ms profile missed once in 150 grants. The results above document the earlier scheduler build.
