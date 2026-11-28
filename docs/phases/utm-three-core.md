# Three-vCPU UTM benchmark rerun

November 13, 2026, America/New_York. The `bwb-three-vcpu` clone ran Ubuntu ARM64 kernel `7.0.0-38-generic` with three online guest CPUs and 3 GiB of RAM. The policy code still manages one benchmark CPU. Synthetic workers and the MySQL/Fibonacci pair ran on CPU 0. In the standard database runs, Sysbench and the BWB loader used CPU 1. An additional placement control put the loader on CPU 2. The single-CPU run had enrolled Sysbench in the tested policy on CPU 0. The comparison therefore measures a topology and placement change for MySQL. [Guest topology](../../results/utm-three-core-20261113/evidence/guest-topology) · [Single-CPU setup](utm-single-core.md)

## Synthetic workloads

The core matrix completed all 35 rows. An additional S1 policy trace passed. The table shows medians of three rotated untraced repeats on each topology. All BWB trials used the same 4 ms slice. S6 offered 12,000 requests per run. [Core matrix](../../results/utm-three-core-20261113/evidence/synthetic/run-index.tsv) · [Repeat matrix](../../results/utm-three-core-20261113/evidence/synthetic-repeat/run-index.tsv) · [Median and range for every metric](../../results/utm-three-core-20261113/evidence/synthetic-comparison.txt)

| Policy | S1 p95, ms, one → three CPUs | S6 on time, one → three CPUs | S6 dropped, three CPUs | S6 background chunks, three CPUs |
|---|---:|---:|---:|---:|
| Linux | 0.563 → 0.543 | 1,030 → 1,078 | 4,269 | 7,835 |
| Fair-only | 4.659 → 4.550 | 1,339 → 1,342 | 4,336 | 7,763 |
| Bounded 10% | | 1,341 → 1,296 | 4,462 | 7,708 |
| Bounded 20% | 0.133 → 0.127 | 1,509 → 1,588 | 4,330 | 7,807 |
| Bounded 30% | | 2,028 → 1,829 | 4,361 | 7,927 |
| Uncapped | 0.119 → 0.126 | 3,192 → 4,247 | 4,464 | 7,481 |

The spare CPUs left S1's typical latency almost unchanged because the wakeup worker and CPU worker still share CPU 0. Bounded p95 varied from 0.123 to 4.402 ms across its three runs. Fair-only ranged from 4.091 to 4.922 ms. In S6, median on-time counts increased across the bounded budgets, but the 30% result ranged from 1,245 to 1,918. Uncapped ranged from 2,729 to 5,099, and every policy dropped thousands of requests. Once a worker has a backlog, a new arrival can join the queue without a new Linux wakeup. The scheduler only offers a boost on a genuine sleep-to-wake transition. [Synthetic workload code](../../workloads/synthetic.c#L104)

In the separate 16-sleeper screening trial, bounded completed 21,169 background chunks and 7,730 sleeper requests. Uncapped completed 10,741 background chunks and 21,516 sleeper requests. That trade-off also appeared on one CPU. [Bounded screening row](../../results/utm-three-core-20261113/evidence/synthetic/S2-sixteen-bounded/summary.csv) · [Uncapped screening row](../../results/utm-three-core-20261113/evidence/synthetic/S2-sixteen-uncapped/summary.csv)

The S1 policy trace counted 157 grants and three picks that differed from the fair candidate. Its single-CPU counterpart also counted 157 grants and three different picks. Interruptions fell from 317 to five between those two traced runs. BWB can request an earlier scheduling decision on wakeup, which can lower wait even if the fair selector would pick that same thread once called. The bounded path also charges credit when it selects that same candidate. [Three-vCPU trace](../../results/utm-three-core-20261113/evidence/trace/S1-bounded/trace.check) · [Single-CPU trace](../../results/utm-single-core-20261113/evidence/trace-rerun/S1-bounded/trace.check) · [Wakeup preemption](../../src/bwb.bpf.c#L341)

Separate kernel tracepoint runs matched 150 wakeups per policy to the next switch onto the interactive thread. Wake-to-run p95 was 494 µs for Linux, 4,025 µs for fair-only, and 20 µs for bounded. These intervals begin at the kernel wakeup. The S1 response measurements also include timer delivery and request execution. The roughly 4 ms fair-only delay is consistent with waiting for a dispatch while the background worker uses its slice. [Wake-to-run measurements](../../results/utm-three-core-20261113/evidence/kernel-waits-summary.txt)

## MySQL and Fibonacci

Two standard rounds completed all 24 co-runs and eight Fibonacci-only controls. Each cell gives the median transactions/sec and the median trial p95 in ms. Each round used the same policy order. The 80-client runs had ignored SQL errors and the throughput figures count successful transactions. [Round 1](../../results/utm-three-core-20261113/evidence/database-r1/summary.csv) · [Round 2](../../results/utm-three-core-20261113/evidence/database-r2/summary.csv) · [Comparison with one CPU](../../results/utm-three-core-20261113/evidence/database-comparison.txt)

| Clients | Linux | Fair-only | Bounded 20% | Uncapped |
|---|---:|---:|---:|---:|
| 1 | 135 / 10.10 | 11 / 101.15 | 163 / 40.37 | 420 / 4.96 |
| 2 | 554 / 5.67 | 84 / 47.50 | 213 / 26.20 | 500 / 11.55 |
| 80 | 792 / 213.59 | 921 / 142.41 | 901 / 151.66 | 806 / 206.04 |

With one or two clients, moving Sysbench off the workload CPU coincided with much worse fair-only latency. Fibonacci's measured share of CPU 0 rose from 82.2% to 97.3% with one client and from 33.7% to 89.8% with two. Bounded increased MySQL throughput and reduced p95 versus fair-only at both loads, while giving Fibonacci more CPU than uncapped did. With 80 clients, both fair-only and bounded produced higher throughput and lower p95 than Linux in each standard round. They gave Fibonacci about 1.3% of CPU 0, compared with Linux's 8.3%. The database benefits are consistent with many runnable database threads winning ordinary fair time. Bounded's 20% cap applies to preferential service and gives a single background thread no fixed share of ordinary service.

Moving only the BWB loader to CPU 2 reproduced the one-client pattern at 11 transactions/sec for fair-only and 158 for bounded. The two-client results were 85 and 193 transactions/sec. At 80 clients the fair-only and bounded results were again close, while uncapped fell to 582 transactions/sec with 272.27 ms p95 and 13% Fibonacci CPU share. The uncapped result varied sharply across these short runs. The placement control ran once. [CPU 2 loader control](../../results/utm-three-core-20261113/evidence/database-controller-cpu2/summary.csv)

Keeping all three vCPUs online and returning Sysbench to CPU 0 brought one-client fair-only from 11 transactions/sec at 101 ms p95 to 92 at 16 ms. Two-client fair-only moved from 84 at 48 ms to 383 at 12 ms. In the 80-client control, Linux regained the throughput lead at 821 transactions/sec versus 649 for fair-only and 616 for bounded. This establishes that the placement and policy scope of Sysbench are important to the comparison. The control changes client affinity, client scheduling class in BWB trials, and whether the local socket handoff crosses CPUs. It does not identify which of those mechanisms explains the reversal. The CPU 0 client control ran once. [CPU 0 client control](../../results/utm-three-core-20261113/evidence/database-client-cpu0/summary.csv)

## What to test next

The wakeup rule is doing measurable work on a contended CPU. The next ablation should keep the 4 ms slice and compare current bounded BWB with a variant that keeps early wakeup reevaluation but only charges a boost when it changes the selected thread. Count early reschedule requests, actual wake-to-run delay, changed picks, and CPU time charged to each kind of grant. Run the same sparse and overload workloads against both versions. For MySQL, freeze the client placement and policy for the intended use case and rotate policy order across repeats. MySQL lock, I/O, and socket handoff timing would be needed to attribute the application results. The current rerun tests spare guest capacity and placement around a single managed CPU. Scheduling across multiple managed CPUs would require extending the policy first.
