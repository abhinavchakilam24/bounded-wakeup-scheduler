# Reproduce a BWB run in UTM

Run from the project root inside the ARM64 Linux guest. The default build uses the guest BTF and the pinned sched_ext C reference checkout specified in [PROJECT_SPEC.md](../PROJECT_SPEC.md). Use a fresh output path and start with `/sys/kernel/sched_ext/state` reading `disabled`. Managed threads run on CPU 0. The loader uses another allowed CPU when available and shares CPU 0 in a one-CPU guest. For single-CPU experiments, check that `/sys/devices/system/cpu/online` reads `0` before and after each suite.

## Live deployment

```sh
mkdir -p results
make check-environment check-policy scheduler workloads build/check-trace build/summarize-synthetic
sudo sh scripts/demo-utm.sh results/new-live-demo
```

The demo attaches bounded BWB, launches six seconds of Fibonacci and the S1 periodic workload, reads their kernel scheduling policy and CPU affinity while they are alive, and samples Fibonacci's CPU runtime twice. It waits for both workloads, detaches, and replays the binary trace. The output directory contains raw CSVs, loader output, the trace and replay, and two marker files named `live.ready` and `done.ready`. The corresponding [UTM captures and walkthrough](phases/utm-end-to-end.md) are from a completed run.

## Synthetic matrix

```sh
sudo sh scripts/run.sh experiments/core.tsv results/new-screen
sudo make check-scheduler RESULT_DIR=results/new-correctness
```

Each matrix row defines one trial. Its fields are `id`, `scenario`, `policy`, expected worker count, maximum slice, period, budget, grant floor, release phase, and policy trace flag. Times are integer nanoseconds. Use `-` for an unspecified release phase and `0` or `1` for tracing. Linux runs with no custom slice or policy trace. The synthetic harness uses deterministic work and release definitions and supports up to 17 worker threads in its current presets.

An explicit phase aligns the scheduled start to the BWB epoch, or to monotonic clock zero for a control with no budget. The runner verifies the phase reported by the workload. In the staggered preset, each worker sleeps directly until its own first release. Kernel delivery and execution can occur later. The CSV uses `release_ns` for planned arrivals and `first_ns` for the first application timestamp at operation start. It records worker slot and Linux TID in the worker table, along with policy, CPU, affinity size, nice, completed work and CPU service. A policy trace captures BWB's own enqueue and execution callbacks.

The runner preserves the copied matrix, toolchain and environment output, input and binary hashes, per-trial logs, summaries, and raw-file hashes. Its index records the outcome, the stage, the sched_ext enable sequence and the exit status for each row. A `valid` row passed scheduler-presence, worker placement and population checks and produced a valid summary. A `failed` row records a workload error. An `invalid` row indicates a setup or observation failure. The matrix exits with status 1 if any row fails or is invalid and continues to index later rows. A valid overloaded workload can report dropped or pending requests. Preserve those outcomes in the analysis.

Re-run an individual row by copying the header and the row into a fresh TSV. Each current row is a screening trial. The traced S3 row is useful for checking mechanism and timing. Confirmation needs repeated matched trials and a balanced policy order.

For a separate kernel timeline, pass a one-row matrix to `sudo sh scripts/trace-synthetic.sh ONE_ROW.tsv results/new-kernel-trace`. The guest needs `perf` with scheduler tracepoint access. The script records kernel wakeups and switches on both CPUs using `CLOCK_MONOTONIC` and scopes the generated timeline to the actual worker TIDs and the workload interval. It retains the raw events and rejects reported loss. This diagnostic adds measurement overhead. Use the untraced matrix for performance measurements.

## Application benchmarks

```sh
sudo bash scripts/run-database.sh results/new-database vm-one vm-small
make build/summarize-database
build/summarize-database results/new-database vm-one vm-small
```

The database runner uses Sysbench `oltp_read_write` against a private MySQL instance. MySQL and Fibonacci run on CPU 0. With only CPU 0 online, Sysbench shares CPU 0 and follows the trial's scheduling policy. With both guest CPUs online, Sysbench runs on CPU 1 under the default Linux scheduler. `vm-one` and `vm-small` use one and two concurrent Sysbench workers, respectively, with a one-second Fibonacci lead-in. `paper-80` uses 80 clients and a seven-second lead-in. The runner also supports `vm-medium` and `vm-db-alone`. It recreates and warms the database for each trial and checks the live server threads before and during the measurement. The [workload screening report](phases/utm-workload-screening.md) records the earlier exploratory profiles and their limitations.

Hackbench is a secondary stress case for wakeup and IPC activity. Use `sudo sh scripts/run-hackbench.sh results/new-hackbench` with the guest's `rt-tests` package installed.
