# Fair and boost scheduler smoke checkpoint

November 3, 2026, America/New_York. The local source was built and exercised in the existing ARM64 Ubuntu guest on kernel `7.0.0-38-generic` using its BTF and the pinned C example headers. Status is **PARTIAL** for the project phase gates. The executable passed the finite smoke checks below.

The BPF scheduler uses task storage and two virtual-time dispatch queues. Dispatch compares both heads and the retained previous task. Fair-only uses this ordering for every decision. The boost modes give an eligible sleeper preference when it has competition. The bounded mode clips the grant to the slice, available credit and time left in the period. Every observed CPU-service delta advances virtual runtime. The bounded balance also pays for actual boosted service.

The loader uses the pinned reference headers and their compatibility initialization. It attaches a partial-switching struct_ops link without pinning it. Enrollment starts an explicitly launched command on the target CPU at nice 0. This prototype relies on explicit Linux `SCHED_EXT` enrollment and singleton affinity. A workload-specific admission registry and existing-thread policy restoration are deferred. The smoke workers exit before detach.

| Check | Reproduction inside the guest | Observed |
|---|---|---|
| Compile and policy fixtures | `make check-policy scheduler` | Native fixtures passed. BPF and both userspace executables built. |
| Fair-only | `sudo sh scripts/check-fair.sh 0 --mode fair-only` | 173 running callbacks, 7 retained decisions, zero boosts and failed moves. |
| Uncapped | `sudo sh scripts/check-fair.sh 0 --mode uncapped` | 13 boost episodes and 599,957 ns of boost service. |
| Bounded smoke | `sudo sh scripts/check-fair.sh 0 --mode bounded --period-ns 100000000 --budget-ns 20000000 --grant-floor-ns 1000000` | 13 boost episodes and 511,168 ns of boost service. |
| Bounded debt diagnostic | `sudo sh scripts/check-fair.sh 0 --mode bounded --period-ns 5000000000 --budget-ns 1 --grant-floor-ns 1` | One episode charged 30,042 ns. The balance reached −30,041 ns and the workload completed through fair service. |
| Invalid bounded parameters | `build/bwb --cpu 0 --mode bounded --period-ns 1 --budget-ns 1 --grant-floor-ns 1` | Rejected with exit status 1. |

Each smoke run checked both workers' output, the active scheduler identity and enable sequence, and final disabled state. Counters are periodic aggregate samples. The raw [guest smoke logs](../../results/guest-check-20261103/) and [build log](../../results/mode-smoke.uz0REQH7/build-modes.log) preserve the results. Earlier build failures and the initial fair-only result are saved in the [first build and smoke evidence](../../results/fair-smoke.9dZxM63V/).

A 1 ns request is an intentional diagnostic. Its observed service shows why a requested slice cannot be treated as measured service. It provides no timing calibration. The fixture tests show debt repayment and fair progress at zero credit. The guest still needs event traces to check sleep eligibility, exact selection, repayment across period boundaries and accounting conservation. The calibrated workload harness, the callback screenshot and performance experiments are pending.

For an owner check, compare the 1 ns initial credit with the 30,042 ns service in the debt log. The difference explains the negative balance. Both workers still finish because exhausted credit removes preference while keeping both queues available to fair selection.
