# Bounded Wakeup Boosting

A Linux CPU scheduler written in C and eBPF with `sched_ext`. It studies one question: when a thread wakes up, how much should the scheduler prefer it?

BWB runs threads by lowest virtual runtime with a 4 ms slice. A thread that wakes up can interrupt the running thread, but only while a shared budget lasts (for example 20 ms of boost time per 100 ms). Debt carries over, and sleeping or creating threads never adds credit. A high-resolution timer ends each boost on time.

The repository also contains `sched_ext` ports of the Linux 4.9 CFS and FreeBSD 11.1 ULE per-core rules, a do-nothing FIFO control (`floor`), the workloads, and the analysis tools used to compare them on one CPU.

Developed by Abhinav Chakilam for CSE 506 (Operating Systems), Fall 2026.

## Modes

| Mode | Behavior |
| --- | --- |
| `fair-only` | Virtual-runtime fairness only. No wakeup interrupts, no boosts. |
| `fair-wake` | Fair selection, plus an interrupt on every wakeup. No budget. |
| `bounded-override` | Boosts from the shared budget. Charges only boosts that change which thread runs. Main policy. |
| `bounded` | Boosts from the shared budget. Charges every boost. |
| `uncapped` | Wakeup preference with no budget limit. Control. |

Default Linux (EEVDF) is measured with BWB detached.

## Host checks (macOS or Linux, no root, no eBPF)

```sh
make check-policy     # BWB selection, charging, debt and refill rules
make check-models     # CFS and ULE port rules against reference arithmetic
make check-analysis   # analysis tools against frozen fixtures in tests/fixtures
```

## Build in the Linux guest

Requirements: Linux with `sched_ext` and BTF at `/sys/kernel/btf/vmlinux` (tested on Ubuntu 26.04, kernel 7.0.0-38, ARM64), Clang with the BPF target, `bpftool`, libbpf, Make, and `pkg-config`. The build needs the `sched_ext` C example headers at a pinned revision:

```sh
git clone https://github.com/sched-ext/scx-c-examples.git ../scx-c-examples
git -C ../scx-c-examples checkout 370b1cea95c6bb668d5b9261f069d433142b9986
export SCX_HEADERS="$(cd ../scx-c-examples/scheds/include && pwd)"

make check-environment
make scheduler models workloads analysis
```

## Run

Attach BWB to CPU 0 in one terminal (stop with Ctrl-C):

```sh
sudo build/bwb --cpu 0 --mode bounded-override \
    --slice-ns 4000000 --period-ns 100000000 \
    --budget-ns 20000000 --grant-floor-ns 1000000
```

Run a program under it from a second terminal:

```sh
sudo build/enroll --cpu 0 -- build/fibo 6
```

All times are integer nanoseconds. The loader link is not pinned, so the kernel returns to the default scheduler when the loader exits or fails.

Short demonstration and smoke checks (each needs a new result directory):

```sh
sudo sh scripts/demo-utm.sh results/demo
sudo --preserve-env=SCX_HEADERS make check-scheduler RESULT_DIR=results/check
```

## Reproduce the experiments

The full comparison (Linux, CFS port, ULE port, BWB modes and controls) on one CPU, five rounds, takes about 2.8 hours:

```sh
sudo bash scripts/run-final.sh results/final 5 one
```

`experiments/final.tsv` defines the workloads. The database and application tests need MySQL, Sysbench, Apache, and `rt-tests` (hackbench). Use untraced runs for performance numbers.

## Layout

| Path | Contents |
| --- | --- |
| `include/bwb_policy.h` | Portable BWB rules: selection, charging, refill, sleeper placement |
| `src/bwb.bpf.c` | The `sched_ext` scheduler: callbacks, two queues, budget, boost timer, trace |
| `src/bwb.c`, `src/enroll.c` | Loader and the tool that enrolls a command into `SCHED_EXT` |
| `baselines/` | CFS, ULE and FIFO (`floor`) ports and their shared loader |
| `workloads/` | Synthetic workloads, the workload suite, ping-pong, Fibonacci |
| `analysis/` | Trace checker, summarizers, aggregation, gnuplot scripts |
| `scripts/` | Checks and experiment runners |
| `experiments/` | Experiment matrices |
| `tests/` | Host checks and fixtures |

## Acknowledgments

Build and API patterns follow the `sched_ext` C examples. The CFS port follows Linux 4.9 `kernel/sched/fair.c`. The ULE port follows FreeBSD 11.1 `sys/kern/sched_ule.c` (Jeffrey Roberson, BSD license; the notice is kept in `baselines/ule/ule_policy.h`). AI tools assisted with design, code, tests, and analysis. Source files carry `GPL-2.0` SPDX identifiers.
