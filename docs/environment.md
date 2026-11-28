# Environment inventory

Checked November 3, 2026 (America/New_York). The available shell runs Darwin 23.6.0 on ARM64 with Apple Clang 16.0.0 and GNU Make 3.81. The project package contains source documentation and no Git metadata. UTM lists the `srpt-linux` bundle. Its saved configuration uses emulated networking with an empty port-forward list. The host command `utmctl status srpt-linux` exited 134 from the execution environment. The historical `m0` and `srpt_sched` records cited by the specification are unavailable at their recorded host paths.

The project specification records a two-vCPU ARM64 Ubuntu guest, kernel 7.0.0-38-generic, Clang 21.1.8, bpftool 7.7.0, libbpf 1.6.3, and C examples revision `370b1cea95c6bb668d5b9261f069d433142b9986`. These are historical values. Live kernel, BTF, affinity, cgroup, current scheduler state, recovery access, and reference checkout are pending.

From a shell inside the guest, in a separate copy of this project, run `make check-environment`. The read-only target prints the current scheduler state, enable sequence, CPU masks, cgroup and tooling and checks for readable kernel BTF. Preserve its output with the subsequent API and recovery evidence.

## Live guest check

On November 3, 2026, the UTM guest agent confirmed Ubuntu 26.04.1 LTS on kernel `7.0.0-38-generic`, aarch64, CPUs 0 and 1 online and available to the agent, and readable kernel BTF. Clang reported 21.1.8, GCC 15.2.0, bpftool 7.7.0, and pkg-config reported libbpf 1.6.3. The installed reference checkout matched revision `370b1cea95c6bb668d5b9261f069d433142b9986`. The scheduler started disabled. Testing used a new guest scratch directory and CPU 0 for the enrolled workloads. See the [build and inventory log](../results/fair-smoke.9dZxM63V/build-first.log).
