# Phase completion report

Copy this template to `docs/phases/phase-<number>-<purpose>.md`. Fill it with actual evidence. Do not mark a planned test as executed.

## Identity and status

- Phase and objective:
- Date/time and timezone:
- Source revision and dirty-state description:
- Kernel/toolchain/reference revision:
- Status: NOT STARTED / IN PROGRESS / PASSED / FAILED / PARTIAL:
- Previously authorized phase scope:
- Prerequisites actually satisfied:

## What changed and why

Explain the behavior implemented in plain language, then identify the relevant files/functions. Link each change to a requirement or invariant. State what is still planned. Identify any change from the approved specification and its decision record.

## The owner should now observe

Describe a small causal example: starting state, event, expected selection/accounting change, and expected visible evidence. Distinguish requested behavior from an actually measured outcome.

## Reproducible verification

For each meaningful test, record:

| Test | Exact command / preconditions | Expected result | Actual result | Raw evidence path | Status |
|---|---|---|---|---|---|
| Fill with actual tests | | | | | |

Include setup and teardown, scope/affinity, actual parameters, return status, and whether tracing was enabled. Explain how the owner can rerun a finite test without overwriting results.

## Accounting and policy evidence

Where relevant, show one trace with task lifetime, queue membership, previous-task participation, eligibility, virtual runtime, requested slice, actual CPU service, credit, refill, and debt. Explain why a kick, dispatch request, and actual task switch are different observations. State record loss and instrumentation overhead.

## Failures, bottlenecks, and unverified items

For each issue record the symptom, minimal reproduction, raw evidence, suspected cause, alternative explanation, affected gate/claim, and next diagnostic. Separate:

- implementation defect;
- workload or collector defect;
- environment/measurement limitation;
- correctly implemented but adverse policy behavior.

Do not overwrite old failures after a repair. State which runs are invalidated and must be repeated.

## Research interpretation

- Which research question does this phase support?
- Which observation would support a different explanation?
- What can now be claimed, and what still cannot?
- Are the observations correctness evidence, pilot performance, confirmation data, or historical records?
- Did a result weaken a hypothesis or reveal a limitation?

## Owner understanding checkpoint

Give 2-3 questions tied to this phase, followed by concise expected explanations. Include a numerical example when accounting is involved. Avoid a superficial "Does this make sense?" checkpoint.

## Acceptance and next phase

- Acceptance criteria satisfied, with evidence:
- Criteria not satisfied:
- Exact independent work that can continue:
- Dependent work still blocked:
- Proposed next phase and reason:
- Existing authorization to continue through additional phases, if any:

Pause at the checkpoint unless continuation was already authorized. Do not require a second approval for a phase scope already authorized. Never infer approval from elapsed time.
