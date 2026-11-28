# Bounded Wakeup Boosting

**A Linux CPU scheduler built with C, eBPF, and `sched_ext` to study the tradeoff between interactive responsiveness and background CPU progress.**

Bounded Wakeup Boosting (BWB) explores a practical operating-systems problem: how can a scheduler respond quickly to waking tasks without letting repeated wakeups dominate competing computation? The project implements a custom eBPF scheduling policy that combines virtual-runtime fairness with a shared, replenishing budget for wakeup preference. It includes a userspace loader, explicit task enrollment, synthetic and MySQL/Sysbench experiments, and a trace checker that validates scheduling decisions and CPU-service accounting. Developed by **Abhinav Chakilam** for **CSE 506: Operating Systems, Fall 2026**, it demonstrates systems programming, Linux kernel integration, performance debugging, and reproducible experimental analysis on an ARM64 Linux virtual machine.

**Stack:** C11 · eBPF · Linux `sched_ext` · libbpf · Bash/POSIX shell · MySQL · Sysbench

[How the policy works](SCHEDULER_EXPLAINED.md) · [Reproduction guide](docs/reproduction.md) · [Validation evidence](docs/phases/validated-scheduler.md) · [Timing investigation](docs/phases/boost-deadline.md)

## What is implemented

- **Fair scheduling:** two virtual-runtime-ordered queues, with the still-runnable previous task included in every selection comparison.
- **Bounded wakeup preference:** a genuine sleep/wakeup transition earns one opportunity to receive preferential CPU service from a common budget.
- **Actual-service accounting:** all execution advances fair history; boost-path execution also consumes credit. An overrun becomes signed debt that survives replenishment.
- **Kernel integration:** task storage, dispatch queues, a high-resolution boost deadline timer, explicit `SCHED_EXT` enrollment, and an unpinned loader link that detaches on exit.
- **Correctness tooling:** portable policy fixtures and bounded binary traces checked for selection, grants, accounting, replenishment, loss, and recovery.
- **Experiment tooling:** periodic and CPU-bound synthetic workers, Fibonacci progress measurements, MySQL/Sysbench co-runs, Hackbench, and C summary tools.

## How the scheduler works

```text
Task sleeps, then wakes
         |
         v
Earn one wakeup opportunity; retain fair-service history
         |
         v
Enter a virtual-runtime-ordered wake queue
         |
         v
Scheduling decision: account previous execution and replenish credit
         |
         +-- Usable boost credit --> choose an eligible wakeup candidate
         |
         +-- Otherwise ----------> choose the fair minimum across both
                                   queues and the retained previous task
         |
         v
Charge actual CPU service; consume the opportunity when execution starts
```

The two queues hold ordinary runnable tasks and tasks with an unused wakeup opportunity. Every task has one queue membership and one accounting cursor. When boost credit runs out, waking tasks remain eligible for fair service.

For example, a **20 ms budget per 100 ms period** sets a nominal 20% boost allowance shared by the managed tasks. Creating more workers does not create more credit. The remaining service is allocated through fair selection across runnable tasks; this setting does not promise 80% of the CPU to a particular background job.

| Mode | Behavior | Purpose |
| --- | --- | --- |
| `fair-only` | Uses the custom virtual-runtime base without wakeup preference | Isolates the effect of boosting |
| `bounded` | Charges boost-path service against shared credit | Main policy |
| `uncapped` | Applies wakeup preference without a shared budget cap | Experimental control |
| `bounded-override` | Charges credit when the selected task differs from the fair candidate | Experimental alternative |

The default Linux scheduler is a separate baseline, measured with BWB detached.

## Quick start: check the policy locally

The policy fixtures need only **Make and a C11 compiler**. They run on macOS or Linux without root privileges or eBPF support.

```sh
git clone https://github.com/abhinavchakilam24/bounded-wakeup-scheduler.git
cd bounded-wakeup-scheduler
make check-policy
```

Expected output includes:

```text
BWB policy checks passed
```

These fixtures check fair ordering, retained-task selection, grant clipping, service charging, debt, and replenishment. Running the kernel scheduler requires the Linux environment below.

## Build and run the scheduler

### 1. Prepare an ARM64 Linux guest

The current Makefile targets **Linux `aarch64`**. Use a dedicated guest with `sched_ext` and eBPF support, readable kernel BTF at `/sys/kernel/btf/vmlinux`, and privileges to load BPF programs and enroll tasks. The implementation manages explicitly enrolled, nice-0 tasks pinned to one selected CPU. The main reproduction setup uses two guest CPUs, with managed work on CPU 0.

The recorded guest used Ubuntu 26.04.1 LTS, kernel `7.0.0-38-generic`, Clang 21.1.8, GCC 15.2.0, bpftool 7.7.0, and libbpf 1.6.3. Treat these as the tested environment, not a promise of compatibility with other kernels: `sched_ext` APIs and helper headers must match. See the [environment inventory](docs/environment.md) and [API audit](docs/api-audit.md).

Install or provide:

- Make, a C compiler, Git, and `pkg-config`.
- Clang with the BPF target, `bpftool`, libbpf development headers, and required ELF/zlib development libraries.
- GNU core utilities, including `timeout`, for the guest smoke checks.

Clone the reference headers at the project's pinned revision inside the guest:

```sh
git clone https://github.com/sched-ext/scx-c-examples.git ../scx-c-examples
git -C ../scx-c-examples checkout 370b1cea95c6bb668d5b9261f069d433142b9986
export SCX_HEADERS="$(cd ../scx-c-examples/scheds/include && pwd)"
```

Without `SCX_HEADERS`, the Makefile looks in `/opt/srpt-support/reference/scx-c-examples/scheds/include`, the original guest's reference checkout.

### 2. Verify and build

Run from this repository's root inside the guest:

```sh
make check-environment
make check-policy
make scheduler workloads build/check-trace build/summarize-synthetic build/summarize-database
```

Commands that rebuild through `sudo` below preserve `SCX_HEADERS` so the pinned checkout is also used by root.

The build generates `vmlinux.h` from the guest's BTF, compiles the BPF object, generates its libbpf skeleton, and builds the loader, enrollment tool, workloads, and analyzers.

### 3. Run a finite smoke check

Start with `/sys/kernel/sched_ext/state` reading `disabled` and no unrelated tasks enrolled in `SCHED_EXT`.

```sh
cat /sys/kernel/sched_ext/state
sudo --preserve-env=SCX_HEADERS make check-fair CPU=0
sudo sh scripts/check-fair.sh 0 --mode bounded \
    --slice-ns 4000000 \
    --period-ns 100000000 \
    --budget-ns 20000000 \
    --grant-floor-ns 1000000
```

Each smoke check attaches BWB, runs two finite workers, checks their output and scheduler counters, then detaches. A successful check prints `Scheduler smoke passed` and leaves `sched_ext` disabled.

### 4. Run the live workload demonstration

Use a new result directory each time; the scripts preserve existing evidence.

```sh
mkdir -p results
sudo sh scripts/demo-utm.sh results/my-first-demo
cat results/my-first-demo/trace.check
cat /sys/kernel/sched_ext/state
```

The demo runs Fibonacci computation alongside the periodic S1 workload, checks their live affinity and enrollment, records CPU progress, detaches BWB, and replays the correctness trace. The output contains workload CSVs, loader logs, `policy.bin`, and `trace.check`. The [end-to-end walkthrough](docs/phases/utm-end-to-end.md) explains a recorded run.

### 5. Try an enrolled command manually

In the first guest terminal:

```sh
sudo build/bwb --cpu 0 --mode bounded \
    --slice-ns 4000000 \
    --period-ns 100000000 \
    --budget-ns 20000000 \
    --grant-floor-ns 1000000
```

In a second terminal, from the same project directory:

```sh
sudo build/enroll --cpu 0 -- build/fibo 6
```

The launcher pins and enrolls itself before executing the command; descendants can inherit that placement and policy. Stop the loader with **Ctrl-C** after the workload exits, then check that `/sys/kernel/sched_ext/state` reads `disabled`. All timing arguments use integer nanoseconds. Bounded modes require `0 < budget < period` and `0 < grant floor <= min(slice, budget)`.

## Validate and reproduce experiments

Run the full guest correctness suite after building:

```sh
sudo --preserve-env=SCX_HEADERS make check-scheduler RESULT_DIR=results/my-validation
```

The suite exercises policy selection, budget/debt accounting, interruption, enrollment rejection, trace validation, and loader recovery. To inspect individual grants from a captured trace:

```sh
build/check-trace --grants results/my-first-demo/policy.bin
```

For the indexed synthetic matrix:

```sh
sudo --preserve-env=SCX_HEADERS sh scripts/run.sh experiments/core.tsv results/my-matrix
```

For a separate synthetic suite and summary:

```sh
sudo --preserve-env=SCX_HEADERS sh scripts/run-synthetic.sh results/my-synthetic
build/summarize-synthetic results/my-synthetic/S*.csv
```

The optional database suite requires Sysbench and MySQL server/client executables; the recorded Ubuntu setup used `sysbench`, `mysql-server-core`, and `mysql-client-core`. Hackbench is provided by `rt-tests`.

```sh
sudo --preserve-env=SCX_HEADERS bash scripts/run-database.sh results/my-database vm-one vm-small
build/summarize-database results/my-database vm-one vm-small
sudo --preserve-env=SCX_HEADERS sh scripts/run-hackbench.sh results/my-hackbench
```

The database runner creates a private test instance under `/var/tmp` and uses a Unix socket. On the two-CPU setup, MySQL and Fibonacci run on CPU 0 while the client runs on CPU 1. Add `--compare-override` immediately after the database result directory in both runner and summarizer commands to include the experimental `bounded-override` mode.

See [docs/reproduction.md](docs/reproduction.md) for matrix columns, worker placement, result validity, database profiles, and kernel timeline capture. Use untraced runs for performance comparisons; tracing adds overhead.

## Understand the code

A useful reading order is **policy → kernel callbacks → loader/enrollment → workloads → trace checker**.

| Location | What to look for |
| --- | --- |
| [`include/bwb_policy.h`](include/bwb_policy.h) | Portable selection and accounting rules: `bwb_choose`, `bwb_charge`, `bwb_refill`, and the sleeper clamp |
| [`tests/check_policy.c`](tests/check_policy.c) | Small, concrete examples of fairness, retained tasks, clipping, debt, and overflow boundaries |
| [`src/bwb.bpf.c`](src/bwb.bpf.c) | Kernel callbacks, task state, two dispatch queues, budget state, deadline timer, and trace events |
| [`src/bwb.c`](src/bwb.c) | CLI validation, BPF loading and attachment, counter reporting, signal cleanup, and trace writing |
| [`src/enroll.c`](src/enroll.c) | Scheduler identity checks, CPU affinity, explicit enrollment, and command execution |
| [`include/bwb_trace.h`](include/bwb_trace.h) | Binary trace configuration and event format |
| [`workloads/`](workloads/) | CPU-bound Fibonacci work and deterministic synthetic scenario definitions |
| [`analysis/check-trace.c`](analysis/check-trace.c) | Replay of recorded decisions, actual-service deltas, grants, and refills |
| [`analysis/`](analysis/) | CSV and database summaries, including response percentiles and background progress |
| [`scripts/`](scripts/) | Finite checks, experiment orchestration, enrollment verification, and cleanup |
| [`experiments/core.tsv`](experiments/core.tsv) | Explicit policy and workload settings for each indexed trial |
| [`results/`](results/) | Preserved raw measurements, traces, failed attempts, and validation records |
| [`docs/phases/`](docs/phases/) | Implementation checkpoints and interpretation of the evidence |

Start with [SCHEDULER_EXPLAINED.md](SCHEDULER_EXPLAINED.md) for worked mathematical examples. [PROJECT_SPEC.md](PROJECT_SPEC.md) is the original design and research plan; some sections describe intended work. Use the source and subsequent phase reports to establish what is implemented and what has been tested.

## Evidence and limitations

BWB has recorded guest build, attach/detach, workload, accounting, enrollment, and recovery evidence. The [validation report](docs/phases/validated-scheduler.md) explains the checks and the bounds of trace replay. The checker validates recorded queue heads and accounting; it does not independently reconstruct every runnable task or establish application response latency from kernel events alone.

The [boost deadline investigation](docs/phases/boost-deadline.md) documents a concrete kernel timing issue and its follow-up: the original tick-driven enforcement overshot short grants, while the timer-enabled 4 ms profile had no overruns above the 10% target across 108 recorded grants in five runs. The separate 1 ms profile missed that target once in 150 grants. These observations describe those runs, rather than a hard real-time guarantee. Earlier screening results belong to earlier builds and must be interpreted with their recorded configuration and source hashes.

This is a research prototype scoped to one selected guest CPU and explicitly enrolled tasks. It does not implement general multicore placement, application-level fairness, or a full ULE scheduler. VM timing and host interference constrain performance conclusions. The [workload screening report](docs/phases/utm-workload-screening.md) preserves both useful and unfavorable cases; a universal performance improvement over Linux is not established.

## References and acknowledgments

The implementation uses Linux `sched_ext` and libbpf, with compatibility support and scheduling examples from the pinned `sched-ext/scx-c-examples` revision above. The deadline timer mechanism follows the `scx_central` example described in the [timing report](docs/phases/boost-deadline.md). The workload motivation includes *The Battle of the Schedulers: FreeBSD ULE vs. Linux CFS*; this project studies a distinct bounded-preference policy. Full research references are in [docs/REFERENCES.bib](docs/REFERENCES.bib) and the [specification](PROJECT_SPEC.md#24-references-and-provenance).

The project was developed with Codex/AI assistance. The author is responsible for understanding, verifying, and explaining the implementation and reported evidence. Source files carry their existing `GPL-2.0` SPDX identifiers.
