# BWB running a workload in UTM

November 12, 2026. The scoped scheduler built, attached and ran live workloads in the Ubuntu ARM64 guest on kernel `7.0.0-38-generic`. The checked scope is equal-weight Linux threads explicitly enrolled on one benchmark vCPU. The loader, workload launcher and research harness run in userspace. Linux invokes the eBPF policy inside the kernel when managed tasks change scheduling state.

## Deployment and proof

The demonstration attached bounded BWB on CPU 0 with a 4 ms maximum slice, a 100 ms replenishment period, 20 ms of shared boost credit, and a 1 ms minimum boost grant. It launched `build/fibo 6` and `build/synthetic S1` using `build/enroll --cpu 0`. These captures are from the framebuffer of the actual UTM guest console.

![UTM guest while BWB is attached and both workloads are active](../../results/utm-live-demo.8JLL2SWd/utm-live.png)

The kernel reported `state=enabled`, `ops=bwb` and `enable_seq=93`. It reported policy 7 (`SCHED_EXT`) and CPU 0 affinity for both processes. Between two live checks Fibonacci's `schedstat` CPU service increased from 241.765 ms to 341.953 ms. The S1 worker records identify both Linux TIDs and confirm policy 7, CPU 0 and nice 0. [Console log](../../results/utm-live-demo.8JLL2SWd/console.log) · [S1 raw CSV](../../results/utm-live-demo.8JLL2SWd/demo/s1.csv)

![UTM guest showing request completion, trace validation and clean detach](../../results/utm-live-demo.8JLL2SWd/utm-done.png)

S1 completed 150 of 150 arrivals on time. Fibonacci completed 134,644 fixed-work chunks and received 5.234 seconds of guest CPU service. The trace checker passed 6,183 records, 1,543 decisions, 155 boost grants and 60 refills. One decision selected a different candidate because of the boost. The largest overrun was 19.083 µs on a 4 ms grant, and zero grants exceeded 10% in this run. After detach, the guest reported `sched_ext state=disabled`. [Fibonacci CSV](../../results/utm-live-demo.8JLL2SWd/demo/fibo.csv) · [Trace replay](../../results/utm-live-demo.8JLL2SWd/demo/trace.check) · [Individual grants](../../results/utm-live-demo.8JLL2SWd/demo-grants.log)

## Code and execution path

```mermaid
flowchart TD
    Loader["bwb.c attaches the BPF scheduler"] --> Kernel["Linux sched_ext on CPU 0"]
    Enroll["enroll.c pins and enrolls the workloads"] --> Kernel
    Kernel --> Enqueue["enqueue classifies a genuine wakeup"]
    Enqueue --> Ordinary["Ordinary dispatch queue"]
    Enqueue --> Wake["Wake-eligible dispatch queue"]
    Ordinary --> Dispatch["dispatch compares both heads and a retained task"]
    Wake --> Dispatch
    Dispatch --> Run["Run with a fair slice or a bounded boost grant"]
    Run --> Charge["Charge actual CPU service and update virtual runtime"]
    Run --> Timer["Boost timer requests rescheduling at expiry"]
    Charge --> Trace["Optional binary trace for offline replay"]
```

1. **Attachment and enrollment.** `bwb.c` configures and attaches the BPF struct operations through libbpf, reports the budget epoch, and drains the optional trace. `enroll.c` pins a process and sets `SCHED_EXT` before executing the workload. The partial-switch flag limits the policy to explicit participants. The BPF callbacks check the target affinity and equal-weight assumptions. The loader's unpinned link allows Linux to recover to its fair scheduler when the link goes away. [Loader](../../src/bwb.c) · [Launcher](../../src/enroll.c) · [Linux sched_ext documentation](https://docs.kernel.org/scheduler/sched-ext.html)
2. **Queues and selection.** `bwb_enqueue` puts each queued task into one kernel-owned dispatch queue. Both queues order tasks by the same fair virtual runtime. After genuine sleep and wake, a task has one opportunity for a boost. `dispatch_task` compares both queue heads and any retained previous task. Fair-only always takes the fair candidate. Uncapped can prefer a waking task with a finite slice. Bounded can prefer one under competition when the grant fits the available credit and the remainder of the period. [BPF callbacks](../../src/bwb.bpf.c) · [Shared selection arithmetic](../../include/bwb_policy.h)
3. **Accounting and deadline.** `charge` uses each task's cumulative kernel CPU-service counter and a single accounting cursor. Every charged nanosecond advances fair virtual runtime. Boost service also debits shared signed credit in bounded mode. A delayed stop can create debt, which is carried through later refills. A CPU-pinned high-resolution timer requests rescheduling at boost expiry. The timer requests action and the runtime counter supplies the amount to charge. [Policy code](../../src/bwb.bpf.c) · [Deadline diagnosis and validation](boost-deadline.md)
4. **State and checking.** Per-task state uses BPF task storage, which follows the task lifetime. The DSQs own runnable membership. The benchmark CPU owns budget mutations and the timer. Wakeups may sample policy state to decide whether to request a preemption, while dispatch recomputes eligibility and credit before granting one. The optional ring buffer collects records for the userspace checker, which validates selection, charges, grants and replenishment separately from the BPF policy. [Trace ABI](../../include/bwb_trace.h) · [Trace checker](../../analysis/check-trace.c)

For example, if the scheduler has 2.3 ms of credit with 1.5 ms left in the period, the grant is `min(4, 2.3, 1.5) = 1.5 ms`. It clears the 1 ms grant floor. If the task blocks after 0.4 ms of CPU service, its virtual runtime increases by 0.4 ms and credit falls to 1.9 ms. In the real S1 trace, TID 60045 received a 4 ms requested and installed slice on one episode and used only 64.084 µs of it. [Recorded grants](../../results/utm-live-demo.8JLL2SWd/demo-grants.log)

## What passed in the guest

| Check | Result |
|---|---|
| Core scheduler correctness | Fair-only, uncapped and bounded replay passed. Interruption handling, debt, wrong-affinity recovery, loader death and malformed and truncated traces were exercised. The 4 ms interruption test replayed 20 grants with zero exceeding 10% and a maximum overrun of 33.5 µs. |
| Serial workload screening | All 35 rows completed with the expected scheduler, worker counts and CPU placement. The frozen matrix includes four policies, S0–S6, and 10%, 20% and 30% boost budgets. Fixed-work and relative-arrival definitions matched across policies for S1, both S3 patterns and S6. |
| S3 budget phase | The early clustered run started 5 ms into the period and its trace replayed 613 grants and 17 refills. The late staggered run started 85 ms into the period, with each worker's first release at its configured offset. |
| Failure handling | The run index retained an unknown scenario, an incorrect worker population, an injected detach and a workload timeout. The mixed failure matrix completed its subsequent valid row. The timeout recorded workload status 124. |
| Kernel timeline | Independent kernel tracepoint collection succeeded in three S1 pilot trials and a final verification of the worker checks. The trace matched the worker TIDs to kernel wakeups and switches within the workload window. |
| Application workloads | Standalone Fibonacci, database-only and the two-, eight- and 80-client Sysbench/MySQL co-runs completed across all four policies. |

[Scheduler correctness](../../results/utm-research-verification-20261112/scheduler-check.console) · [Matrix index](../../results/utm-research-verification-20261112/matrix/run-index.tsv) · [S3 replay](../../results/utm-research-verification-20261112/matrix/S3-cluster-early/trace.check) · [Mixed failures](../../results/utm-research-verification-20261112/faults/run-index.tsv) · [Detach](../../results/utm-research-verification-20261112/detach-trial/run-index.tsv) · [Timeout](../../results/utm-research-verification-20261112/timeout-trial/run-index.tsv) · [Two-client database summary](../../results/utm-research-verification-20261112/db-small/summary.csv) · [Extended database summary](../../results/utm-research-verification-20261112/db-extended/summary.csv) · [Final guest state](../../results/utm-research-verification-20261112/trace-final.guest-state)

The overloaded S6 run at a 20% budget preserved every one of its 12,000 planned arrivals. It reported 1,620 on time, 6,053 late, 4,311 dropped and 16 pending. This is a screening example of why completion and miss counts belong beside latency percentiles. [S6 summary](../../results/utm-research-verification-20261112/matrix/S6-over-bounded/summary.csv)

The 80-client profile used a seven-second Fibonacci lead-in. The bounded run recorded 5,516 successful transactions, 167.44 ms p95 and 64 ignored errors reported by Sysbench. The measured Sysbench client consumed 34.24% of one vCPU on average during that run. These are individual screening observations. The raw logs preserve the error counts and the separate computation service measurements. [Bounded Sysbench log](../../results/utm-research-verification-20261112/db-extended/paper-80-bounded.sysbench) · [Fibonacci timeline](../../results/utm-research-verification-20261112/db-extended/paper-80-bounded.fibo.csv)

### One request in the kernel timeline

In the separate traced S1 trial, operation 1 of TID 64841 was planned for monotonic time 4106.757928291 s. The kernel recorded the wakeup at 4106.757985791 s and switched to that thread at 4106.757995707 s. The wake-to-switch delay was 9.916 µs. The operation finished at 4106.758071407 s, for a planned-arrival-to-completion time of 143.116 µs. These times distinguish scheduler delay from timer delivery and application work. [Raw kernel events](../../results/utm-research-verification-20261112/diagnostics/on-1/events.log) · [Worker timeline](../../results/utm-research-verification-20261112/diagnostics/on-1/timehist.log) · [Operation CSV](../../results/utm-research-verification-20261112/diagnostics/on-1/trial/S1-bounded/workload.csv)

The two three-pair observation pilots toggled kernel tracing and policy tracing separately. Untraced S1 p95 response ranged from 0.125 to 0.262 ms across the two pilots. Individual traced runs reached 4.788 ms with kernel tracing and 4.685 ms with policy tracing. The sample is small and includes VM variability. It supports keeping trace collection separate from the performance measurements. [Kernel-trace pilot](../../results/utm-research-verification-20261112/diagnostics/) · [Policy-trace pilot](../../results/utm-research-verification-20261112/policy-observation/run-index.tsv)

## What the workloads test

| Workload | Research question |
|---|---|
| S0 | How evenly do identical CPU-bound threads progress without a useful wakeup preference? |
| S1 | Can sparse, fixed-work periodic requests finish promptly while computation continues? |
| S2 | When many sleepers compete with a CPU worker, does the shared cap change background progress? |
| S3 | How do clustering and phase within a real budget period change competition and depletion? |
| S4 | How does frequently sleeping CPU work use the shared budget? |
| S5 | How do accounting and eligibility behave when a thread shifts between sleeping and continuous work? |
| S6 | At a fixed offered rate, how many requests complete, miss deadlines, drop, or remain pending? |
| Fibonacci and Sysbench/MySQL | How does the scheduler affect computation progress alongside real read-write transactions? |
| Hackbench | How does a secondary IPC and wakeup stressor behave across policies? |

## Remaining research gates

The timer-enabled implementation has passed the 4 ms interruption checks on this guest. The prior 1 ms stress profile had one out-of-tolerance grant in 150. The timer callback itself arrived roughly 148 µs late in that episode. Treat fine-grained timing conclusions as unresolved at that setting. [Timing evidence](boost-deadline.md)

The screening matrix and live demo are operational evidence. Publication-quality comparisons still need repeated paired trials, calibrated offered-load and budget sweeps, and validated request-level joins and runnable-gap analysis beyond the kernel-trace pilot. The current synthetic presets exercise up to 17 workers. The full 128-task study envelope remains unvalidated. The Sysbench profiles need paired application runs and CPU 1, I/O, lock and memory observations before making bottleneck or generalization claims. [Specification](../../PROJECT_SPEC.md) · [Reproduction commands and record schema](../reproduction.md)
