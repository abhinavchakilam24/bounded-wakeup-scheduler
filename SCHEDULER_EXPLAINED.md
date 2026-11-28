# How this scheduler works

This is the learning companion to [PROJECT_SPEC.md](PROJECT_SPEC.md). It explains the proposed algorithm, the mathematics, the machine, and the observations that would tell us whether the implementation is correct. Every numerical example below is a hand calculation, not a benchmark result.

## 1. The problem in one concrete situation

Imagine a continuously computing background job and several workers that mostly sleep. A sleeping worker wakes, performs a little computation, and sleeps again. Giving it CPU time promptly can improve response time. But enough such workers can collectively keep the CPU occupied, repeatedly delaying the background job.

We want to investigate a controlled compromise: provide a limited amount of preferential service, then let a fair policy decide. We are not trying to identify the meaning of an application from its name, estimate its total remaining computation, or guarantee a deadline.

The policy's descriptive name is **Bounded Wakeup Boosting**, or BWB. Its three main ingredients are:

1. A short execution opportunity earned by a genuine sleep/wakeup transition.
2. A common budget limiting execution selected through the boost path.
3. A fair service history that is updated even when a task receives a boost.

All three live inside the custom eBPF scheduler. A task does not switch between a ULE scheduler and Linux CFS whenever the budget changes. Linux's default scheduler is a separate experimental baseline. See the [interface and related-work references](PROJECT_SPEC.md#24-references-and-provenance).

## 2. What the fair base remembers

For equal-priority tasks, maintain a number called virtual runtime:

`v_i = previously charged CPU service for task i`, adjusted by the documented initialization/sleeper rule.

If a task runs for 1 ms of accounted CPU time, its value increases by 1 ms. A smaller value means it has received less charged service relative to the scheduler's current fair history, so fair selection prefers it.

Example:

| Ready task | Virtual runtime |
|---|---:|
| A | 3 ms |
| B | 7 ms |
| C | 5 ms |

Fair selection chooses A. If A receives 1 ms, its value becomes 4 ms. Its time was service, not simply elapsed wall time: if the VM or a higher scheduling class interrupted it, it may have received less than one millisecond of CPU service during a longer wall interval.

This is a simple fair base, not the complete current Linux fair scheduler. New tasks begin at the current fair floor. Sleeping tasks keep their charged history, with bounded lag so an old sleeper cannot accumulate unlimited historical credit. The exact rules are in specification Section 6.

## 3. Why two queues do not mean two fairness systems

The scheduler keeps two queues, both sorted by virtual runtime:

| Queue | Contents |
|---|---|
| QB | Runnable tasks with one unused wakeup opportunity |
| QN | Other runnable tasks |

Suppose the smallest values are:

```text
QB: I, virtual runtime 5 ms
QN: A, virtual runtime 3 ms
```

With usable boost credit, the scheduler may select I first. Without credit, it compares the two queue heads and chooses A.

I remains runnable in QB when the pool is empty. It can still win fair selection. We do not strand it until a refill, put it into a sleeping state, or insert it into both queues.

A still-runnable previous task also participates in the comparison, even if the kernel has not reinserted it into either queue yet. Ignoring it can silently change the algorithm. This is one of the correctness checks the implementation phases must demonstrate.

## 4. A mathematical example of useful preference

Take an already-running system at a scheduling decision. Task A has `v_A = 3 ms`. Task I has `v_I = 5 ms` because it received more CPU earlier, then genuinely slept and woke. Its next operation needs 1 ms of CPU work. There is available boost credit. The maximum slice is 1 ms in this idealized example.

With FAIR_ONLY and the documented preference for the previous task on an exact tie:

| Time interval | Selected task | State after the interval |
|---|---|---|
| 0-1 ms | A | `v_A = 4`, `v_I = 5` |
| 1-2 ms | A | `v_A = 5`, `v_I = 5` |
| 2-3 ms | A, retained on the exact tie | `v_A = 6`, `v_I = 5` |
| 3-4 ms | I | I finishes its 1 ms operation |

With BWB, I may run during 0-1 ms and finish at 1 ms. Its virtual runtime becomes 6 ms and the pool loses 1 ms of credit. A still has the lower value, 3 ms, and can receive fair service afterward.

The benefit is earlier response for I. The cost is postponing A's service. Fair accounting remembers the preference rather than giving I a free extra allotment later. This example is a steady-state snapshot; a newly created I would start at the current fair floor, not arbitrarily at 5 ms.

Also notice a case with no selection benefit: if I already had the smallest fair value, fair selection might choose it anyway. We therefore record whether BOOST actually chose a different task from the fair candidate, rather than equating every boost-path episode with an improvement.

## 5. How the shared budget is calculated

Let:

- `T = 20 ms`: replenishment period measured by a monotonic clock.
- `rho = 20%`: configured preference allowance fraction.
- `B = rho * T = 4 ms`: maximum positive credit.
- `C`: current signed credit balance.

Start with `C = 4 ms`. Consider three actual boosted execution episodes, each within a suitable requested maximum slice:

| Actual boosted service | Credit afterward |
|---|---:|
| 1.0 ms | 3.0 ms |
| 1.5 ms | 1.5 ms |
| 1.5 ms | 0 ms |

No task gets a private 4 ms pool. There is one pool shared by the measured CPU's managed tasks. Creating more workers does not multiply it. Sleeping does not refill it.

When credit is exhausted, the scheduler uses fair selection. An interactive task with the lowest fair value can still execute immediately. Exhaustion means loss of preference, not a mandatory wait until the next period.

The 20 ms/4 ms values are explanatory. The actual period, slice, and minimum usable grant will be selected only after timing and enforcement checks in the VM.

## 6. Why actual service and negative debt matter

Suppose there is only 0.5 ms credit left, so the scheduler requests a 0.5 ms boost. The task actually executes for 0.7 ms before stopping.

`C_new = 0.5 - 0.7 = -0.2 ms`.

That negative value is meaningful. A kernel timer or delayed stop allowed more service than requested. When one replenishment period advances:

`C_new = min(4, -0.2 + 4) = 3.8 ms`.

If we simply reset credit to 4 ms, we forgive real preferential execution. Repeated forgiveness could make the policy look bounded while granting more service than intended.

The implementation must charge the old episode before processing a new replenishment. Its accounting cursor prevents the same runtime being charged at dispatch and again at stopping. A task selected but never actually run is not charged a fictional grant.

Debt does not fix arbitrary timing errors. We still need to measure whether slice and accounting granularity are adequate for the selected parameters. If the allowed budget and the observed timer/accounting quantum have similar sizes, a fine-grained cap claim is not supported.

## 7. The fraction is not a reservation for one task

Under ideal continuous managed CPU availability, a 20% allowance limits long-run boost-path service to approximately that rate, with an initial burst and a bounded enforcement overrun. The rest is fair-selection opportunity, after interruptions and overhead.

Fair selection serves **all runnable tasks**. If an illustrative fair portion of 80% were evenly divided among five continuously runnable tasks, each would receive 16%, not 80%. Actual compensation for prior boosts can produce another distribution. The exact background result must be measured.

Nor is this an exact sliding-window limit. Four milliseconds can be spent near the end of one period and four more after replenishment. A boundary-crossing interval may contain both. That is why synchronized arrivals and arrival offset are core workloads.

Finally, a wall-clock allowance does not guarantee the VM receives a corresponding amount of physical execution. Higher scheduling classes, host activity, and interruptions consume or remove capacity. We report actual service and available conditions rather than presenting the configured ratio as a measured CPU share.

## 8. The event flow

```text
Genuine sleep -> wakeup
        |
        v
One wakeup opportunity; preserve fair-service history
        |
        v
Enqueue in QB using virtual-runtime ordering
        |
        v
CPU needs a scheduling decision
        |
        v
Account previous execution once; advance budget period/debt
        |
        +-- Only one candidate? ------------------> FAIR selection
        |
        +-- Usable credit and boost candidate? ---> BOOST selection
        |
        +-- Otherwise ----------------------------> FAIR minimum across both queues
                                                        |
                                                        v
Actual execution consumes the wakeup opportunity
        |
        v
All actual service advances virtual runtime
BOOST actual service also consumes shared credit
        |
        +-- Task blocks -> later genuine wake may earn another opportunity
        |
        +-- Still runnable -> ordinary queue, unless retained under the same policy rules
```

This flow is a policy explanation. The installed kernel's callback ordering and task ownership determine the exact implementation, which Phase 0 audits and later traces must verify.

## 9. Why workload choice can reverse the result

| Situation | Why BWB might help | Why it might fail or hurt |
|---|---|---|
| A little short waking work plus CPU computation | The pool can advance responses before computation resumes | Linux may already provide prompt responses; custom overhead can outweigh the gain |
| Many individually sleeping workers | A shared cap can preserve fair-selection opportunities | Aggregate demand can saturate the CPU; one background thread may still have little entitlement |
| Important work arriving after other wakes | There may be enough credit to help it | The pool may already be empty, and wake frequency does not reveal importance |
| Database plus computation | Some database workers may benefit from faster runnable service | Disk, locking, client capacity, or durability may dominate |
| Only CPU-bound workers | The fair base should remain usable | There is little useful boost opportunity, so overhead can be pure cost |

Our workload set deliberately includes each situation. We compare Linux, FAIR_ONLY, bounded fractions, and a finite uncapped control. The uncapped control is not a full ULE implementation. Correct negative results are valuable: they identify the limits of the design.

## 10. Your UTM machine: useful, with a clear boundary

The existing records describe the following setup; Phase 0 will verify what is current:

| Item | Recorded specification |
|---|---|
| Physical machine | MacBook Air M1, 8 GB RAM |
| Virtualization | UTM 5.0.8, QEMU, ARM64 hardware virtualization |
| Linux guest | Ubuntu Server 26.04.1 LTS, aarch64 |
| CPUs | 2 virtual CPUs |
| Guest RAM | 3072 MiB |
| Virtual disk | 30 GiB |
| Kernel | 7.0.0-38-generic, with recorded sched_ext/BPF/BTF support |
| C toolchain | Recorded Clang 21.1.8 and GCC 15.2.0; libbpf 1.6.3 |

The plan puts measured workers and database execution on one guest CPU, and the controller/client on the other. This is useful for studying queueing, virtual runtime, shared credit, and background progress with modest resources. It avoids making multicore placement part of the main research question.

It is not equivalent to having a dedicated physical M1 core. The host schedules the virtual CPUs; virtual timers and accounting may be coarse; host memory pressure can interfere. Keep small data and bounded worker populations. Pilot the database before attempting the paper-sized concurrency.

The old project already records an unresolved short-job timing issue. That is a reason to verify the measurement scale early. It does not mean the policy cannot be implemented, and it does not justify claiming precise short-latency improvements without evidence. Read specification Sections 5 and 12.3 for the distinction between old evidence, fresh checks, and supported claims.

## 11. How you will know what each phase accomplished

Every implementation phase ends with a report containing the actual changes, exact tests, observed results, evidence paths, failures, and a short understanding check. The full phase list is in specification Section 18.

At key checkpoints, you should be able to answer:

1. **After the environment phase:** which Linux tasks and CPU does our policy control, and what interruptions remain outside it?
2. **After the workload phase:** is this fixed work, a CPU-time budget, or a wall-time loop? What happens to arrivals when the worker falls behind?
3. **After fair scheduling:** why did this task win the next fair selection, and was the previous task considered?
4. **After wakeup boosts:** what genuine transition earned this opportunity? Did it actually change the selected task?
5. **After the budget phase:** what service consumed credit, did overshoot survive replenishment, and could a new worker create extra credit?
6. **After experiments:** which workload feature caused the observed benefit or regression, and which matched control supports that explanation?

If these questions cannot be answered from the saved records, the phase is not sufficiently explained. A callback printing a message proves execution, not policy correctness; a plausible graph proves neither accounting nor causality by itself.

## 12. What must be decided by evidence before implementation proceeds

The policy structure is defined. The remaining implementation gates include the actual kernel callback/retention contract, stable external-task enrollment, observed service/timer granularity, calibrated work counts, valid budget/slice ranges, and the final confirmation matrix. Codex must record these decisions rather than quietly guessing them.

The research outcome could be a useful middle region, a narrow benefit over the simple custom base, no gain over Linux, or failure to enforce fine budgets at the desired scale. The project's value comes from a working, understandable policy and evidence explaining those outcomes.
