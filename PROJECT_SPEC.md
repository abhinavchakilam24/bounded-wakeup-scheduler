# Bounded Wakeup Boosting for Linux sched_ext

## 0. Document control and reading contract

| Field | Value |
|---|---|
| Working title | How Much Interactive Preference Is Enough? A Workload-Driven Study of Bounded Wakeup Boosting |
| Owner | Abhinav Chakilam |
| Course | CSE 506, Operating Systems, Fall 2026 |
| Version | 1.0, October 30, 2026, America/New_York |
| Implementation language | C for scheduler, loader, enrollment, workloads, correctness tools, and summaries |
| Target | Existing ARM64 Linux VM in UTM on a MacBook Air M1 with 8 GB host RAM |
| Status | Proposed design; no new scheduler implementation or benchmark results claimed |
| Governing assignment | `docs/course-project.pdf`, copied unchanged from the user-provided assignment |

This is a complete implementation and research plan for Codex. It is deliberately longer than the course submissions. The original course assignment controls course requirements. Policy decisions below are our proposed choices, not additional instructor requirements. Mathematical examples are hand calculations, not measurements.

Read Sections 1-7 before coding. Use the phase gates in Section 18, the coding rules in Sections 20-21, and the phase-report template for every implementation checkpoint. The learning companion, `SCHEDULER_EXPLAINED.md`, explains the same policy in less implementation detail.

The old threshold-SRPT project is parked. Its environment records may be inspected and its lessons reused, but its code and results are not evidence that this new policy works. Do not mutate that project as part of initial setup.

### Quick navigation

- [Course requirements](#1-course-requirements-and-submission-mapping), [research questions](#3-research-questions-and-falsifiable-hypotheses), and [UTM environment](#5-environment-recorded-facts-fresh-checks-and-limitations).
- [Complete algorithm](#6-policy-specification-the-algorithm-we-will-implement), [mathematics](#7-mathematical-interpretation-and-worked-examples), and [Linux architecture](#8-linux-implementation-architecture-and-enrollment).
- [Synthetic workloads](#9-synthetic-workload-design-and-scientific-intention), [database experiment](#10-application-benchmark-sysbenchmysql-plus-computation), and [Hackbench](#11-secondary-benchmark-hackbench).
- [Metrics](#12-metrics-clock-domains-and-required-raw-fields), [comparison matrix](#13-experimental-design-and-comparison-matrix), [statistics](#14-reproducibility-and-statistical-analysis), and [debugging](#15-evidence-debugging-and-bottleneck-attribution).
- [Implementation phases](#18-implementation-phases-and-owner-review-checkpoints), [project structure](#19-project-structure-and-planned-command-interfaces), [C rules](#20-c-ebpf-and-code-quality-rules), and [Dos and Donts](#21-project-specific-dos-and-donts).
- [Related research](#22-related-research-original-contributions-and-our-distinctions), [deliverables](#23-course-deliverables-and-presentation-plan), [references](#24-references-and-provenance), and [instruction coverage](#25-instruction-coverage-and-acceptance-checklist).

## 1. Course requirements and submission mapping

The course requires an individual, custom Linux scheduler implemented with eBPF and `sched_ext`, a comparison with at least one baseline, and analysis of observed behavior. An unchanged example scheduler is insufficient. AI assistance is permitted; the owner remains responsible for choosing, understanding, verifying, and explaining the work.

| Required deliverable | Deadline | Course grade | Content and limit | Where this plan supplies it |
|---|---|---:|---|---|
| Proposal | Friday, October 30, 2026 | 1% | Motivation, policy modification, workloads, metrics, baselines, expected outcomes and challenges | Sections 2-4, 9-14, 22 |
| Progress report | Friday, November 13, 2026 | 4% | At most 3 pages; design, progress, challenges, preliminary results if available, remaining work; screenshot proving the owner's scheduler callback executed | Phases 0-4; callback evidence from Phase 2 is sufficient for the screenshot requirement |
| Final Zoom video | Friday, December 11, 2026 | 5% | At most 5 minutes; explain algorithm and workload; show a working scheduler running the workload | Phase 10 and Section 23 |
| Final report | Friday, December 11, 2026 | 10% | At most 5 pages; problem, background, design, implementation, evaluation, discussion, conclusion, references; accessible Zoom link; reproducible implementation access | Sections 13-17, 23-24; Phases 9-10 |

The proposal table says two pages maximum, while the detailed proposal instructions say **less than two pages**. Use the stricter wording: target one complete page, or obtain instructor clarification before treating a full two-page PDF as compliant. Implementation results are not required in the proposal, and the plan may evolve.

Written course submissions must be LaTeX-generated PDFs using the official [USENIX template](https://www.usenix.org/conferences/author-resources/paper-templates) and the [OSDI '27 author-format link supplied by the assignment](https://www.usenix.org/conference/osdi27/requirements-author). The latter link was not accessible through the research browser during preparation; retain the assignment's explicit two-column, 10-point, U.S.-letter rules and verify the current template when producing submissions. Do not alter margins or fonts. Figures, tables, screenshots, and references count toward page limits. Include the owner's name; conference anonymization and review rules do not apply to this course project.

The report is chiefly evaluated on technical understanding, sound experiments, and explanation. Implementation difficulty is not a substitute for evidence. A failed hypothesis can support a strong report if the implementation is correct and the explanation is rigorous.

## 2. Problem, intended contribution, and use cases

A sleeping task can become ready to perform a small, latency-sensitive operation while CPU-bound work is running. Promptly scheduling it may reduce response delay. However, many individually sleeping tasks can collectively keep a CPU busy. Giving every waking task unrestricted priority can postpone background computation for long intervals. Wake frequency is also an imperfect indication of user value: an application can wake often without having a meaningful latency requirement.

The proposed scheduler combines a simple fair base with a **shared per-CPU budget for wakeup-boost service**. It gives a newly waking task one short opportunity for preferential execution. Actual CPU service received through that boost path consumes the common allowance. When that allowance is unavailable, the scheduler chooses fairly across all runnable tasks. Exhausting the allowance removes preference; it does not throttle the task or make the CPU idle.

The project contribution is the implementation, validation, and workload-driven characterization of this specific combination in `sched_ext`: shared budget, fair-service charging, explicit replenishment/debt semantics, and measured responsiveness/progress trade-offs. Wakeup preference, virtual runtime, and execution budgets are established ideas. Do not claim a globally novel scheduling algorithm or optimality. A broader novelty claim would require a substantially wider literature review.

Potentially useful settings are mixed interactive/background computation on small shared systems, bursty CPU stages in services, and soft-deadline worker applications whose total CPU demand is moderate. The policy could be useful where fast response is worth a bounded scheduling preference, but background progress still matters.

Less suitable settings include persistently saturated interactive demand, critical work arriving after unrelated tasks spend the allowance, tasks blocked on storage or locks that CPU priority cannot resolve, and systems requiring contractual hard deadlines or tenant-level bandwidth isolation. In these settings the budget may merely move waiting time between tasks.

## 3. Research questions and falsifiable hypotheses

| ID | Question | Hypothesis to test | Evidence that would weaken it |
|---|---|---|---|
| RQ1 | Can a limited boost allowance reduce wakeup delay? | A modest allowance helps sparse, short waking work under CPU contention | Default Linux matches or beats it; boosts rarely change dispatch; overhead dominates |
| RQ2 | What does interactive preference cost competing computation? | Larger allowances increase the opportunity for preference and may reduce background throughput | Charged fair accounting compensates enough that throughput is unchanged; overhead drives a different trend |
| RQ3 | Does the shared limit prevent prolonged neglect caused by uncapped preference? | Bounded mode restores regular measured progress in saturation tests | Long runnable gaps persist because fair selection, grouping, accounting, or available CPU capacity is inadequate |
| RQ4 | How do synchronized arrivals and budget phase affect latency? | Equal average demand can have different tails when arrivals cluster or follow depletion | Fair fallback handles the cases equally well; replenishment phase has no visible effect |
| RQ5 | Can frequent short sleeps exploit the policy? | Shared charging limits the total boost-path service despite more wakeups or workers | New tasks, re-enqueues, or reset logic create extra allowance; preferential share grows without the intended limit |
| RQ6 | Do controlled effects appear in a real application? | Some synthetic trends also appear in Sysbench/MySQL plus computation | Blocking, durability, locks, client saturation, or a different thread pattern dominates |
| RQ7 | How much of the measured result is policy versus implementation/environment? | A no-boost custom control and trace evidence separate those effects | Budget enforcement is unreliable, the VM clock is unsuitable, or scheduler recovery contaminates the run |

No numerical improvement target is promised. Positive, negative, negligible, and inconclusive outcomes all need explicit treatment. "No starvation observed" is an empirical statement about a finite test, not a proof of starvation freedom.

## 4. Scope and design decisions

### 4.1 Required core

- One designated guest CPU for the measured policy; another for controller/client work where feasible.
- Finite, controlled Linux tasks; equal nice level and per-thread fair-service accounting.
- Two priority dispatch queues with one authoritative queue membership per queued task.
- A simple virtual-runtime fair base and one boost eligibility opportunity per genuine sleep/wakeup episode.
- One shared bounded allowance on the benchmark CPU, charged using actual CPU service.
- Bounded mode, the same scheduler with boosting disabled, a finite uncapped-preference control, and Linux's default fair scheduler.
- Synthetic mechanism tests and an adapted Sysbench/MySQL-versus-computation experiment.
- Correctness traces, reproducible runs, quantitative evaluation, and documented failure cases.

### 4.2 Secondary work

Hackbench is a useful secondary benchmark after the core experiments. Period-length sensitivity and a small latency-sensitive parsing workload are extensions if time permits. A read-only database sensitivity run may help isolate durability costs, but it does not replace the read-write primary database experiment.

### 4.3 Out of scope

Full ULE/CFS/EEVDF reimplementation, multicore load balancing, physical cache placement, M1 performance/efficiency-core control, CPU-frequency optimization, machine learning, job-size prediction, SRPT integration, automatic semantic identification of user-critical requests, production container isolation, hard real-time guarantees, and porting old kernel patches.

Fairness is initially **between managed Linux threads**, not guaranteed between applications or users. TGID/class labels are for measurement and enrollment, not hidden priority weights. Group fairness would be a separate design change and experimental factor.

## 5. Environment: recorded facts, fresh checks, and limitations

The following values come from the existing local environment record dated October 27, 2026. They were read while preparing this package; the guest was not booted or freshly validated for this new project.

| Component | Recorded value |
|---|---|
| Host | MacBook Air M1, 8 GB RAM, macOS 14.6.1 |
| UTM | 5.0.8 (128), QEMU backend, ARM64 hardware virtualization |
| Guest | Ubuntu Server 26.04.1 LTS, `aarch64` |
| Guest resources | 2 vCPUs, 3072 MiB RAM, 30 GiB virtual disk |
| Guest kernel | `7.0.0-38-generic` |
| Compilers | Clang 21.1.8 with BPF targets; GCC 15.2.0 |
| BPF tooling | bpftool 7.7.0; libbpf 1.6.3 |
| Recorded capabilities | `CONFIG_SCHED_CLASS_EXT`, BPF syscall/JIT, and BTF enabled |
| Reference C examples | `sched-ext/scx-c-examples`, commit `370b1cea95c6bb668d5b9261f069d433142b9986` |
| Current guest name/path in later project notes | `srpt-linux`; existing SRPT checkout `/opt/srpt_sched` |

Provenance: the local files `/Users/abhinavchakilam/Documents/code/repos/m0/docs/environment.md` and `/Users/abhinavchakilam/Documents/code/repos/srpt_sched/README.md`. Older VM names and snapshot labels in historical notes must not be assumed current. Phase 0 must read the current access instructions before using any helper.

The laptop is a reasonable development and controlled single-vCPU experiment platform. ARM64 matches the host architecture for hardware virtualization [R10]. The memory allocation should support small synthetic workloads and a carefully bounded database configuration, subject to pilot measurements. Do not assume an 80-connection database will fit simply because 80 threads fit.

Guest CPU 0 is the proposed benchmark CPU and guest CPU 1 the controller/client CPU; confirm allowed masks before use. A guest vCPU is not a dedicated physical M1 core. Host activity, virtual timer delivery, interrupts, kernel threads, and higher scheduling classes can affect execution. A second vCPU does not create complete isolation. Measure controller CPU usage so the load generator does not become the bottleneck.

The existing SRPT notes record **unaccepted short-job timing calibration**, including millisecond-scale CPU-clock sampling steps. Preserve this evidence. Do not solve the problem by silently changing old workload budgets, resource allocations, or tolerances. New fixed-work experiments must declare their own workload and calibration contract, and any change must be justified independently of the desired result. Instruction count, checksum, CPU accounting, and wall-clock timing answer different questions.

The VM supports logical scheduling comparisons under matched conditions. It does not by itself support general claims about bare-metal cache misses, energy efficiency, x86 performance, exact microsecond response, or worst-case real-time latency. Keep this boundary in the report.

## 6. Policy specification: the algorithm we will implement

The working policy name is **Bounded Wakeup Boosting (BWB)**. This is a descriptive project name. It denotes our design below, not a recognized new algorithm in the literature.

### 6.1 State and parameters

| Symbol / field | Meaning |
|---|---|
| `T` | Replenishment period in monotonic wall-clock nanoseconds |
| `rho` | Configured boost allowance fraction, represented as an integer percentage or basis points |
| `B = floor(rho * T)` | Maximum positive boost credit granted at a replenishment; units are CPU-service nanoseconds |
| `C` | Signed remaining boost credit; negative values represent service debt |
| `epoch_start` | Start of the currently accounted period, aligned to the loader's recorded epoch |
| `q` | Common maximum requested execution slice for fair and boost paths |
| `grant_floor` | Minimum usable boost grant, fixed after timing calibration |
| `v_i` | Task `i`'s virtual runtime; equal to charged service in the equal-weight core experiment |
| `V` | Monotonic fair scheduling floor, advanced by fair selections |
| `L = q` | Maximum sleeper virtual-runtime credit in the equal-weight core design |
| `eligible_i` | One pending wakeup opportunity after a genuine sleep/wakeup episode |
| `last_accounted_i` | Last sampled cumulative kernel CPU-service counter for task `i` |
| `active_mode_i` | NONE, FAIR, or BOOST for the current actual execution episode |
| `QB`, `QN` | Boost-eligible and ordinary priority dispatch queues, both ordered by `v_i` |

Core tasks have equal nice values. Weighted service is a possible extension: `delta_v = delta_service * reference_weight / weight_i`, with checked integer arithmetic. Do not claim nice support until its mapping, rounding, and tests exist.

`C` is shared by all managed tasks on the benchmark CPU. It is neither a task's lifetime CPU allowance nor a per-application bandwidth reservation. A new task or wakeup never replenishes `C`.

### 6.2 Two queues, one fair ordering

A queued task appears in exactly one queue:

- `QB` contains tasks with an unused wakeup opportunity.
- `QN` contains all other queued tasks.

Both queue keys are the task's **fair virtual runtime**, not an estimated job length and not a virtual deadline. Fair selection compares the minimum key in both queues. Therefore, `QB` tasks remain eligible for ordinary CPU service even when their preference is unavailable. There is no need to transfer every waiting boosted task into another queue at depletion.

For fair comparisons, prefer an eligible retained previous task on an exact key tie; otherwise prefer `QN` on a cross-queue tie, then the kernel's queue order within that queue. Trace and document this deterministic tie rule. Boost selection chooses the minimum-virtual-runtime eligible candidate, including a retained previous candidate only if it still has an unused opportunity. A running task normally has already consumed that opportunity.

Do not put the same task in both queues. Do not use two independent hand-maintained runnable lists. Kernel dispatch queues own queued membership; task metadata supplies policy state.

### 6.3 Task initialization, sleeping, and eligibility

1. On enrollment or a new task's initialization, set `v_i = V`, establish an accounting baseline, and set `eligible_i = false`. Startup alone does not earn priority.
2. Record a genuine transition to sleep/quiescence using the installed kernel's sleep indication. Merely being preempted, yielding, or being re-enqueued does not count as sleeping.
3. On the corresponding wakeup, set one opportunity: `eligible_i = true`. Multiple notifications for the same transition do not accumulate opportunities.
4. Preserve prior charged service. Bound the sleeper's lag using `v_i = max(v_i, saturating_sub(V, L))`. Sleeping must not erase a task's existing service debt by resetting `v_i` to zero.
5. On enqueue, use `QB` if eligible and `QN` otherwise. Queue keys are updated from already charged service before insertion.
6. Consume eligibility on the first **actual execution** after that wakeup, whether it begins through FAIR or BOOST. This opportunity is a single execution episode, not a reusable balance. Blocking ends the episode; a later genuine wakeup can create a new one.

The core rule intentionally uses a simple observable proxy. A brief voluntary sleep can qualify. The frequent-sleeper workload tests the cost of this choice. A minimum sleep-duration filter or semantic application hints would be a separate modification, not an undocumented fix added after an unfavorable result.

For precreated workers that were already blocked before enrollment, do not invent an observed sleep transition. Use an untimed post-enrollment setup handshake: let each worker execute setup under the policy, then block at a second measurement gate. Confirm those quiescent transitions before releasing measured work. Keep setup and warmup separate from the measurement interval and retain their accounting history; do not secretly reset virtual runtime or credit at the measurement gate. Application workers similarly need a documented warmup/initial-state rule.

### 6.4 Exact charging and periodic credit

Account actual task CPU service, initially using deltas of the installed kernel's cumulative task runtime counter, with independent CPU-clock observations for validation. At every accounting observation:

```text
delta = runtime_now - last_accounted_i
last_accounted_i = runtime_now
v_i += delta                         # equal-weight experiment
if active_mode_i == BOOST:
    C -= delta
    total_boost_service += delta
else if active_mode_i == FAIR:
    total_fair_service += delta
```

Backward counters, impossible deltas, overflow, or a missing state record are errors, not zero-cost execution. Requested slices, callback wall duration, wakeup counts, and preemption requests are not CPU service. Account a delta once even if both dispatch and stopping observe it.

First charge any outstanding execution from the old grant. Then lazily advance the credit period at a scheduling decision. If `k = floor((now - epoch_start) / T)` is positive:

```text
C = min(B, C + k * B)
epoch_start += k * T
```

Implement the formula with checked arithmetic; do not literally multiply arbitrarily large elapsed-period counts without bounds. It caps unused positive credit at `B` and retains negative debt. Do not replace it with unconditional `C = B`, because that discards overshoot debt. Only the benchmark CPU's accounting/dispatch path mutates its credit; callbacks on other CPUs may request a decision but do not refill or spend the pool.

After an idle gap, there is at most one full positive pool. There is no accumulation of unlimited saved boosts. Replenishment is lazy: expiration of a period does not by itself promise an instantaneous interrupt. The next decision observes the new allowance.

### 6.5 Selection and requested slice

After accounting and replenishment, compute the fair candidate from both queue heads and any still-runnable retained previous task. Separately identify the eligible boost candidate.

```text
if only one managed candidate is runnable:
    choose it through FAIR                   # no useful competitor to bypass
else if mode == UNCAPPED and an eligible candidate exists:
    choose the eligible candidate through BOOST, request q
else if mode == BOUNDED and an eligible candidate exists:
    grant = min(q, max(C, 0), epoch_end - now)
    if grant >= grant_floor:
        choose the eligible candidate through BOOST, request grant
    else:
        choose the fair candidate through FAIR, request q
else:
    choose the fair candidate through FAIR, request q
```

`FAIR_ONLY` always uses fair selection. Update `V = max(V, chosen_vruntime)` on a fair selection. A BOOST selection must not advance `V` merely because its selected task has a high virtual runtime. This avoids pushing the fair floor forward because of a preferential choice.

For clarity, **boost service means CPU service charged to an execution episode selected through the BOOST path**. It is a conservative operational measure, not a claim that every nanosecond would have gone to another task in an alternate execution. If the boost candidate would also have won fair selection, it can still consume credit. Report how often the two candidate identities differ.

There is one pending local dispatch at a time. Selection records a proposed grant, task identity/lifetime, and epoch; actual execution commits the mode and consumes the opportunity. A task that disappears before running spends no CPU credit. Recheck eligibility and identity as required by the installed kernel's ownership contract.

### 6.6 Preemption and retained previous tasks

The simple fair base uses bounded slices and fair selection at scheduling decisions. The first implementation does not add an independent early fair-wakeup-preemption heuristic. Its limitations are exposed by the external Linux baseline.

An eligible wakeup can request early preemption of a FAIR-running task when a usable boost allowance appears available. Do not repeatedly preempt a BOOST episode merely because another boosted task wakes. Dispatch performs the authoritative check; an enqueue-time snapshot can be stale, so an extra reschedule request is possible. Count requests separately from actual preemptions and task switches. Waking an idle CPU is distinct from preempting a running task.

The retained previous task is part of the runnable candidate set even if the kernel invokes dispatch before stopping or re-enqueuing it. Account its current service before comparison and before replenishment. If retaining it starts a new FAIR/BOOST episode without a new `running` callback, explicitly commit the new mode and accounting cursor in the retention path. Later observations must not charge the old episode twice. Do not assume callback ordering from another kernel version.

An invalid previous candidate cannot be retained. A normal preemption does not create a fresh wakeup opportunity. Queueing an interrupted task must not leave an old local dispatch that bypasses the next policy comparison.

### 6.7 Timing granularity and overshoot

The scheduler requests a slice; the VM/kernel may stop the task later. A grant clipped to remaining credit is not sufficient evidence of a strict runtime cap. Charge the entire observed boosted service, allow `C` to go negative, and repay debt before granting more preference. Log the grant, actual service, overrun, and epoch.

The guest's sched_ext tick can observe slice expiry up to about one tick late. When a boost starts, arm a high-resolution timer on the benchmark CPU to request rescheduling at the grant deadline. A continuation arms the timer for the grant's remaining service. Expiry requests a scheduling decision while the boost is active. The accounting cursor still charges actual kernel CPU service. Both boost modes use this timer.

Phase 4 must establish an empirical overshoot envelope before performance experiments. Record both absolute and relative error. A provisional acceptance ceiling for each tested grant is `max(10% of grant, measured clock/accounting quantum)`; this is a **new policy-budget validation rule**, not a relaxation of the old SRPT timing tolerance. Freeze its exact numeric interpretation before collecting comparison results. If the measured quantum is comparable to or larger than the planned budget, the budget is not resolved adequately and the corresponding experiment is invalid. Do not label that configuration a successfully bounded scheduler.

The original SRPT timing gate stays unchanged. Any proposed alternative workload scale or timing method requires a separately documented calibration result and owner review; it is not a repair by relabeling failed old data.

### 6.8 Required invariants

1. Every admitted runnable task is queued once, pending once, or validly retained/running; it cannot be lost or run twice.
2. Queue membership agrees with eligibility until the execution opportunity is committed or the task leaves scheduling control.
3. Every accounted CPU-service delta advances fair service, including BOOST execution.
4. Only BOOST execution decrements boost credit; ordinary service remains available when credit is zero or negative.
5. No wakeup, new thread, fork, or re-enqueue grants extra global credit.
6. Overshoot debt survives replenishment. The startup grant is finite and explicitly recorded.
7. The selected FAIR candidate has the minimum eligible fair key, subject to the documented tie rule.
8. Each successful BOOST episode has one genuine wakeup opportunity or is an explicitly labeled uncapped-control case using the same eligibility rule.
9. All scope, affinity, task-lifetime, and arithmetic checks succeed, or the event is recorded as an error/fallback.
10. The CPU remains work-conserving within the managed eligible set: credit exhaustion alone cannot force idle time.

## 7. Mathematical interpretation and worked examples

### 7.1 Budget and startup burst

Let `T = 20 ms`, `rho = 0.20`, and `B = 4 ms`. These are illustrative parameters, not calibrated defaults. At startup `C = 4 ms`. If successive boost episodes consume 1.0, 1.5, and 1.5 ms, credit becomes 3.0, 1.5, and 0 ms. Further waking tasks can run through fair selection; they do not wait idle for replenishment.

If the third episode actually consumes 1.7 ms instead of 1.5, `C = -0.2 ms`. At the next period advance, `C = min(4, -0.2 + 4) = 3.8 ms`. Resetting to 4 would forgive real preferential service and make the measured cap misleading.

### 7.2 Fairness charging after a boost

Consider an already-running system with ready task A at `v_A = 3 ms` and waking task I at `v_I = 5 ms`. I's higher value represents earlier CPU service. Fair selection favors A. If credit permits, a 1 ms boost may run I first, producing `v_I = 6 ms` and reducing credit by 1 ms. When fair selection resumes, A still has the lower key. The scheduler remembers I's prior service; its queue class does not erase that history.

This can improve the timing of I's response without necessarily increasing I's long-term CPU share by the same amount. Therefore measure both latency and completed work, rather than assuming a fixed throughput loss for every budget increase.

### 7.3 Aggregate demand from sleeping workers

For isolated think-time workers, use approximate per-worker utilization `u = c / (c + s)`, where `c` is CPU work duration measured alone and `s` is voluntary sleep duration. With `s = 9c`, `u = 0.1`. Sixteen such workers have nominal isolated aggregate demand `16 * 0.1 = 1.6` CPU equivalents, before adding a continuously runnable background worker.

Under contention these closed-loop workers self-throttle: their actual cycles include runnable waiting, so achieved throughput and utilization must be measured. The calculation selects an interesting load regime; it is not a prediction of observed CPU usage or an open-loop arrival rate.

### 7.4 What a fractional boost limit does and does not imply

In an ideal CPU that is continuously available to managed work, let `S_boost(t)` be cumulative BOOST-path service. With finite slice overrun `epsilon`, retained debt, and no accounting defects, a prefix bound of the form

`S_boost(t) <= B * (1 + floor((t - t0) / T)) + epsilon`

captures the initial grant and subsequent replenishments. Consequently, the long-run BOOST-path rate is at most `B/T` under those assumptions. Real measurements must establish accounting and overrun behavior; the formula does not prove the implementation correct.

The fair path then has the remaining managed capacity, after interruptions and overhead. That capacity serves **all runnable tasks**. As a simple illustration, if 80% of capacity were divided evenly among five continuously runnable tasks, each would receive 16%, not 80%. Actual virtual-runtime compensation can redistribute the fair portion. This illustration is not a per-task bandwidth guarantee.

A fixed-window policy also permits bursts around a boundary: up to nearly `B` just before replenishment and another `B` after it. It is not an exact sliding-window cap. Test boundary-aligned arrivals explicitly. `rho = 1` is excluded from the bounded core because it leaves no intended long-run fair-service remainder under full competition; uncapped preference is a separately labeled control.

### 7.5 Limits of a starvation claim

Progress depends on a positive fair-service opportunity, a correct fair selection rule, finite manageable competition, bounded execution episodes, and available CPU time. New arrivals, task groups, higher scheduling classes, VM pauses, and accounting defects affect these conditions. The project will demonstrate measured progress and runnable-gap distributions in finite workloads. It will not assert an unconditional hard waiting-time bound or automatic starvation freedom from the budget alone.

## 8. Linux implementation architecture and enrollment

### 8.1 API and version contract

`sched_ext` exposes BPF scheduling callbacks and dispatch queues; its APIs are not stable across kernel versions [R7]. The upstream C example demonstrates virtual-time queueing [R8]. Those are references, not project implementations. Phase 0 must verify callback signatures and helper availability against the actual Ubuntu guest kernel/BTF and pinned headers, including `enqueue`, `dispatch`, `running`, `stopping`, `runnable`, `quiescent`, task initialization, DSQ peek/move operations, and any current-task access.

Use custom virtual-time DSQs, not local FIFO bypasses. `select_cpu` must respect the target mask and must not directly dispatch a task around the policy. Keep shared task-policy state in task storage where supported. Numeric TIDs alone are insufficient lifetime identities.

The core begins with partial switching: explicitly enrolled tasks use `SCHED_EXT`; unrelated normal tasks retain Linux scheduling. In this mode the fair class has precedence over `sched_ext`, so pinning controller work elsewhere and measuring interruptions matters [R7]. Do not call it total CPU isolation.

### 8.2 Planned components

| Component | Responsibility |
|---|---|
| BPF policy | Task state, two DSQs, selection, actual-service accounting, budget/debt, bounded counters/traces |
| C loader | Validate parameters, load/attach, establish epoch, record versions, expose state, handle signals and clean detachment |
| C enrollment tool | Select intended tasks, preserve original policy/affinity, register scope, enroll consistently, verify descendants, restore state |
| C workload harness | Precreate workers, control releases, perform fixed work, block explicitly, record outcomes after measurement |
| C checker and summarizer | Validate event invariants, join observations, summarize runs, retain failures |
| Shell orchestration | Run tools serially, preserve manifests, detect detachments, gather system evidence |
| Gnuplot | Produce figures from validated summary tables |

### 8.3 Scope and external applications

For synthetic runs, precreate blocked workers, establish identity with pidfds/task lifetime information, enroll them, and release them after readiness. The scheduler receives no true future job size, deadline, or label identifying the "important" synthetic worker; labels are measurement metadata.

For MySQL, enrollment must include the intended server workers and relevant helpers, not just the Sysbench client. The proposed client is on CPU 1, while database work and background computation contend on CPU 0. Record all client/server masks and actual thread counts. Verify the server's thread model and the behavior of newly created threads; client concurrency is not a guaranteed one-to-one description of server runnable tasks.

The loader may hold process pidfds and a TGID admission list while tasks have lifetime-bound kernel state. Do not assume a reused TGID identifies the same process. New worker creation must inherit or explicitly receive the intended policy and affinity before measurement; verify it rather than relying on a polling enrollment loop during a timed run. If a stable auditable enrollment boundary cannot be achieved, the database comparison is not ready. A later whole-guest-switching design is possible, but changes the experiment and must be specified and revalidated separately.

For the initial per-thread comparison, keep workload priorities, session/autogroup, and cgroup layout controlled and recorded. A many-thread application and a single-thread application do not automatically have equal aggregate entitlement. The custom scheduler must not claim to enforce Linux CPU-controller semantics it has not implemented. Any mismatch with the default scheduler belongs in the baseline discussion.

### 8.4 Accounting, callback ordering, and errors

Use one accounting helper with one per-task runtime cursor. It must support accounting before a retained-previous comparison and at stopping without double charging. Save enough episode information to attribute service to the selection path even when `running` is skipped by retention. Inspect callback traces before deciding synchronization; callbacks may originate on different CPUs even when task execution is pinned.

Fail closed for performance validity, not by stranding runnable tasks. Unexpected scope, affinity, missing metadata, or queue-transfer failures must use a documented bounded fallback where possible, increment diagnostics, and invalidate strict mechanism comparisons if they alter policy behavior. A failed move cannot be treated as a successful dispatch.

The loader's BPF link is unpinned by default. Normal termination must detach and restore original enrollment state. Preserve automatic recovery, the watchdog, and independent stop access. Never infer a successful custom policy from the progress that appears after it has fallen back to Linux. Measure scheduler identity and enable sequence before, during, and after each run.

## 9. Synthetic workload design and scientific intention

### 9.1 Shared harness contract

Use real Linux threads, not user-level coroutines hidden behind a fixed worker pool. A task stream may execute repeated operations, but a trace must identify the Linux task carrying out each measured operation. Keep controller and workload execution separate.

Computation performs a fixed number of unsigned arithmetic/mixing operations, with an observable checksum. Use defined unsigned overflow and a fixed seed. Optional small private working sets must have a stated purpose and identical size across policies. A logical work unit is an exact operation count, not "spin until wall time passes." The latter would perform less useful work when preempted. A CPU-budget loop can be a diagnostic, but it is not the primary useful-throughput measure.

Calibrate isolated operation counts to characterize their service distribution; do not assume a count always means the same physical milliseconds in a VM. Record actual thread CPU service and monotonic wall duration separately. Timer resolution reported by `clock_getres` is not a substitute for observing clock updates and timer delivery [R14]. Keep printf, file output, heap allocation, and statistics sorting out of timed work loops.

Precreate workers and establish a readiness barrier. Record planned release, actual release, actual runnable transition where observable, first execution, completion, and outcome. Emit CSV after the measurement or through a bounded collection path whose overhead has been checked. Keep a fixed maximum of 128 managed tasks for the core study; refuse unsupported populations rather than silently truncating them.

### 9.2 Scenario definitions

| ID | Construction | Intention and expected explanatory power | Important adverse interpretation |
|---|---|---|---|
| S0: controls | One continuously runnable worker; then 2/4/8 identical always-runnable workers; also run a sleeper without contention | Establish useful-work correctness, fair-service behavior, single-task work conservation, and overhead without a useful boost opportunity | A regression may come from BPF overhead or the fair base; it is not proof of a boost trade-off |
| S1: sparse interactive demand | One or a few periodic workers plus 1-4 background workers; small fixed work followed by long sleep | Candidate favorable case: enough idle boost allowance to advance short waking work | Linux may already wake the task promptly; no benefit is a legitimate result |
| S2: sleeper saturation | Many think-time workers, each often sleeping, plus continuous background work; sweep population | Test whether a collective waking population can repeatedly occupy the priority path and whether the cap restores measured background progress | Per-thread fairness with many competitors may still give the background worker little service; do not call every small share starvation |
| S3: synchronization and budget phase | Match total work and average releases, but compare staggered wakeups with clustered wakeups; vary arrival offset within a budget period | Isolate depletion, queue bursts, and boundary effects despite equal average demand | Larger clusters can change peak queueing independent of the budget; compare FAIR_ONLY as well |
| S4: frequent-sleep behavior | Split CPU-heavy work into smaller chunks separated by brief voluntary sleeps; vary chunk size and sleeper count | Expose wakeup-count sensitivity and test that sleep/new-task events cannot mint global credit | Sleeping changes offered demand and useful throughput; an apparent fairness gain may simply reflect self-throttling |
| S5: phase changes | Within one fixed trace, move from low-rate sleeping to sustained computation and back; preserve the same phase schedule for every policy | Test transition behavior, budget state, and whether prior boosts leave fair-service debt | A stale eligibility bit or accounting reset can look like adaptation; inspect the trace |
| S6: open-loop requests | Precompute absolute request arrival times and fixed operation counts; maintain bounded pending work and record all arrivals | Test response latency and missed work at controlled offered demand, including overload | Dropped/pending work cannot disappear from statistics; completed-only p99 can be misleading |

S0-S5 are required mechanism cases. S6 is required for any fixed-offered-load latency claim; it can use the same C worker/harness rather than a new server framework. A designated "critical" worker in S3 is only an analysis label: the scheduler does not get that label. This tests the weakness of wakeup-based inference rather than secretly giving the desired worker privileged treatment.

### 9.3 Proposed parameter ranges

- Think-time worker counts: 1, 4, 8, 16 initially; increase toward 32/80 only after resource and enrollment checks.
- Background workers: 1 for the paper-shaped progress experiment; 4 for a separate per-thread contention sensitivity.
- Sleep-to-isolated-service ratios: approximately 9:1, 3:1, and 1:1. State whether sleep is relative to completion (closed loop) or releases are absolute (open loop).
- Fixed-work sizes: choose three calibrated operation counts spanning short, medium, and longer work within the validated timing range. Freeze the chosen counts before comparisons.
- S3 release offsets: near the start, middle, and end of the replenishment period; compare clustering against matched staggered arrivals.
- S6 offered demand: approximately 0.2, 0.5, 0.8, and 1.1 benchmark-CPU equivalents, computed from one frozen isolated reference service measurement. Use the same arrival trace/rate across policies. Background demand is additional elastic competition.

Do not run the entire Cartesian product. Section 13 defines screening followed by a limited confirmation matrix. Overload is intentional in some cases; no scheduler can make excess offered work vanish.

### 9.4 Closed-loop versus open-loop measurement

A think-time worker completes computation, sleeps, and submits its next operation. Its submission rate falls when scheduling delays grow. This is useful for modeling fixed-concurrency applications, but its latency cannot be presented as a fixed-demand comparison.

An open-loop trace defines arrival times independently of previous completion. Preserve pending requests with sequence numbers. If the queue limit is reached, record a drop and its reason. If the worker is still busy, there may be no new kernel wakeup for a subsequent arrival; application response time still starts at scheduled arrival. Record that distinction instead of manufacturing a scheduling wake event.

Stop arrivals at a defined horizon, then either drain for a separately specified interval or report pending/censored work. Compare equal observation rules. Record deadline misses against a soft application deadline fixed in advance, not a deadline selected after seeing a policy's results.

## 10. Application benchmark: Sysbench/MySQL plus computation

### 10.1 Connection to the paper

The primary paper comparison used a non-sleeping Fibonacci worker and an 80-thread Sysbench/MySQL workload on one core, starting the computation seven seconds earlier and plotting accumulated CPU service. Its database workloads included read/write activity. This is the historical pattern motivating our application experiment [R1, Sections 4.2 and 5.1].

Use current supported tools in the existing guest and describe the result as an adapted reproduction. Exact historical replication would additionally require matching original binaries, dataset, kernel, machine, grouping, and commands. Do not claim the paper's CFS percentages or ULE starvation behavior must recur in our implementation.

### 10.2 Selected workload and placement

Use the official Sysbench `oltp_read_write` script against MySQL, not `sysbench cpu`. Sysbench supports configurable threads, request rates, warmup, seeds, and latency reporting [R11]. Keep the installed script/version in the run manifest.

Prepare and warm a small database outside the timed contention interval. Choose an explicit buffer-pool and connection-memory configuration that fits the guest with headroom. Record dataset size, table count, row count, key distribution, server version, durability settings, logs, and memory limits. Do not reduce durability for one policy to make its latency look better.

Place server execution and one fixed-work Fibonacci-style worker on CPU 0; place the Sysbench client on CPU 1. Verify server helpers and dynamically created workers have the intended policy and affinity. Measure CPU 1 usage and client queueing. If that CPU saturates, the client is a bottleneck and the comparison must state it.

Use a small in-memory working set to emphasize scheduling initially, but keep the primary read-write durability settings fixed. Storage and locking may still matter. Collect disk activity, blocked-time indicators, and database waits where available. A wait for I/O or a sleeping lock owner cannot be repaired merely by choosing a runnable task sooner.

### 10.3 Database experiments

| ID | Setup | Question |
|---|---|---|
| D0 | Database alone, and background computation alone | What are their isolated useful-throughput and latency baselines under each scheduler? |
| D1 | Background starts first; release database requests after seven seconds; stop requests after a fixed interval and observe background recovery | Does the paper-shaped contention pattern expose progress loss and recovery? |
| D2 | Controlled client concurrency: 4, 8, 16; optionally 32/80 after fit checks | How does aggregate concurrency change sleep/wakeup behavior and the latency/progress balance? |
| D3 | Fixed offered request rates, using the same rates across policies | What happens to database tails, queueing, and unfinished requests as demand approaches capacity? |

Run D0-D2 as the required application core. D3 strengthens fixed-load claims once its request-generation and timestamp behavior are verified. A maximum-throughput run and a rate-controlled run are separate experiment types.

The seven-second lead-in preserves a recognizable paper-shaped timeline. Prewarming the server before releasing clients is our adaptation, and must be stated. Keep startup/warmup data separately from steady measurements; retain the whole timeline for the progress plot.

Use transactions per second and per-transaction latency for the database; use completed arithmetic work per second and CPU service for the background task. Never add database TPS directly to arithmetic operations per second as a single raw "system throughput." Normalize each to its isolated performance if presenting a combined weighted-speedup metric.

### 10.4 Readiness and failure rules

- No guest swapping or sustained host-memory pressure during a valid CPU-policy comparison; keep pressure traces and identify violations rather than silently dropping trials.
- All intended server tasks are enrolled before measurement, or creation/inheritance is verified without a timed polling workaround.
- Verify the actual sleeping/runnable pattern. Client thread count alone does not prove interactivity or contention.
- Reset or restore the same database state and warm it equivalently across read-write trials. Record any irreducible drift.
- Preserve errors, deadlocks/retries, timeouts, and incomplete transactions. Define exactly which events count as successful TPS.
- If database setup proves too large or noisy, report that bottleneck and retain the synthetic core. Do not present a substitute SQLite or read-only test as the same benchmark without a declared scope change.

## 11. Secondary benchmark: Hackbench

Run a small pinned Hackbench case alone and with one background worker after the main suites pass. Start with one group and a fixed loop/message configuration; verify the actual created task population is within the core bound. Record whether threads/processes and pipes/sockets are used.

Its purpose is external communication-heavy coverage: many short executions, synchronization, and wakeups. It is not a pure context-switch-cost measurement because IPC, allocation, memory, and voluntary blocking are involved [R12]. Keep the same build and options across policies. Report completion time, background progress, actual task switches, errors, and policy counters. Add groups only after checking memory and enrollment.

This is a secondary experiment, not a reason to delay the required custom callback screenshot or core evaluation. If omitted for time, state that scope explicitly in the final limitations.

## 12. Metrics, clock domains, and required raw fields

### 12.1 Definitions

For request/operation `j`, record planned arrival `a_j`, actual release `r_j`, actual runnable transition `w_j` if observed, first subsequent execution `x_j`, and completion `f_j`. All these timestamps use a documented monotonic clock domain.

| Metric | Definition | Interpretation / caveat |
|---|---|---|
| Release jitter | `r_j - a_j` | Controller/timer delivery delay, not automatically policy runqueue delay |
| Wakeup scheduling delay | `x_j - w_j` | Runnable-to-first-run delay; requires trustworthy kernel event correlation |
| Application response time | `f_j - a_j` | Includes submission/queueing delay; retain incomplete operations |
| Released-operation latency | `f_j - r_j` | Useful secondary metric, explicitly labeled |
| Useful throughput | Successful fixed-work operations or transactions / measured wall interval | Count identical useful work; do not infer it from CPU utilization |
| CPU service | Delta in cumulative task CPU runtime | Execution service, not elapsed wall time |
| Runnable service gap | Interval while continuously runnable without receiving CPU | Exclude legitimate sleeping; mark gaps censored at run boundaries |
| Background slowdown | Isolated throughput / co-run throughput for equal work | Specify isolated policy and zero-progress/censored cases |
| Deadline miss fraction | Late, dropped, or unfinished-by-deadline requests / arrivals | Deadline fixed in advance; separate outcome categories |
| Boost-path service fraction | BOOST CPU service / total measured managed CPU service | Can exceed configured wall-time ratio over short windows or when available capacity is reduced |
| Candidate-change fraction | Decisions where boost choice differs from fair choice / relevant decisions | Distinguishes path labeling from an actual change in selected task |
| Grant overshoot | `max(actual_boost_service - requested_grant, 0)` | Quantization, stop delay, or accounting defects; correlate with period boundaries |
| Budget exhaustion | Count and duration of decisions/intervals without usable credit | Relates demand to a loss of preference |
| Actual task switches | Kernel scheduling events with different outgoing/incoming tasks | Separate voluntary blocking, preemptions, and idle transitions |
| Kick requests | Policy calls requesting a reschedule/preemption | Not equivalent to executed preemptions or task switches |

Kernel scheduling traces and `perf sched` can supply runnable-delay and execution evidence [R13]. Use a complete short trace to validate event interpretation against the installed kernel. High-volume traces may perturb results; quantify their overhead and check loss.

Report median, mean, p95, and p99 where sample counts support them. A maximum from one finite run is not a worst-case guarantee. If fewer than 99% of arrivals complete, a completed-only p99 is not the p99 response time of all offered requests. Report completion fraction and censored/unfinished outcomes alongside any conditional percentile.

Jain's fairness index, `J = (sum(x_i))^2 / (N * sum(x_i^2))`, may be used for identical continuously runnable equal-weight workers. Do not apply it to raw service of sleepers and call a demand difference unfairness. With heterogeneous/sleeping tasks, emphasize per-class service, runnable gaps, useful work, and matched FAIR_ONLY comparisons. An optional fluid fair-share reference requires complete runnable-state tracking and a separately verified model.

### 12.2 Planned record schemas

Every run has a new, non-overwritten directory and a manifest with: run ID; date/time; host/guest description; kernel/BTF/tool versions; source/reference hashes; policy/mode; `T`, `B`, `rho`, `q`, `grant_floor`, `L`; scope and enrollment; affinity/priority/group settings; workload and seed; arrival/work trace hash; warmup/horizon/drain rules; database settings if applicable; tracing mode; scheduler identity/enable sequence; exit/fallback/error status; and raw-file hashes.

Operation CSV fields include `run_id, task_generation, tid, class_label, operation_id, planned_arrival_ns, release_ns, first_run_ns, finish_ns, cpu_service_ns, work_units, checksum, outcome, deadline_ns`. Unavailable event-derived fields are explicitly missing, not silently zero. Different repeated operations on one TID need unique operation IDs.

Policy event records include `sequence, monotonic_ns, cpu, task_generation, tid, event_type, selection_mode, vruntime, runtime_cursor, delta_service, credit, epoch_start, requested_grant, eligible, candidate_ids, decision_reason`. Compact identifiers are allowed, but the ABI and units must be documented. Aggregate counters remain available with detailed tracing disabled.

A task exiting before userspace reads task storage requires an exit record or accumulated summary. Synthetic workers should remain blocked after work until final accounting is collected. Trace capacity exhaustion and dropped/lost records invalidate event-completeness claims; they must never be interpreted as zero activity.

### 12.3 Timing acceptance boundary

Validate clock increment distributions, timer release jitter, fixed-work consistency, kernel-service deltas, and requested-versus-observed slices before selecting fine timing parameters. Agreement between a CPU clock and kernel runtime accounting can validate API use without independently validating physical execution time. Record host/VM limitations explicitly.

Do not compare results with different operation counts, silently mixed clock domains, different accounting scopes, or relaxed tolerances. Keep tracing-on correctness runs separate from tracing-off performance runs, with paired overhead checks. If an important metric is not resolved at the desired scale, change the scientific claim or propose a reviewed design change; do not invent precision.

## 13. Experimental design and comparison matrix

### 13.1 Required policy controls

| Label | Definition | Scientific purpose |
|---|---|---|
| LINUX | Actual default fair scheduler on the tested guest, with sched_ext detached for managed tasks | Practical external baseline; record the kernel rather than calling it historical CFS |
| FAIR_ONLY | The same BWB implementation, queue organization, accounting, eligibility observations, and instrumentation, with preference disabled | Isolate the boost mechanism from the custom base and its implementation costs |
| BWB_10 / BWB_25 / BWB_50 | Bounded preference at 10%, 25%, or 50% allowance; identical `T`, `q`, eligibility, and sleeper-lag rule | Quantify the preference-versus-progress response |
| UNCAPPED | Same eligibility and fair base; boost candidates can bypass ordinary candidates without the shared cap | Finite stress control for the effect of removing the limit; not a full ULE clone |

Use `FAIR_ONLY` as the exact zero-boost configuration. Do not implement a second independent fair scheduler and call it an ablation. Keep the ordinary-slice and preemption behavior stated in Section 6 identical except for the mechanism intentionally disabled. Linux's current fair scheduler already includes latency-related behavior [R9]; BWB must earn its comparison experimentally.

Uncapped stress is finite and constrained by the installed watchdog/recovery behavior. Confirm the configured stall timeout in Phase 0; choose test intervals safely within it, or record an automatic abort as a failed policy trial. Never disable recovery or keep resetting watchdog state to manufacture a starvation demonstration. A post-abort return of background progress is not evidence for uncapped fairness.

### 13.2 Three-stage experiment selection

**Development tests:** tiny deterministic event sequences, a few workers, tracing enabled, and explicit expected decisions. Their purpose is correctness, not publication-grade performance.

**Pilot screening:** cover S0-S6 with a small set of work sizes/populations, the policy controls above, approximately 3-5 repetitions, and short intervals. Find resource limits, observed timing scale, and useful comparison regimes. Preserve all pilots. Mark them exploratory.

**Confirmation:** freeze source, configurations, work counts, workloads, seeds, and analysis rules. Select cases that include a favorable regime, saturation, depletion/boundary stress, and a control. Use about 10 independent repetitions per chosen condition, initially 60 seconds of measured time when compatible with watchdog and workload semantics. Extend measurements if sample counts are insufficient; use a separate, shorter finite uncapped stress protocol when necessary. Retain comparable horizons within each comparison and identify differing protocols.

Do not label the best pilot configuration as a universal optimum. If changing the policy after a pilot, assign a new revision and rerun all affected controls. If a confirmation result requires a new change, it becomes a new experiment rather than silently replacing the old one.

### 13.3 Primary factor isolation

1. Freeze a validated `T`, `q`, and eligibility rule; vary the budget fraction first.
2. At selected fractions, hold `B/T` fixed and vary `T`, keeping `q` fixed when feasible. This isolates replenishment burstiness from average configured allowance.
3. Compare synchronized/staggered releases at equal work and average demand.
4. Compare population growth without accidentally increasing a per-task budget; the pool remains per CPU.
5. Add application complexity after the mechanism has trace evidence.

All parameter ranges are proposals until calibrated. Exclude configurations with unresolved budget granularity using a rule fixed before outcome analysis, and show which configurations were excluded and why. Never remove a configuration simply because its performance is poor.

## 14. Reproducibility and statistical analysis

Pair each workload seed/arrival trace across policies. Randomize or balance policy execution order within each replicate to reduce time-of-run bias. Keep the same VM allocation, active guest services, priority/group layout, database state, and workload placement. Record meaningful host activity or memory-pressure changes; avoid simultaneous builds, downloads, and unrelated benchmark runs.

Separate setup, warmup, measurement, and drain. Save startup timelines rather than hiding them. State the warmup rule in advance. Do not warm one policy's database and compare it against another policy's cold run. Use the same initial dataset and documented restoration process for read-write trials.

Compute summaries per run before comparing policies. Report raw units and paired relative differences. For latency, lower is better; a reduction can be expressed as `1 - latency_BWB / latency_reference`. For throughput, use `throughput_BWB / throughput_reference - 1`. Handle zero throughput and incomplete jobs explicitly rather than dividing by zero or replacing them with a favorable number.

Use variation and confidence intervals across independent run pairs, not a false sample size obtained by treating thousands of correlated requests from one run as independent experiments. A bootstrap over run pairs or a clearly justified paired method is acceptable. Store the analysis seed, procedure, and source. About 10 replicates is a starting design choice, not a guarantee of narrow confidence intervals.

For a reported p99 distribution, target at least 10,000 completed observations in the relevant class where practical, and report the actual count. This is a planning target, not a statistical precision guarantee. Sparse cases may need longer runs; finite uncapped stress may need repeated short trials. If p99 is unstable, show the uncertainty, use a supported percentile, or call the result inconclusive. Do not quietly change which percentile is emphasized.

Predeclare outcome categories: valid; measurement-invalid; policy/accounting failure; enrollment failure; workload error; resource-pressure violation; intentional cutoff; unexpected timeout; scheduler abort/fallback. Retain every trial in the run index. Exclusions require an objective criterion unrelated to whether the result favors BWB. Report failure counts and failure mechanisms alongside valid comparisons.

Finite traces do not establish infinite starvation, globally optimal parameters, or hard deadlines. Correlation between fewer switches and better latency is not by itself proof of lower context-switch cost. Back a causal explanation with matched controls and short decision traces.

## 15. Evidence, debugging, and bottleneck attribution

Use two observation modes:

- **Correctness mode:** bounded detailed task/queue/accounting traces, checked against hand-worked scenarios and independent invariants. Include exact grants, actual charges, debt, queue choice, and task lifetime.
- **Performance mode:** no per-event text logging; aggregate counters and necessary operation results. Measure the cost of enabling detailed tracing with paired runs.

For each claimed improvement or regression, assemble a three-part explanation: workload feature, scheduling decision, and observed metric. For example: "Clustered wakes spent the pool before worker K became runnable; K then lost preferential selection; its response distribution shifted while background service increased." Check each link rather than inferring the entire chain from one percentile.

| Observation | First evidence to inspect | Possible interpretation |
|---|---|---|
| Background CPU curve is flat | Was the task continuously runnable? Which candidates won? Was the scheduler still attached? | Uncapped preference, insufficient fair service, a lost task, or external interference |
| Bounded mode exceeds its intended credit repeatedly | Grants, actual deltas, negative debt, refill epochs, retained-previous handling | Timer granularity, double/missing accounting, or credit reset defect |
| No latency improvement | Candidate-change fraction, available credit at wakes, default Linux delay, actual service shape | The baseline already responds well; budget rarely changes decisions; task is blocked elsewhere |
| Worse p99 after a wake burst | Arrival alignment, credit exhaustion, per-worker service and pending work | Genuine budget-phase trade-off or ordinary burst queueing |
| Database latency rises without much runnable wait | Client utilization, database locks, disk waits, transaction retries | Application or I/O bottleneck rather than scheduler queueing |
| Throughput falls with tracing | Lost records, collection CPU, output volume, tracing-off control | Instrumentation cost; do not attribute all loss to the policy |
| Results differ by thread count | Per-thread and per-application service, cgroups, actual runnable population | Different entitlement or demand, not necessarily a budget defect |
| Timing readings jump in coarse increments | Clock probes, kernel runtime deltas, timer delivery, host pressure | Measurement limitation; do not invent sub-quantum accuracy |

An implementation bug that makes a policy faster is not an algorithmic benefit. Preserve and explain the bug, fix it, and rerun affected comparisons. A documented environmental or implementation limitation can belong in the research discussion, but must be separated from a demonstrated scheduling trade-off.

## 16. Expected outcomes, best cases, worst cases, and claims

The intended favorable case is a modest amount of short waking CPU work competing with elastic computation. A small preference pool may reduce its waiting while leaving useful fair-service opportunities. The meaningful result is a measured operating region, not "interactive scheduling is always better."

The intended protection case is a large population of individually sleeping workers. Uncapped preference may repeatedly bypass ordinary computation; bounded preference should expose regular progress if the fair base and runtime accounting work. Report actual service and runnable gaps, not only final completion time.

Adverse cases include a pool exhausted before valuable work arrives, boundary-aligned bursts, frequent sleepers consuming the pool, coarse enforcement, highly saturated demand, and application blocking. A larger budget need not improve throughput or latency monotonically. Fair-service charging can compensate for earlier boosts, and a weak fair base can be worse than Linux even with correct accounting.

Successful project completion means a working custom policy, validated accounting and selection, reproducible experiments against required baselines, honest analysis, and compliant course deliverables. It does not require winning every benchmark, a particular percentage improvement, or a claim of academic novelty.

Use claims such as "under the stated workload, budget, and VM setup, measured p95 wakeup delay changed by X, with Y change in background work." Avoid "prevents starvation" unless the exact conditions and proof are supplied. Prefer "no runnable gap larger than X was observed in these finite tests" when that is what the data supports.

## 17. Principal risks and scope responses

| Risk | Required response |
|---|---|
| Current kernel API differs from references | Audit installed BTF/source and pin compatible headers; adapt explicitly in Phase 0 |
| Existing timing limitations persist | Preserve the failed gate; continue independent setup/documentation; withhold unsupported latency or cap claims |
| Quantum/stop delay dominates the budget | Characterize the envelope; reject unresolved configurations; propose a reviewed policy/measurement change |
| Previous-task handling bypasses selection/accounting | Reproduce a minimal trace and repair before performance collection |
| Many-thread fairness is misinterpreted | State per-thread/group entitlement; compare the same custom base; report per-class and per-task service |
| Database exceeds memory or has unstable enrollment | Scale the declared new database workload within the existing guest; document adaptation; do not change old evidence |
| Default Linux already performs better | Explain when/why; retain the result; investigate the custom-base ablation |
| Uncapped control triggers recovery | Preserve the failure; shorten the finite stress protocol consistently; never disable watchdog protection |
| Deadline approaches before secondary work | Preserve the synthetic and database core; defer extensions openly; prioritize explanation and reproducibility |

Changes to algorithm, workload semantics, fairness scope, enforcement rule, or environment require a versioned decision record stating the old choice, new choice, evidence, affected experiments, and which results must be rerun. Resource availability is not permission to silently redefine a benchmark.

## 18. Implementation phases and owner review checkpoints

### 18.0 Rules for every phase

Use `docs/PHASE_REPORT_TEMPLATE.md`. Each completion report must state: what changed; the causal behavior it should produce; exact reproducible test commands; expected versus observed results; raw evidence paths; pass/fail/not-run status; errors and bottlenecks; research implications; and the owner's short understanding check. Mark planned tests as planned until executed.

By default, stop at each phase checkpoint for the owner's review. If the owner has authorized several phases in advance, continue through those phases while reporting each checkpoint. Do not use silence as approval for a design change. A failed prerequisite blocks dependent claims, not all independent work.

The implementation commands below are acceptance contracts to be implemented, not executable features in this documentation package. The owner should be able to reproduce a phase without reconstructing hidden interactive steps.

### Phase 0: inventory, API audit, and frozen design

**Build/inspect:** read current access instructions and the course PDF; inventory guest/kernel/BTF/toolchain and existing recovery mechanisms; verify CPU masks and groups; inspect pinned C examples and the installed callback/helper contracts. Verify partial-switching precedence, previous-task retention, runtime update timing, and scope/lifetime enrollment. Reconcile any incompatibility with Section 6 in a versioned decision record.

**Test:** read system/version/configuration state; build a reference example only if needed to revalidate the environment; attach/detach it with a finite non-performance smoke load. Preserve the original source. Record whether the check was live or only historical. Confirm watchdog timeout and current recovery access.

**Acceptance/evidence:** `docs/environment.md`, `docs/api-audit.md`, initial decision record, raw setup logs, exact reference revision. Do not recreate the VM or overwrite the old project merely for a clean start.

**Owner explains:** what a guest vCPU is, which tasks the policy controls, and why recorded environment success is not new policy success.

**If it fails / research angle:** toolchain/API incompatibility is an implementation prerequisite, not a performance result. Continue documentation or workload planning while fixing it.

### Phase 1: fixed-work harness and timing characterization

**Build:** `workloads/bench.c` and small fixed-work helpers; precreated workers, readiness, finite think-time and scheduled-arrival modes, checksums, deferred output, outcomes, and clock probes. No scheduling-policy comparison yet.

**Test:** repeat identical operation counts/seeds; compare checksums and work counts; verify intended sleeps, late releases, bounded pending queues, dropped/pending outcomes, invalid input, partial worker-creation cleanup, and no work-loop I/O. Measure observed clock increments and kernel/CPU-clock accounting scopes. Test short/medium/long counts without silently retuning old budgets.

**Acceptance/evidence:** `docs/timing-contract.md`, raw clock and work calibration data, a frozen mapping from work units to characterized service distributions, and parser/lifetime/error checks. Preserve unresolved timing gates explicitly.

**Owner explains:** fixed work versus CPU-budget loops, wall time versus CPU service, and why a slower worker can generate less load in a think-time test.

**If it fails / research angle:** distinguish harness defects from timer granularity. Fine latency/performance comparisons remain blocked. Phase 2's callback smoke evidence can still be developed if Phase 0 passed.

### Phase 2: custom fair base and course progress evidence

**Build:** C loader, task storage, enrollment, two virtual-time DSQs, fair selection across both heads, accounting, previous-task retention, detach/restore, and aggregate diagnostics. Implement FAIR_ONLY first. Mark wake opportunities for queue-placement testing, but do not prefer them yet.

**Test:** one-worker work conservation; 2/4 identical CPU workers; a waking task crossing the two queue heads; retained-previous versus queued candidates; repeated task creation/exit; interrupted execution; missing metadata; wrong affinity; loader termination. Confirm actual runtime is charged once and the fair minimum wins in short traces.

**Acceptance/evidence:** working owner-authored BPF callback, verifier/build logs, attach/load/detach evidence, invariant-checker output, and a screenshot clearly showing the callback executed. Capture a debug message for the screenshot in a smoke run, not in final performance runs.

**Owner explains:** virtual runtime, queue membership, why eligibility alone does not remove a task from fair selection, and why this base is not full Linux CFS/EEVDF.

**If it fails / research angle:** a lost task or incorrect minimum is a correctness defect. Do not collect persuasive-looking performance numbers from it. This phase supplies the minimum November 13 screenshot requirement even if later phases are incomplete.

### Phase 3: genuine wakeup opportunity and finite uncapped control

**Build:** sleep/wakeup eligibility, consumption on first actual execution, conservative BOOST-path labeling, early kick of FAIR execution, no repeated kicks against an active BOOST episode, and UNCAPPED mode using the same base.

**Test:** voluntary sleep followed by wake; ordinary preemption; yield; duplicate notifications; wake before first run; a staged task that exits; higher-class interruption; multiple sleeping workers. Confirm only a genuine sleep/wakeup creates an opportunity, and that wakeup eligibility is consumed even when fair selection runs the task. Use a finite saturation interval within the recovery boundary.

**Acceptance/evidence:** explicit trace of waking task -> changed candidate selection -> actual execution -> service charge; a separate trace where a kick did not cause a task switch; no leaked opportunities or duplicate queue membership.

**Owner explains:** why this is a measurable interactivity proxy, how a frequent sleeper can exploit uncapped preference, and why a request to preempt is not an executed switch.

**If it fails / research angle:** unexpected opportunities are bugs; a correctly qualifying but unimportant frequent sleeper is a policy weakness. Keep that distinction.

### Phase 4: shared budget, replenishment, debt, and enforcement

**Build:** signed per-CPU credit, bounded mode, lazy refill, clipping to credit/period end, minimum usable grant, positive cap, carried overshoot debt, and episode-safe accounting. Preserve all-service fair charging.

**Test:** hand-calculated credit sequences; exact exhaustion; negative credit; one and several elapsed periods; unused credit after idle; boundary crossings; no per-task refill; more workers; fair execution at zero credit; retained previous task changing mode; late stopping; and a task selected but never run. Compare expected and actual aggregate sums.

**Acceptance/evidence:** all Section 6 invariants pass complete short traces; a frozen numerical overshoot/clock acceptance contract; measured rather than assumed granularity; valid configurations listed; unresolved ones rejected. The old SRPT tolerance is unchanged.

**Owner explains:** `B/T`, debt repayment, burstiness at a period boundary, and why a fair remainder is not a background-task reservation.

**If it fails / research angle:** distinguish kernel/VM enforcement granularity from arithmetic/callback defects. Performance experiments cannot support a bounded-service claim until this phase passes at the tested scale.

### Phase 5: reproducible experiment runner and observation audit

**Build:** serial shell runner, strict TSV experiment definitions, new run directories, complete manifests, C event checker/summarizer, scheduler-presence checks, request outcome tracking, and tracing-on/off modes.

**Test:** replay a seed across policies; verify identical work/arrival definitions; reject overwritten run paths; detect a deliberate malformed trace, truncated trace, accounting mismatch, missing worker, scheduler detach, workload timeout, and invalid enrollment. Confirm failure rows remain in the run index. Measure observation overhead.

**Acceptance/evidence:** `docs/reproduction.md`; one small end-to-end example for every policy; manifest and schema validation; all raw files retained; exit statuses and exclusion rules documented before confirmation.

**Owner explains:** why a benchmark command returning zero is insufficient, how to detect recovery contamination, and how to distinguish workload delay from runnable delay.

**If it fails / research angle:** collection defects and observer overhead must be fixed or bounded before interpreting p99 or throughput.

### Phase 6: synthetic screening and confirmation

**Run:** S0-S6 screening, freeze the selected confirmation matrix, then perform paired repeated trials across the required policies and budget fractions. Include a favorable case, saturation, depletion/boundary stress, frequent sleepers, and a no-benefit control.

**Test:** independently inspect at least one complete decision trace per mechanism; confirm candidate changes, credit, actual service, and unfinished work agree with aggregate summaries. Re-run a selected seed from a clean documented state.

**Acceptance/evidence:** raw run index including failures, frozen experiment table, per-run summaries, initial progress/latency/throughput figures, and an explanatory note for every chosen scenario. Mark pilot and confirmation results separately.

**Owner explains:** what each workload exposes; whether a result comes from queueing, budget depletion, fair-service compensation, or measurement noise; and which hypothesis was weakened.

**If it fails / research angle:** negative or inconclusive performance with correct mechanics is a valid research result. A correctness failure returns to its implementation phase and invalidates affected comparisons.

### Phase 7: paper-shaped Sysbench/MySQL evaluation

**Build/run:** small reproducible database preparation/warmup/reset, stable server enrollment and affinity, client placement, D0-D2, and D3 if timestamp/rate controls pass. Record the adaptation from the historical experiment.

**Test:** memory fit without swapping, CPU 1 client headroom, server thread creation/inheritance, equivalent dataset and durability, actual sleep/wakeup behavior, successful transaction definition, and standalone/co-run comparisons. Verify database helpers cannot bypass the intended scheduling scope unnoticed.

**Acceptance/evidence:** exact versions/configuration/script hash, preparation recipe, placement/enrollment evidence, database wait/I/O observations, transaction results, background progress, and an explanation of whether synthetic mechanisms generalize.

**Owner explains:** why `sysbench cpu` is not this experiment, why 80 client threads are not 80 CPU cores, and how I/O/locks can dominate response time.

**If it fails / research angle:** report memory, client, I/O, or enrollment bottlenecks distinctly. Do not rename a different database test as a historical reproduction. Request a documented scope adjustment if the application core cannot be completed.

### Phase 8: secondary Hackbench and targeted sensitivity

**Run:** one small communication-heavy benchmark and a background worker; optionally add period sensitivity at a fixed fraction. No new scheduling mechanism is introduced here.

**Test:** actual task count, policy coverage, fixed messages/loops, thread/process and transport settings, completion correctness, and observation overhead. Verify configurations are within the admitted population and recovery limits.

**Acceptance/evidence:** fully specified commands/build, repeated outcomes, completion time and background service, or an explicit record that this secondary phase was deferred.

**Owner explains:** which behavior is externally covered and why Hackbench completion time is not a pure context-switch cost.

**If it fails / research angle:** a transport or memory bottleneck is part of this benchmark's interpretation. It does not erase completed synthetic/database evidence.

### Phase 9: analysis, claim audit, and final-report draft

**Build/write:** C summaries, Gnuplot figures, paired run comparisons, failure/exclusion accounting, related-work discussion, and the LaTeX final-report draft within its page limit.

**Test:** independently recompute selected rows from raw data; verify percentile populations and censored requests; verify all plot inputs and units; audit that no historical or hypothetical number is presented as measured. Reproduce one figure from the documented commands.

**Acceptance/evidence:** each research question answered or marked unresolved; each claim linked to a figure/table/run set and causal trace; good and bad cases shown; implementation bugs separated from intended trade-offs; borrowed sources acknowledged.

**Owner explains:** the strongest supported claim, strongest counterexample, uncertainty, measurement limitations, and why the result may not generalize to bare metal or another workload.

**If it fails / research angle:** insufficient samples require more data or a narrower claim; an unexplained reversal requires diagnosis, not a rewritten story hiding it.

### Phase 10: reproduction package and course deliverables

**Deliver:** accessible implementation with build/run instructions; progress/final PDFs as required; a Zoom recording of at most five minutes; final report including the accessible recording link; source/revision and raw-data references sufficient to reproduce key results.

**Test:** rebuild in the documented guest; run the finite demo; verify normal detach and restoration; regenerate a key result/figure; check page limits, author name, references, working demo, and recording permissions. The owner must verify the recording is viewable without a permission request.

**Acceptance/evidence:** final artifact checklist, owner-understood algorithm and results, actual demonstration recording, reproduction log, and correct course submission files. This phase does not authorize automatic submission, publishing, or external sharing.

**Owner explains:** the algorithm using a small numerical example and the workload-dependent benefit/cost using measured data.

**If it fails / research angle:** fix reproduction or narrow claims before delivery. An inaccessible recording or a slide-only demo fails the stated deliverable regardless of benchmark quality.

### Suggested calendar and dependencies

| Period | Target |
|---|---|
| October 30 | Proposal decision and Phase 0 inventory; the proposal needs a plan, not completed results |
| October 31-November 6 | Harness/timing characterization and custom fair callback, Phases 1-2 |
| November 7-12 | Wakeup mechanics and bounded credit, Phases 3-4, as feasible |
| November 13 | Progress report; ensure the Phase 2 callback screenshot exists even if later gates remain open |
| November 14-22 | Runner and synthetic evaluation, Phases 5-6 |
| November 23-December 1 | Database adaptation and evaluation, Phase 7 |
| December 2-5 | Secondary checks if feasible, analysis and claim audit |
| December 6-10 | Final report, reproduction package, and Zoom demo |
| December 11 | Final report and video deadline |

This is a proposed schedule, not evidence of completion. Phase 2 smoke work can proceed with Phase 0 while Phase 1's timing investigation remains open. Performance phases depend on validated harness timing, policy correctness, and the runner. Analysis/documentation can progress independently using clearly labeled hypotheses and known limitations.

### Owner-facing verification interfaces to implement

These are planned entry points, not commands available in this documentation package. Each phase must implement and document its corresponding finite check, its expected output, and its prerequisites. The phase report must replace any examples with commands actually tested in the guest.

| Phase | Intended owner check | What a passing check must demonstrate |
|---|---|---|
| 0 | `make check-environment` | Current guest/API inventory and documented finite reference smoke evidence |
| 1 | `make check-harness` | Fixed work, checksums, clocks, arrivals, outcomes, and error cleanup |
| 2 | `sudo make check-fair` | Owner's callback, queue minimum, service accounting, retention, attach/detach |
| 3 | `sudo make check-wakeup` | Genuine eligibility, one opportunity, changed selection, finite uncapped behavior |
| 4 | `sudo make check-budget` | Shared allowance, actual charges, debt/refill, zero-credit progress, measured enforcement |
| 5 | `make check-runner` | Manifest/trace parsing, preserved failures, incomplete outcomes, detach detection using fixtures and finite integration evidence |
| 6 | `sudo sh scripts/run.sh experiments/core.tsv` | Frozen synthetic workload/policy comparisons with a complete run index |
| 7 | `sudo sh scripts/run.sh experiments/database.tsv` | Stable server/client placement and the documented database comparison |
| 8 | `sudo sh scripts/run.sh experiments/sensitivity.tsv` | Small secondary benchmark or period sensitivity, if included |
| 9 | `make check-analysis` | Selected summaries/figures independently reproducible from raw evidence |
| 10 | `make check-release` | Rebuild/run documentation, finite demo, report limits, and explicit owner checks for Zoom accessibility |

Privileged checks run only in the intended Linux guest and only after their code and target scope are understood. `make check-release` cannot automatically prove the instructor can access a Zoom link; it must expose that manual checklist item rather than print a false pass.

## 19. Project structure and planned command interfaces

Use descriptive names tied to purpose, not milestone numbers in production filenames. The following is the target source structure; this package initially supplies only its documentation and directories.

```text
bounded_wakeup_scheduler/
  README.md
  AGENTS.md
  PROJECT_SPEC.md
  SCHEDULER_EXPLAINED.md
  Makefile                         # guest builds; generated artifacts in build/
  include/
    bwb.h                          # shared ABI, units, modes, event definitions
  src/
    bwb.bpf.c                      # kernel policy and accounting
    bwb.c                          # loader, parameters, state, lifecycle
    enroll.c                       # scope/affinity/policy enrollment and restore
  workloads/
    bench.c                        # fixed-work, sleep, phases, arrival traces
    work.h                         # small checked work routines, if sharing helps
  tests/
    check_trace.c                  # independent event/invariant checks
    fixtures/                      # hand-calculated scenarios and bad traces
    expected.md                    # what the owner should observe
  scripts/
    run.sh                         # serial runs, new directories, failure index
    database.sh                    # named test DB prepare/warm/reset/run only
    collect.sh                     # bounded environment and scheduler evidence
  experiments/
    core.tsv                       # frozen per-run configurations
    database.tsv
    sensitivity.tsv
  analysis/
    summarize.c                    # request/run summaries and paired comparisons
    plot.gp                        # reproducible Gnuplot figures
  docs/
    course-project.pdf
    REFERENCES.bib
    PHASE_REPORT_TEMPLATE.md
    environment.md                 # generated in Phase 0
    api-audit.md
    timing-contract.md
    decisions.md
    reproduction.md
    phases/                        # one report per implementation checkpoint
  report/
    proposal.tex
    progress.tex
    final.tex
    figures/
  results/
    run-index.tsv
    <unique-run-id>/
      manifest.txt
      operations.csv
      policy-events.csv            # only when tracing is enabled
      counters.csv
      system.txt
      stdout.txt
      stderr.txt
      status.txt
  build/                           # ignored, reproducible
```

Do not create a generic framework, plugin architecture, custom database layer, background telemetry service, or a second scheduler implementation for convenience. Split a file only when it has a clear ownership/lifecycle boundary or becomes materially easier to understand and test.

Future command contracts should include:

- `build/bwb --help`: display policy modes, units, valid ranges, tracing scope, and target CPU.
- `build/bwb --mode fair-only|bounded|uncapped --cpu <id> ...`: loader; bounded parameters are validated before attachment.
- `build/enroll ...`: preserve/restore task policy and affinity; refuse unrelated or ambiguous targets.
- `build/bench --scenario <S0-S6> --seed <n> ...`: deterministic work/arrival specification, with explicit horizon/drain semantics.
- `build/check_trace <run-directory>` and `build/summarize <run-index>`: offline validation and analysis.
- `sh scripts/run.sh <frozen-matrix.tsv>`: serial orchestration; refuse existing result directories.

Every tool needs meaningful `--help`, strict parsing, documented units, and nonzero failure status. A recommended runner distinction is tool/workload error versus measurement-invalid versus valid; intentional experimental cutoff is an explicit outcome, not a disguised successful completion. Do not describe these interfaces as available until implemented and tested.

## 20. C, eBPF, and code-quality rules

### 20.1 Language and dependency boundary

Use C11 for ordinary userspace code and Clang's supported restricted C dialect for eBPF. POSIX threads, clocks, affinity, and Linux interfaces are permitted. The implementation language is C, including the checker and summarizer. Shell orchestrates existing executables; Gnuplot produces figures. Do not add Rust, a web dashboard, a Python policy/workload engine, or large dependencies for configuration parsing. A strict TSV matrix and a simple key/value manifest are sufficient.

Pin the reference headers and record the exact guest build environment. Build BPF for the guest ARM64 target, not the Mac's native userspace environment. Generated skeletons, objects, and binaries belong in `build/` and are never edited manually.

### 20.2 Naming, state, and arithmetic

- Use names that expose meaning and units: `period_ns`, `credit_ns`, `delta_cpu_ns`, `requested_slice_ns`, `wake_opportunity`, and `runtime_cursor_ns`.
- Keep independent concepts independent: wall timestamps, CPU service, virtual runtime, useful operations, requested grants, and actual charges.
- Use fixed-width integer types in shared ABI definitions, explicit ABI versions, documented padding, and compile-time size assertions where relevant.
- Use signed credit for debt and checked conversions at signed/unsigned boundaries. Validate multiplication, additions, period advancement, elapsed-counter subtraction, and percentage conversion.
- Reject zero periods, invalid CPU masks, unusable grants, negative durations, unsupported weights, population overflow, and inconsistent parameter combinations before attachment or release.
- In bounded mode require `0 < B < T`, positive `q`, and a usable `grant_floor`; FAIR_ONLY handles the zero-preference case. UNCAPPED reports boost service but has no credit-governed bandwidth claim.
- Do not add mirrored counters or cached state unless their distinct purpose and update owner are documented. A meaningful intermediate value used for an overflow check or explanation is preferable to an obscure one-line expression.

### 20.3 Lifetime, concurrency, and cleanup

Document who owns each map/state field, which callbacks can access it, and what kernel synchronization already exists. Use task references/lifetime-bound storage rather than trusting a bare TID after exit. Test fork/thread creation and partial cleanup. Check every relevant syscall, libbpf call, queue-transfer result, allocation, and file operation.

Do not hold BPF locks over helpers that disallow it, allocate unbounded data, loop without a verified bound, or sleep in a non-sleepable BPF callback. Do not use `volatile` as a substitute for synchronization. Avoid locks and allocations in hot paths unless necessary and permitted by the callback contract.

Handle SIGINT/SIGTERM in userspace with minimal signal-safe state changes. Let ordinary code perform cleanup. Restore only policy/affinity state this run changed. Preserve failure logs. Never use broad process-kill, map-removal, or filesystem-reset commands that can affect unrelated work.

### 20.4 Build and review

Compile userspace with strong warnings, treating project warnings as errors. Document justified exceptions from generated/upstream headers separately. Use available address/undefined-behavior sanitizers for userspace harness/checker/loader paths; they do not validate the BPF kernel program. Inspect verifier logs and structure layout.

Use small, reviewable changes tied to one phase's behavior. Comments explain invariants, ownership, and non-obvious kernel constraints. Do not narrate obvious assignments. Avoid excessive abstractions, dead feature flags, speculative tuning, or unrelated cleanup. Keep the policy understandable enough that the owner can explain every callback and every state field.

Tests must target meaningful failure modes: accounting conservation, queue ownership, eligibility, debt/refill, retention, incomplete work, and recovery. An independent trace checker should validate invariants and hand-calculated cases, not merely call the same implementation helper and declare agreement. No fabricated performance tests or assertions of expected speedup.

## 21. Project-specific Do's and Don'ts

### Do

1. Read the governing assignment and keep the individual-work/AI acknowledgment requirements visible.
2. Explain the current phase and its acceptance evidence before treating it as complete.
3. Preserve the old SRPT code, workload budgets, tolerances, and raw failures.
4. Verify current guest state rather than repeating historical claims as live facts.
5. Freeze clock, service, request, fairness, and cutoff definitions before comparisons.
6. Use actual runtime deltas and charge BOOST service to fair accounting too.
7. Keep credit shared per CPU, preserve negative debt, and bound saved positive credit.
8. Include all runnable candidates, including the retained previous task, in the stated comparison.
9. Keep one queue membership and one accounting cursor per task lifetime.
10. Compare Linux, FAIR_ONLY, bounded fractions, and the finite uncapped control.
11. Keep failed and incomplete trials in the run index.
12. Separate pilot exploration from frozen confirmation.
13. Include favorable, adverse, and no-benefit workloads.
14. Measure both background useful work and interactive latency.
15. Match priorities, groups, work counts, arrivals, database state, and placement.
16. Verify the actual application sleeping/runnable pattern.
17. Use complete short traces to explain aggregate results and quantify tracing cost.
18. State limitations, confidence/variability, and conditions on every important claim.
19. Record revisions and borrowed-source provenance.
20. Ensure the owner can reproduce, test, and explain each phase without hidden steps.

### Don't

1. Do not call an unmodified example scheduler the custom contribution.
2. Do not describe fair fallback as automatically switching tasks to Linux CFS/EEVDF.
3. Do not claim that a boost cap reserves the remaining CPU for one background task.
4. Do not reset budget on wakeup, fork, each task, or period advancement that erases debt.
5. Do not give a task a fresh virtual-runtime history after it sleeps.
6. Do not mistake callback invocations or kick requests for actual preemptions.
7. Do not equate wall time, requested slices, kernel service, and useful work.
8. Do not bypass selection by directly inserting waking tasks into a local queue.
9. Do not rely on callback ordering from another kernel without validation.
10. Do not add a minimum-sleep filter, special critical-worker label, or another fairness mechanism mid-experiment without a new design version.
11. Do not improve apparent latency by dropping pending requests from the denominator.
12. Do not compare per-thread fairness against per-application fairness without identifying the difference.
13. Do not claim `sysbench cpu` reproduces the database experiment.
14. Do not change database durability, cache warmth, or client placement between policies.
15. Do not use Hackbench as a pure measure of context-switch cost.
16. Do not select only the nicest seed, budget, percentile, or time interval for the report.
17. Do not hide a recovery to Linux inside a supposedly valid custom-scheduler result.
18. Do not loosen timing tolerances or quietly retune old workloads to obtain acceptance.
19. Do not claim infinite starvation, hard real-time guarantees, physical cache improvement, or broad optimality from finite VM traces.
20. Do not build optional dashboards, ML predictors, multicore balancing, or another scheduler before the core evidence and deliverables are secure.

## 22. Related research, original contributions, and our distinctions

These summaries describe the aspects relevant to this project. They do not claim exhaustive literature coverage. Public source code is prior work too. The implementation and report must cite borrowed mechanisms even when the course only requires a meaningful modification.

| Source | Original contribution relevant here | How this project uses it / differs |
|---|---|---|
| **The Battle of the Schedulers**, Bouron et al., USENIX ATC 2018 [R1] | Ported ULE to Linux to compare policies under otherwise matched conditions; connected surprising application outcomes to priority and placement choices | Adopt controlled explanation and a single-core contention pattern. Our project evaluates a new scoped BPF policy, not the paper's full ULE port |
| **ULE: A Modern Scheduler for FreeBSD**, Roberson, BSDCon 2003 [R2] | Combined interactive behavior with scheduler scalability and multiprocessor-oriented design; treated interactivity and other scheduling properties separately | Motivates preference for waking work. We omit full ULE classification and load balancing; studied historical ULE behavior must not be generalized to every current FreeBSD version |
| **scx_lavd**, current primary implementation [R3] | Uses measured behavioral/context information to influence latency-aware scheduling; its implementation includes mechanisms beyond simple wakeup priority | Strong evidence that behavioral preference is established territory. BWB deliberately studies a smaller shared-budget mechanism and explicit adverse workloads; it is not a reimplementation of LAVD |
| **ghOSt**, Humphries et al., SOSP 2021 [R4] | Delegates native-thread scheduling policy to userspace agents, with kernel communication and synchronized actions | Supports the value of adaptable scheduling mechanisms. Our decisions run in eBPF callbacks through sched_ext, not a ghOSt userspace agent or its transaction interface |
| **Shinjuku**, Kaffes et al., NSDI 2019 [R5] | Made fine-grained preemption useful for high-dispersion request workloads in a specialized system | Motivates varied request shapes and tail measurements. We do not reproduce its specialized dataplane, hardware mechanism, or microsecond performance claims |
| **FlexSC**, Soares and Stumm, OSDI 2010 [R6] | Separates syscall submission and execution to improve scheduling/locality of OS work | Motivates looking at mechanisms and indirect costs rather than one headline number. BWB does not implement exception-less syscalls or claim physical cache improvements in UTM |

Budget-based scheduling also has extensive prior art. Linux's SCHED_DEADLINE documentation describes EDF with CBS-style runtime/period control [R15]. BWB is not CBS, EDF, an admission-controlled reservation, or hard bandwidth isolation: exhausting our **preference** leaves a task runnable through the fair base. The original CBS paper is cited by that documentation, but its full text was not retrieved during preparation; do not represent this as a full CBS literature review.

The defensible course contribution is a clearly specified meaningful policy modification, clean C/eBPF implementation, correctness evidence, and an experimental account of where bounded preference helps, harms, or has no effect. Keep novelty claims at that scope.

## 23. Course deliverables and presentation plan

### 23.1 Proposal

Use the working problem statement, RQ1-RQ4, a concise description of the shared budget and fair base, synthetic plus database workloads, required baselines, and expected limitations. Keep all outcomes hypothetical. Observe the stricter proposal length interpretation in Section 1. The detailed development specification is not subject to the proposal's page limit and is not a substitute for the submitted PDF.

### 23.2 Progress report

Include current policy design, actual completed phases, remaining gates, any timing/API/enrollment issues, preliminary results only if valid, and a clear next-step plan. Include the owner's actual callback screenshot from Phase 2. A complete scheduler is not required by this milestone. Do not create a mock screenshot or relabel an unchanged upstream scheduler as the owner's work.

### 23.3 Final report, at most five pages

Suggested allocation, adjusted to the actual evidence and reference space:

| Portion | Content |
|---|---|
| Introduction | Problem, workload context, research questions, scoped contributions |
| Background / related work | Interactive preference, fair service, periodic budgets, prior systems |
| Design and implementation | Two queues, eligibility, charging/debt, retention, key engineering decisions |
| Evaluation | Environment, workload intentions, controls, metrics, quantitative figures and uncertainty |
| Discussion / conclusion | Good and bad regimes, mechanisms, failed hypotheses, limits, practical applicability |
| References and demo access | Borrowed sources, implementation/build/run access, accessible Zoom recording link |

Choose figures for explanatory value rather than filling every available page with numbers. Every result must refer to an identified run set and the tested source revision. Explain what remains unverified.

### 23.4 Zoom demo, at most five minutes

A proposed sequence is: 45 seconds for the scheduling problem and shared-budget rule; 45 seconds for the small workload and configuration; 2 minutes showing the actual running scheduler, operation progress, and budget state; 1 minute comparing a finite alternative configuration or showing a clear adverse case; and 30 seconds for the key limitation and reproduction pointer. Stay within five minutes.

The recording must show a working scheduler running a workload, not just slides or code. Use a finite prevalidated scenario and explain the selected budget. The final report needs a viewable Zoom link that the instructor can access without asking permission. The owner verifies accessibility before submitting.

### 23.5 Reproduction package

Provide C source, build instructions, pinned dependencies, configuration/matrix files, finite demo commands, valid test commands, meaningful raw evidence or a stable accessible location, analysis inputs, figure generation, and a failure/limitations note. Include source and data hashes and acknowledgments. Individual authorship and AI assistance must be disclosed according to the course rules; the owner is responsible for understanding and verifying the work.

## 24. References and provenance

Research links were consulted on October 30, 2026. Online main branches and latest documentation can change; pin implementation revisions in Phase 0. `docs/REFERENCES.bib` supplies citation keys for LaTeX writing. These references support the related-work and interface facts; the proposed BWB algorithm, workload variations, gates, and hypothetical calculations are our design choices.

- **R1.** Justinien Bouron, Sebastien Chevalley, Baptiste Lepers, Willy Zwaenepoel, Redha Gouicem, Julia Lawall, Gilles Muller, and Julien Sopena. *The Battle of the Schedulers: FreeBSD ULE vs. Linux CFS.* USENIX ATC 2018, pp. 85-96. [Paper and publication record](https://www.usenix.org/conference/atc18/presentation/bouron). Relevant sections: 4.2, 5.1, 5.2; Figure 1.
- **R2.** Jeff Roberson. *ULE: A Modern Scheduler for FreeBSD.* BSDCon 2003. [Publication and paper](https://www.usenix.org/conference/bsdcon-2003/ule-modern-scheduler-freebsd).
- **R3.** Changwoo Min and scx contributors. *scx_lavd: Latency-criticality Aware Virtual Deadline scheduler*, primary implementation. [Overview](https://github.com/sched-ext/scx/tree/main/scheds/rust/scx_lavd), [latency-criticality code](https://github.com/sched-ext/scx/blob/main/scheds/rust/scx_lavd/src/bpf/lat_cri.bpf.c). This is evolving code, not a separate peer-reviewed paper citation.
- **R4.** Jack Tigar Humphries et al. *ghOSt: Fast and Flexible User-Space Delegation of Linux Scheduling.* SOSP 2021, pp. 588-604. [Primary publication record](https://research.google/pubs/ghost-fast-and-flexible-user-space-delegation-of-linux-scheduling/).
- **R5.** Kostis Kaffes, Timothy Chong, Jack Tigar Humphries, Adam Belay, David Mazieres, and Christos Kozyrakis. *Shinjuku: Preemptive Scheduling for Microsecond-scale Tail Latency.* NSDI 2019, pp. 345-360. [Paper and publication record](https://www.usenix.org/conference/nsdi19/presentation/kaffes).
- **R6.** Livio Soares and Michael Stumm. *FlexSC: Flexible System Call Scheduling with Exception-Less System Calls.* OSDI 2010, pp. 33-46. [Publication record](https://www.usenix.org/conference/osdi10/flexsc-flexible-system-call-scheduling-exception-less-system-calls), [paper](https://www.usenix.org/legacy/event/osdi10/tech/full_papers/Soares.pdf).
- **R7.** Linux kernel documentation. *Extensible Scheduler Class.* [Interface, dispatch, switching, and ABI instability](https://docs.kernel.org/scheduler/sched-ext.html).
- **R8.** sched-ext contributors. *scx-c-examples*, pinned reference commit `370b1cea95c6bb668d5b9261f069d433142b9986`. [C example source](https://github.com/sched-ext/scx-c-examples/blob/370b1cea95c6bb668d5b9261f069d433142b9986/scheds/c/scx_simple.bpf.c).
- **R9.** Linux kernel documentation. *EEVDF Scheduler.* [Current fair-scheduler background](https://docs.kernel.org/scheduler/sched-eevdf.html).
- **R10.** UTM documentation. *System settings for QEMU.* [Architecture, memory, and CPU](https://docs.getutm.app/settings-qemu/system/).
- **R11.** Alexey Kopytov and contributors. *Sysbench*, official source and documentation. [Workloads, rate, concurrency, warmup, and statistics](https://github.com/akopytov/sysbench#usage), [read-write script](https://github.com/akopytov/sysbench/blob/master/src/lua/oltp_read_write.lua).
- **R12.** Linux Foundation realtime documentation. *Hackbench.* [Benchmark scope and limitations](https://wiki.linuxfoundation.org/realtime/documentation/howto/tools/hackbench). This page was accessible through first-party search content; a direct open later returned an access error. Verify installed help/source in Phase 8.
- **R13.** Linux perf manual. *perf-sched(1).* [Scheduling-event and delay analysis](https://man7.org/linux/man-pages/man1/perf-sched.1.html).
- **R14.** Linux man-pages project. *clock_getres / clock_gettime(2).* [Clock domains and interfaces](https://man7.org/linux/man-pages/man2/clock_gettime.2.html).
- **R15.** Linux kernel documentation. *Deadline Task Scheduling.* [EDF/CBS and reservation boundary](https://docs.kernel.org/scheduler/sched-deadline.html).
- **R16.** Linux kernel source, upstream tag v7.0. [Scheduler implementation reference](https://github.com/torvalds/linux/blob/v7.0/kernel/sched/ext.c), [public sched_ext definitions](https://github.com/torvalds/linux/blob/v7.0/include/linux/sched/ext.h). Ubuntu vendor behavior must still be checked against the installed guest.
- **Course source.** *CSE 506: Custom Linux Scheduler Using eBPF (v1.0)*, Fall 2026. User-provided PDF copied unchanged into `docs/course-project.pdf`. SHA-256: `fc0bdaae78e5e7c7cacb6922d1002c2eb585092b8956cb914ecb65a4e30a6422`.

[R1]: https://www.usenix.org/conference/atc18/presentation/bouron
[R2]: https://www.usenix.org/conference/bsdcon-2003/ule-modern-scheduler-freebsd
[R3]: https://github.com/sched-ext/scx/tree/main/scheds/rust/scx_lavd
[R4]: https://research.google/pubs/ghost-fast-and-flexible-user-space-delegation-of-linux-scheduling/
[R5]: https://www.usenix.org/conference/nsdi19/presentation/kaffes
[R6]: https://www.usenix.org/conference/osdi10/flexsc-flexible-system-call-scheduling-exception-less-system-calls
[R7]: https://docs.kernel.org/scheduler/sched-ext.html
[R8]: https://github.com/sched-ext/scx-c-examples/blob/370b1cea95c6bb668d5b9261f069d433142b9986/scheds/c/scx_simple.bpf.c
[R9]: https://docs.kernel.org/scheduler/sched-eevdf.html
[R10]: https://docs.getutm.app/settings-qemu/system/
[R11]: https://github.com/akopytov/sysbench#usage
[R12]: https://wiki.linuxfoundation.org/realtime/documentation/howto/tools/hackbench
[R13]: https://man7.org/linux/man-pages/man1/perf-sched.1.html
[R14]: https://man7.org/linux/man-pages/man2/clock_gettime.2.html
[R15]: https://docs.kernel.org/scheduler/sched-deadline.html
[R16]: https://github.com/torvalds/linux/blob/v7.0/kernel/sched/ext.c

## 25. Instruction coverage and acceptance checklist

| Requested item | Specification location / evidence |
|---|---|
| Explain project and intended outcomes | Sections 2-4, 16; learning companion |
| Cover assignment requirements and deliverables | Sections 1 and 23; original assignment retained |
| Define actual algorithm and mathematical examples | Sections 6-7; walkthrough examples |
| Explain UTM machine and usefulness | Section 5; recorded versus current state distinction |
| Detailed workloads, intentions, and exposed choices | Sections 9-11 and scenario table |
| Good side, bad side, favorable and adverse cases | Sections 3, 9, 15-17 |
| Research methodology, evaluation, metrics, uncertainty | Sections 12-15 |
| Related papers, original contributions, scoped novelty, citations | Sections 22-24; BibTeX file |
| Clean project structure and C implementation plan | Sections 8 and 19-20 |
| Phase-by-phase implementation, understanding, tests, and failure diagnosis | Section 18; phase-report template |
| Detailed Do's and Don'ts | Section 21; AGENTS.md |
| Reproduction, debugging, bottlenecks, research interpretation | Sections 12, 14-15, 18, 23 |
| Clear Codex handoff and review checkpoints | README.md, AGENTS.md, Section 18 |

Before declaring an implementation phase passed, fill its evidence and understanding checks. Before final submission, verify every governing assignment item again against the unchanged PDF. This design document itself is complete as a plan; implementation status begins at Phase 0, with no new benchmark results asserted.
