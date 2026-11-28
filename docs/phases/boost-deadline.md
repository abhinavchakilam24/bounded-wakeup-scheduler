# Boost deadline enforcement

The original UTM interruption trace showed 17 of 20 boosted episodes exceeding 10% of their grant, with a maximum overrun of 1.000 ms on a 4 ms grant. The trace checker reconciled the charged CPU service, virtual runtime, credit and refills. The recorded 4 ms requests often consumed roughly 4.5–5.0 ms. [Original trace check](../../results/utm-correctness.5TBgy5yb/final-check/interruption.check)

The pinned guest kernel's `update_curr_scx()` deducts actual runtime from the kernel slice. Its `task_tick_scx()` requests rescheduling once it sees an empty slice. The guest uses `CONFIG_HZ=1000`. A boost starting between ticks could continue after consuming its grant until the next tick or another scheduling event. That accounts for the nearly one-tick overshoot in the old traces. The new traces also record the installed kernel slice and independently check it against the staged boost grant. [Guest kernel excerpts](../../results/utm-boost-deadline.vwySpkpl/slice-path.log) · [Per-grant validation](../../results/utm-boost-deadline.vwySpkpl/timing/deadline-4ms-5/interruption.check)

BWB now arms a high-resolution BPF timer on the benchmark CPU when boosted execution starts. A task continuing the same grant arms the timer for its remaining service. If the timer callback finds the boost active at its deadline, it requests rescheduling. The timer uses elapsed time for that request. The kernel CPU runtime counter still determines the charge, so early interruption consumes only service actually delivered and late interruption can produce signed debt. Both boost modes use the same timer. The timer mechanism follows the pinned sched_ext `scx_central` example. [Scheduler code](../../src/bwb.bpf.c) · [Linux v7.0 timer helper](https://github.com/torvalds/linux/blob/v7.0/kernel/bpf/helpers.c)

## Guest results

Five rounds interleaved the previous build and the new build on the same Linux guest with the same sleep, compute, yield, and interruption workload. The 4 ms comparison kept the 20 ms budget, 100 ms period, and 1 ms grant floor. The 1 ms profile varied only the maximum slice. Each binary trace independently passed selection, actual-service accounting, and budget replay. The timing column counts grants exceeding the original 10% target.

| Build and maximum slice | Runs | Boost grants | Over 10% | Largest overrun |
|---|---:|---:|---:|---:|
| Previous build, 4 ms | 5 | 95 | 79 | 1,003.083 µs |
| Deadline timer, 4 ms | 5 | 108 | 0 | 81.167 µs |
| Deadline timer, 1 ms | 5 | 150 | 1 | 168.708 µs |

[Trace replay summary](../../results/utm-boost-deadline.vwySpkpl/replay.log) · [Raw traces and per-grant logs](../../results/utm-boost-deadline.vwySpkpl/timing/)

The 1 ms exception had a recorded kernel slice of exactly 1,000,000 ns and charged 1,168,708 ns of service. The timer callback began 147,616 ns after its deadline. The previous episode was charged and ended approximately 16 µs after that callback began. This localizes most of that overrun to timer delivery, with the trace accounting for the full CPU delta. The pinned kernel implements BPF timer callbacks in softirq context. The evidence does not identify whether the specific delivery delay came from guest interrupt handling or host scheduling. The 1 ms configuration remains outside the validated timing range. [Outlier trace](../../results/utm-boost-deadline.vwySpkpl/timing/deadline-1ms-1/interruption.check) · [Linux v7.0 timer helper](https://github.com/torvalds/linux/blob/v7.0/kernel/bpf/helpers.c)

The complete guest correctness suite passed, including the forced 1 ns debt diagnostic, wrong-affinity recovery, and loader exit. The debt diagnostic charged the overrun and replayed 85 refills with a negative balance. The timer-enabled scheduler completed 12 untraced synthetic and eight Fibonacci/MySQL regression trials. The guest ended with sched_ext disabled and no private MySQL process. The earlier benchmark dataset remains evidence for the previous implementation. [Correctness suite](../../results/utm-boost-deadline.vwySpkpl/timer-final/) · [Synthetic regression](../../results/utm-boost-deadline.vwySpkpl/timer-synthetic/) · [Application regression](../../results/utm-boost-deadline.vwySpkpl/timer-db/) · [Guest state](../../results/utm-boost-deadline.vwySpkpl/final-state.log)

## Reproduce

Run from the project root in the two-vCPU Linux guest.

```sh
sudo make check-scheduler RESULT_DIR=results/new-deadline-validation
sudo sh scripts/check-boost-timing.sh results/new-1ms-validation 1000000
```

The full suite enforces the 10% timing target for the 4 ms interruption workload. The standalone timing fixture records per-grant results and replays the accounting. Its `over_10pct` field reports timing misses independently of the replay status.
