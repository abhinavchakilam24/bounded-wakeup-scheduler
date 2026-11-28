# Instructions for Codex working in this project

## Authority and scope

- Follow the user's current instructions, then the original course assignment in `docs/course-project.pdf`, then `PROJECT_SPEC.md` for this project design.
- Read `README.md`, `PROJECT_SPEC.md`, and `SCHEDULER_EXPLAINED.md` before implementing a phase.
- The bounded-boost scheduler is a separate direction from the parked SRPT project. Do not edit, move, reset, or overwrite the existing SRPT repository or its evidence as a side effect.
- This package initially contains documentation only. Planned command names and file names are not implemented interfaces.
- Do not claim live VM checks, implemented features, successful tests, screenshots, or benchmark results without current evidence.

## Phase workflow

- Work in dependency order using the phases in the specification.
- By default, complete one phase, produce `docs/PHASE_REPORT_TEMPLATE.md` as a filled report, explain the changes and tests, and leave the next phase for the owner's review. If the user has already authorized multiple phases, continue through those phases while reporting each checkpoint.
- An unmet acceptance gate remains unmet. Record the issue; continue only work whose prerequisites are satisfied. A timing problem can block performance claims without blocking a callback smoke demonstration.
- Do not loosen a tolerance, increase an old workload budget, or change VM allocations to make a failed result pass. Propose a documented design change if necessary and honor the user's existing constraints.
- Explain what changed, what behavior should be observable, how the owner can test it, and how a failure would affect the research conclusion.

## Implementation discipline

- Scheduler, loader, enrollment, workload, summarization, and correctness executables use C. Shell scripts orchestrate existing tools. Gnuplot may generate figures. Do not introduce Rust, an application framework, or a Python implementation of project logic.
- Use the pinned guest toolchain and verify API compatibility against the installed kernel/BTF. Do not copy current online `sched_ext` snippets blindly.
- Keep two authoritative task queues, one queue membership per queued task, and one accounting cursor per task. Include any retained previous task in policy comparisons.
- Charge actual CPU service to fair accounting on every execution path. Charge boost-path service to the shared budget. Never replace service with wall time, requested slices, or kick counts.
- Keep negative budget debt through replenishment. Sleep, wake, fork, or new workers must not replenish the per-CPU pool.
- No direct local dispatch that bypasses the budget or fairness logic. Validate any optimization with an explicit ablation before adding it.
- Prefer small, explicit state transitions, integer nanoseconds, meaningful names, bounded memory, and the minimum synchronization required by the callback contract.
- Preserve error returns and cleanup paths. Keep loader links unpinned by default; preserve automatic recovery and the sched_ext watchdog.
- Do not log inside every scheduling event during performance runs. Use bounded tracing for correctness, aggregate counters for measurement, and track lost events.

## Research integrity

- Treat expected benefits and worst cases as hypotheses.
- Preserve raw results and failed trials. Never overwrite an existing run directory.
- Record policy parameters, revisions, kernel, toolchain, affinity, group configuration, workload definition, actual timing, and failure status.
- Compare the default Linux scheduler, the same custom fair base with boosts disabled, bounded budgets, and a finite uncapped-priority control.
- A 20% boost limit does not reserve 80% of CPU time for a particular background task.
- Do not claim a ULE reproduction, application-level fairness, physical cache benefits, microsecond accuracy, or hard real-time guarantees without the corresponding implementation and evidence.
- Verify assignment coverage and borrowed-source acknowledgments before delivering reports. The owner must understand and verify all submitted work.
