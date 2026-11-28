# Phase 0 inventory checkpoint

November 3, 2026, America/New_York. Status **PARTIAL**. This is the documentation package with local C and shell additions. See [environment inventory](../environment.md) for host evidence and historical guest versions, and [API audit](../api-audit.md) for the open kernel questions.

The project targets an explicitly enrolled set of tasks pinned to one guest CPU. The first integration milestone is a fair-only scheduler with two virtual-time queues and an unpinned loader link. A live guest check is required before freezing callback and enrollment design.

| Check | Reproduce | Expected | Observed |
|---|---|---|---|
| Host inventory guard | `make check-environment` on Darwin | Reject the host | Rejected with a guest-only diagnostic |
| Inventory script syntax and help | `sh -n scripts/check-environment.sh && sh scripts/check-environment.sh --help` | Exit zero | Passed |
| Guest inventory and reference smoke test | Run inventory from a guest shell, then inspect the installed API and recovery path before any attach | Current toolchain and finite attach/detach evidence | Pending guest access |
| Pure policy fixtures | `make check-policy` | Correct fair ordering and budget accounting | Passed with Apple Clang 16 |
| Sanitized policy fixtures | `cc -std=c11 -Wall -Wextra -Werror -Wconversion -Wshadow -fsanitize=address,undefined -O1 -g -Iinclude tests/check_policy.c -o build/check_policy_sanitized && ./build/check_policy_sanitized` | No diagnostics | Passed |

The first code increment is the portable policy logic in `include/bwb_policy.h`. It covers two-head and retained-task selection, the sleeper clamp, cursor-based service charging, and grant clipping and replenishment. A fixture charges six service units against four units of credit, then verifies that a four-unit refill leaves two. The fixtures do not exercise wake eligibility transitions, kernel queue ownership, runtime counter update timing, or BPF verification. No guest trace or performance result was collected.

A guest vCPU is a Linux scheduling target backed by the host's virtual machine execution. A scoped policy controls explicitly enrolled tasks on that target. Host scheduling and higher-precedence guest tasks can still interrupt their execution.

The phase remains open. The next evidence required is a live inventory and a finite reference check in the existing guest. The workload timing and kernel implementation checkpoints remain pending.
