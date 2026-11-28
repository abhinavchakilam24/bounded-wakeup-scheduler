# Single-CPU UTM benchmark rerun

November 13, 2026, America/New_York. The Ubuntu ARM64 guest ran kernel `7.0.0-38-generic` with CPU 1 temporarily offline. Linux reported CPU 0 as the only online CPU. The loader, Sysbench, MySQL, and Fibonacci shared that CPU. Sysbench inherited the tested policy on CPU 0. BWB used a 4 ms maximum slice. The default bounded configuration used 20 ms of boost credit per 100 ms with a 1 ms grant floor. The guest returned to CPUs `0-1` online with sched_ext disabled. [Topology](../../results/utm-single-core-20261113/evidence/guest-topology) · [Final state](../../results/utm-single-core-20261113/evidence/trace-guest-final)

## Synthetic workloads

All 34 untraced matrix rows and all 30 additional S1 and S6 repeats completed with placement and policy checks. The original trace stalled and is preserved separately. The table uses the median of three rotated runs per configuration. S1 measures a periodic thread competing with a continuous CPU worker. S6 offers 12,000 requests at a fixed rate under overload. [Original matrix](../../results/utm-single-core-20261113/evidence/synthetic/run-index.tsv) · [Repeat matrix](../../results/utm-single-core-20261113/evidence/synthetic-repeat/run-index.tsv)

| Policy | S1 p95 response, ms | S1 background chunks | S6 on time | S6 dropped | S6 background chunks |
|---|---:|---:|---:|---:|---:|
| Linux | 0.563 | 38,120 | 1,030 | 4,696 | 7,398 |
| Fair-only | 4.659 | 38,520 | 1,339 | 4,299 | 7,819 |
| Bounded 10% | | | 1,341 | 4,446 | 7,681 |
| Bounded 20% | 0.133 | 38,392 | 1,509 | 4,489 | 7,651 |
| Bounded 30% | | | 2,028 | 4,464 | 7,719 |
| Uncapped | 0.119 | 38,452 | 3,192 | 4,594 | 7,451 |

S1 bounded p95 ranged from 0.127 to 0.134 ms. Fair-only ranged from 4.088 to 69.809 ms and uncapped from 0.094 to 63.270 ms. S6 on-time counts ranged from 1,257 to 1,343 at 10%, 1,507 to 1,654 at 20%, and 1,914 to 2,188 at 30%. All S6 configurations still dropped thousands of requests. In the separate 16-sleeper screening run, bounded gave the background worker 26,065 chunks versus 11,225 with uncapped, while sleeper completions fell from 21,505 to 9,693. [16-sleeper summaries](../../results/utm-single-core-20261113/evidence/synthetic/S2-sixteen-bounded/summary.csv)

## MySQL and Fibonacci

A client is a Sysbench worker using its own MySQL connection. Two clients can keep two transactions in flight, including while one waits for the server or I/O. All of that work shares the one online CPU. The one- and two-client comparisons use four measured seconds after a one-second Fibonacci lead-in. The 80-client comparison uses six measured seconds after a seven-second lead-in. Each table cell reports transactions/sec and p95 transaction latency in ms from the completed retry. The earlier attempt independently completed the one- and two-client rows. [Database summary](../../results/utm-single-core-20261113/evidence/database-retry/summary.csv) · [First attempt](../../results/utm-single-core-20261113/evidence/database/summary-completed.csv)

| Clients | Linux | Fair-only | Bounded 20% | Uncapped |
|---|---:|---:|---:|---:|
| 1 | 409 / 4.41 | 122 / 15.00 | 257 / 11.24 | 506 / 4.74 |
| 2 | 714 / 5.28 | 462 / 11.24 | 507 / 10.65 | 576 / 12.98 |
| 80 | 734 / 235.74 | 603 / 240.02 | 655 / 257.95 | 621 / 292.60 |

With one client, bounded brought Fibonacci's measured CPU share from 82.2% to 66.5% while roughly doubling database throughput relative to fair-only. Two clients gave the database more concurrent runnable work. Under fair-only, Fibonacci's measured share was already down to 33.7%, and bounded gained roughly 10% in database throughput. At 80 clients, Linux led both throughput and p95. The 80-client trial per policy recorded 43 to 95 ignored SQL errors, and bounded Fibonacci CPU share fell below 1%. BWB shares CPU across runnable threads, and its budget caps preferential service. MySQL and Sysbench can win much of the ordinary fair service when they have many runnable threads. Lock, I/O, and client wait measurements would be needed to attribute the 80-client p95 result.

## Defects and policy behavior

- The first traced trial stalled in `enroll`. The trace consumer shared the CPU with the workload and each new ring event could wake the normal-class consumer, interrupting the BWB task and generating more trace events. Over eight million running callbacks occurred before recovery. The loader now drains batches on a timer when it shares the workload CPU. Both retried traces passed with zero lost records reported by the replay. The failed trace and its diagnostic snapshot are retained. [Stall snapshot](../../results/utm-single-core-20261113/trace-stall.txt) · [Loader fix](../../src/bwb.c) · [Trace rerun](../../results/utm-single-core-20261113/evidence/trace-rerun/run-index.tsv)
- The first 80-client database attempt stopped when a connection thread disappeared during `/proc` inspection. The runner now skips exited threads and still checks policy, nice, and affinity for the live threads, including the server leader. The full retry completed. [Failed attempt](../../results/utm-single-core-20261113/evidence/database-run.log) · [Completed rows](../../results/utm-single-core-20261113/evidence/database-retry/completed.log)
- S1 trace replay counted 157 boost grants but only three selections different from the fair choice at that dispatch. The boost can also request an earlier scheduling decision on wakeup. This explains how response can improve even when the fair rule would choose the same thread once invoked. It also exposes a budget question. Bounded BWB charges CPU time for boosts that leave the chosen thread unchanged. A follow-up should measure the benefit of early reevaluation and the cost of charging same-choice grants independently. [S1 trace](../../results/utm-single-core-20261113/evidence/trace-rerun/S1-bounded/trace.check) · [Selection and grant code](../../include/bwb_policy.h#L145)
- The 4 ms slice is much longer than the work of a sparse synthetic request and the 0.5 ms arrival interval in overload. A backlog can keep workers runnable, so subsequent requests can arrive without a new wakeup or boost opportunity. This makes a budget sweep workload-dependent. The current run varied the budget for S6 and held the slice fixed.

To reproduce from the project root with CPU 0 verified as the only online CPU, run `sh scripts/run.sh experiments/core.tsv NEW_SYNTHETIC_DIRECTORY` and `bash scripts/run-database.sh NEW_DATABASE_DIRECTORY vm-one vm-small paper-80` as root. The saved launch scripts record the CPU checks and order. These are guest screening results. An isolated physical Linux core and repeated 80-client trials remain unmeasured. [Raw run bundle](../../results/utm-single-core-20261113/)
