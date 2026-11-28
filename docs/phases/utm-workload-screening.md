# UTM workload screening

Run bundle: [raw results](../../results/utm-research.RAGMOzPW/). Guest kernel `7.0.0-38-generic`, ARM64 Ubuntu, two guest CPUs. Source and build metadata are preserved with the run. Status **PARTIAL** for the project acceptance gates. These runs screen workloads and produce comparisons for follow-up.

## 1. Fixed-work calibration

The [Fibonacci kernel](../../workloads/fibo.h) performs an exact number of unsigned recurrence steps and carries an observable checksum forward. The calibration collected 100 isolated samples per size on CPU 0.

| Steps per operation | Median thread CPU time | p95 thread CPU time |
|---:|---:|---:|
| 30,000 | 9.92 µs | 9.96 µs |
| 120,000 | 39.00 µs | 39.25 µs |
| 480,000 | 155.25 µs | 171.08 µs |

These are userspace CPU-clock observations. We still need clock increment distributions, kernel-accounting comparisons and per-grant overshoot measurements to validate fine-grained budget enforcement.

## 2. Synthetic matrix

The [synthetic harness](../../workloads/synthetic.c) precreates real Linux threads and synchronizes them at a barrier. Each trial uses CPU 0 and a 1.5 s nominal observation window. Work is fixed per operation and output is deferred. Linux default, BWB fair-only, BWB bounded, and BWB uncapped ran once per case, with policy order rotated between cases. BWB used a 4 ms slice. The bounded setting used 20 ms credit per 100 ms with a 1 ms minimum grant.

| Family | Executed cases | Comparison |
|---|---|---|
| S0 | 1, 2, 4 and 8 CPU workers plus isolated sleeper | Throughput, service balance and an uncontended timer baseline |
| S1 | One periodic sleeper plus one CPU worker | Latency under sparse interactive demand |
| S2 | 4 or 16 think-time workers plus one CPU worker | Wakeup load and background progress |
| S3 | Clustered, staggered, and delayed clustered releases | Equal offered counts with different release shapes |
| S4 | 30,000-step or 480,000-step bursts with 0.2 ms sleeps | Sensitivity to work between voluntary sleeps |
| S5 | Sleep, sustained compute, then sleep | Within-run phase transition |
| S6 | Four streams at 6, 1 or 0.5 ms intervals and four pending slots per stream | Fixed offered load, deadline misses, drops and pending work |

All 68 initial runs completed. The [summary CSV](../../results/utm-research.RAGMOzPW/synthetic-summary.csv) has one row per case and policy. The raw files record one worker summary and all interactive outcomes. Outcome codes 0–3 mean on time, late, dropped and pending. Closed-loop runs measure responses from the planned end of each think time. Their completion counts depend on the policy. Open-loop arrivals follow an absolute schedule and can queue without generating an additional kernel wakeup. The S3 delayed case offsets releases relative to workload start. Actual phase relative to the budget epoch was not measured.

| Case and metric | Linux | Fair-only | Bounded | Uncapped |
|---|---:|---:|---:|---:|
| S0 four CPU workers, total chunks | 39,093 | 38,999 | 39,063 | 37,828 |
| S1 p95 response | 0.599 ms | 4.125 ms | 0.116 ms | 0.127 ms |
| S2 sixteen sleepers, background chunks | 17,634 | 33,625 | 27,342 | 12,237 |
| S2 sixteen sleepers, sleeper completions | 19,509 | 4,784 | 10,008 | 21,626 |
| S3 clustered, p95 response | 0.886 ms | 5.091 ms | 0.423 ms | 0.383 ms |
| S3 staggered, p95 response | 0.145 ms | 3.904 ms | 1.935 ms | 0.117 ms |
| S6 high, on time out of 6,000 | 4,654 | 1,387 | 2,673 | 5,825 |
| S6 high, dropped / pending | 1 / 6 | 1,337 / 4 | 859 / 12 | 58 / 0 |

In S2, bounded had about 2.23× uncapped background progress and 46% as many sleeper completions. The fixed-arrival S6 case also showed a trade-off. Bounded completed more background work than uncapped (17,488 versus 12,997 chunks) while meeting fewer deadlines. S6-high offered roughly 0.62 CPU equivalents of interactive work using the isolated median, plus continuous background demand. It represents overload under contention. Response percentiles in the CSV cover completed requests and should be read alongside dropped and pending counts.

## 3. Hackbench

The guest ran all 16 combinations of pipe/socket transport, alone/with Fibonacci, and four policies. One group used four senders and four receivers and 2,000 loops in process mode. This measures IPC workload completion. The 295 ms uncapped pipe-alone result contrasts with 18 ms for the uncapped co-run. With one observation per configuration, that gap is an outlier to investigate before attributing it to the policy.

| Case | Linux | Fair-only | Bounded | Uncapped |
|---|---:|---:|---:|---:|
| Pipe, alone | 14 ms | 13 ms | 69 ms | 295 ms |
| Pipe, with Fibonacci | 17 ms | 14 ms | 18 ms | 18 ms |
| Socket, alone | 21 ms | 21 ms | 58 ms | 22 ms |
| Socket, with Fibonacci | 24 ms | 21 ms | 24 ms | 22 ms |

## 4. Fibonacci and Sysbench/MySQL

This is an adaptation of the 80-client, seven-second Fibonacci lead-in experiment from [The Battle of the Schedulers](https://www.usenix.org/conference/atc18/presentation/bouron). The workloads here use the project Fibonacci recurrence and MySQL 8.4.11 with the official Sysbench 1.0.20 [read/write OLTP script](https://github.com/akopytov/sysbench/blob/master/src/lua/oltp_read_write.lua). The paper-shaped profile uses 80 client threads and a six-second timed database run. The VM-sized co-runs use two or eight clients, a one-second Fibonacci lead-in and four timed database seconds. The isolated controls use three seconds of Fibonacci or four seconds of two-client OLTP.

The database runner recreates one 10,000-row table and warms it for one second before each trial. The server uses a private Unix socket with networking disabled, a 128 MiB buffer pool, a 64 MiB redo-log capacity, synchronous InnoDB commit logging, and binary logging disabled. MySQL and Fibonacci contend on CPU 0. Sysbench runs on CPU 1. Thread snapshots verify the kernel CPU mask, scheduling policy and nice value before and during the client workload. The scheduler remains attached through each measured BWB trial, as checked by the sched_ext identity and enable sequence.

The first attempt failed at MySQL startup because the core package's default file import directory was absent. The private server now disables SQL file import and export. On the next attempt BWB detached after rejecting a MySQL thread at its equal-priority or affinity check. The matched server launcher removes `CAP_SYS_NICE` for all four policies so MySQL cannot raise a helper's priority. A shell quoting error and a subsequent thread-snapshot validation failure were retained as separate attempts. The final snapshot reads the kernel's per-thread procfs fields directly. The [initial startup logs](../../results/utm-research.RAGMOzPW/database-first/) and [kernel diagnostic](../../results/utm-research.RAGMOzPW/kernel-diagnostic.log) preserve the failures.

The audited suite completed all 20 trials. The 80-client runs each had 106 MySQL threads at the during-run snapshot, all on CPU 0 at nice 0 and in the expected policy. Sysbench averaged 23–37% of CPU 1 in this profile, based on client user plus system time divided by elapsed time. This is a run average and can hide short bursts. [Database summary](../../results/utm-research.RAGMOzPW/database-summary.csv)

| Co-run | Policy | Transactions/s | p95 transaction latency | Ignored SQL errors | Fibonacci CPU share |
|---|---|---:|---:|---:|---:|
| 2 clients | Linux | 558.56 | 5.57 ms | 0 | 41.44% |
| 2 clients | Fair-only | 91.02 | 49.21 ms | 0 | 89.09% |
| 2 clients | Bounded | 240.44 | 26.20 ms | 0 | 71.74% |
| 2 clients | Uncapped | 590.43 | 9.39 ms | 1 | 30.03% |
| 8 clients | Linux | 745.86 | 19.29 ms | 0 | 16.08% |
| 8 clients | Fair-only | 685.03 | 18.61 ms | 1 | 14.79% |
| 8 clients | Bounded | 656.38 | 21.50 ms | 1 | 14.25% |
| 8 clients | Uncapped | 691.99 | 39.65 ms | 2 | 10.79% |
| 80 clients | Linux | 830.74 | 204.11 ms | 115 | 7.44% |
| 80 clients | Fair-only | 928.28 | 132.49 ms | 34 | 1.40% |
| 80 clients | Bounded | 903.02 | 150.29 ms | 35 | 1.67% |
| 80 clients | Uncapped | 947.48 | 193.38 ms | 113 | 1.69% |

Fibonacci CPU share divides the change in its thread CPU clock by the corresponding wall interval. The analyzer uses complete interior sample intervals within the Sysbench window, with 20 ms of margin for the guest uptime clock. Interval lengths are in the CSV. Each raw Fibonacci file also contains wall time, cumulative CPU service and completed work at roughly one-second intervals, including the lead-in. These files support a CPU-progress figure without reconstructing service from transaction throughput.

The isolated Fibonacci control completed 75,898 chunks under Linux, 78,867 under fair-only, 64,721 under bounded, and 70,507 under uncapped. Its reported CPU service was close to three seconds for each policy. The variation in chunks despite similar CPU service makes small throughput differences hard to interpret without repeats. The two-client database-only control produced 685, 722, 619, and 554 transactions per second in the same policy order.

In the 80-client sample, bounded BWB delivered 8.7% more transactions per second and a 26.4% lower p95 than Linux. Fibonacci received 1.67% of a CPU during the interior window, compared with 7.44% on Linux. The two-client and eight-client profiles show that the throughput result depends on contention. The configured budget limits boost service, while fair dispatch still lets runnable database threads compete with the single Fibonacci process. These samples do not establish starvation or isolate the effect of the budget. High-client transaction failures and retries also differ by policy, so include the ignored SQL error counts with any reported throughput.

## 5. Reproduction and acceptance

From the project root inside the guest, run these suites serially with fresh output paths.

```sh
make check-environment check-policy scheduler workloads
sudo sh scripts/run-synthetic.sh results/synthetic-new
sudo bash scripts/run-database.sh results/database-new
sudo sh scripts/run-hackbench.sh results/hackbench-new
make build/summarize-synthetic build/summarize-database
build/summarize-synthetic results/synthetic-new/S*.csv
build/summarize-database results/database-new
```

The machine uses the existing two-vCPU UTM configuration. The Ubuntu packages installed for this run are listed in [guest dependencies](../../results/utm-research.RAGMOzPW/guest-dependencies.log). The database and Sysbench packages run through the private launcher. The server is stopped after each trial. Raw trial files, source hashes, tool versions, thread snapshots, and failed attempts are retained.

The successful screening validates that the workloads execute across all four policies. For a confirmatory paper result, repeat a smaller set of the profiles, retain the between-run spread, and use traces to establish the scheduler mechanism and enforcement timing. The database and Hackbench profiles each have one audited observation per policy, and the budget-phase and exact runnable-to-run measures remain open.

## 6. Targeted repeat checks

Two further rounds reran S2-sixteen and S6-over, giving three observations per policy in each case. [Repeat summary](../../results/utm-research.RAGMOzPW/repeat-summary.csv)

| Case and metric | Linux | Fair-only | Bounded | Uncapped |
|---|---:|---:|---:|---:|
| S2 sixteen sleepers, median background chunks | 17,472 | 33,332 | 26,228 | 11,984 |
| S2 sixteen sleepers, median sleeper completions | 19,440 | 4,784 | 9,867 | 21,626 |
| S6 overload, median background chunks | 7,198 | 7,788 | 7,662 | 85 |
| S6 overload, background range | 6,005–7,854 | 7,784–7,804 | 7,646–7,689 | 76–4,406 |
| S6 overload, median on time out of 12,000 | 945 | 1,336 | 1,513 | 1,684 |
| S6 overload, median dropped | 5,005 | 4,331 | 4,445 | 2,586 |

S6-over used four streams at 0.5 ms per release. The calibrated median operation cost implies roughly 1.24 CPU equivalents of interactive work before adding the background worker. Every trial accounted for all 12,000 arrivals. The bounded background range stayed above the uncapped range in these trials. Uncapped varied sharply, completing only 76 or 85 background chunks in two trials and 4,406 in the other. A trace is needed to explain the difference between those runs.

Across the 68 initial synthetic trials, 16 targeted repeats, 20 audited Fibonacci/database trials and 16 Hackbench trials, 120 workload trials completed. The final guest state was sched_ext disabled with enable sequence 124 and no MySQL server process. [Final guest state](../../results/utm-research.RAGMOzPW/final-guest-state.log)
