# UTM scheduler comparison pilot

November 3, 2026, America/New_York. Status **PARTIAL**. All 16 diagnostic trials completed in the existing ARM64 Ubuntu guest on kernel `7.0.0-38-generic`. The scheduler built against guest BTF and the host and guest policy fixtures passed. This pilot precedes the timing and trace acceptance gates.

Reproduce from the project directory inside the guest with `sudo sh scripts/run-pilot.sh NEW_RESULT_DIRECTORY`. The script builds from source and runs four rounds with rotated mode order. Linux uses the default policy with sched_ext disabled. Each BWB trial verifies scheduler identity and enable sequence before and after the workload and confirms disabled state after detach. The final trial ended with sched_ext disabled at enable sequence 20. The environment, source hashes, per-release samples and scheduler counters are in the [raw run directory](../../results/utm-pilot.Ol0utzUk/).

Each trial uses two processes on CPU 0. The interactive process has 400 absolute releases spaced 5 ms apart. Each request performs 30,000 fixed computation steps. The background process completes as many equal work chunks as it can during the same nominal two-second interval. Every trial completed all 400 requests with the same interactive checksum. A request counts as late when it finishes at or after its next scheduled release. Late work can carry into later releases. Resume delay measures the time from the planned release to userspace execution after the sleep. It includes timer delivery. Response time ends at completion of the fixed computation.

BWB uses a 4 ms requested slice. Bounded mode uses 20 ms of credit per 100 ms and a 1 ms minimum grant. These are diagnostic settings. The aggregate credit samples do not establish when or whether individual requests encountered depleted credit.

| Policy | Median trial p95 resume delay | Median trial p95 response | Late requests / 1,600 | Median background chunks / trial |
|---|---:|---:|---:|---:|
| Linux default | 0.231 ms | 0.292 ms | 13 | 34,127 |
| BWB fair-only | 23.128 ms | 23.191 ms | 1,546 | 32,638 |
| BWB bounded | 1.759 ms | 1.829 ms | 8 | 33,092 |
| BWB uncapped | 0.183 ms | 0.474 ms | 28 | 31,650 |

Both boost modes reduced lateness relative to the custom fair-only scheduler on this workload. Linux had a lower median trial p95 response than any BWB mode. Bounded had the fewest late requests in the sample, and its individual trial p95 responses ranged from 0.180 to 3.703 ms. Four trials per mode and that spread limit conclusions about differences between Linux and the boost modes. Background chunks measure completed work under contention. An isolated run would be needed to compute slowdown.

The next verification gate is a complete per-decision trace, including the timer-to-runnable transition, candidate identity, granted slice, actual service, and credit around replenishment. The current results do not resolve the effect of the cap on each dispatch or establish a calibrated enforcement envelope.
