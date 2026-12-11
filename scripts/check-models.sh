#!/bin/sh
# Conformance of the baseline ports (docs/same-kernel-schedulers.md §7, gate 2): each
# check runs a suite preset through scripts/run-suite.sh and asserts a behaviour the
# ported rules imply, with bounds fixed before any comparison data.
#
#   sudo sh scripts/check-models.sh NEW_RESULT_DIRECTORY NS_PER_STEP
set -eu
test "$#" -eq 2 || { echo 'Usage: check-models.sh NEW_RESULT_DIRECTORY NS_PER_STEP' >&2; exit 2; }
out=$1
step=$2
mkdir "$out"
{
	printf 'id\tpreset\tpolicy\tpolicy_args\tworkload_args\thorizon_ns\tcorun\n'
	# 10 s: one ULE slice (~94 ms) is then under 2% of each hog's share. ULE equalises
	# hogs only over its ~10 s %CPU decay, so its shares are compared over 60 s (D14).
	for policy in floor cfs cfs-nogroup; do
		printf '%s-hogs\twork1-hogs\t%s\t-\t-\t10000000000\t-\n' "$policy" "$policy"
	done
	printf 'ule-hogs\twork1-hogs\tule\t-\t-\t60000000000\t-\n'
	# The ULE timer check compares the loader's whole-run picks with the window's
	# releases, so these rows have no warm-up.
	for policy in floor cfs ule; do
		printf '%s-timer\twork2-timer\t%s\t-\t--warmup-ns 0\t3000000000\t-\n' \
			"$policy" "$policy"
	done
	for policy in cfs ule; do
		printf '%s-forkramp\twork6-forkramp\t%s\t-\t-\t3000000000\t-\n' "$policy" "$policy"
	done
	printf 'ule-yield\twork6-yieldlock\tule\t-\t-\t5000000000\t-\n'
	for policy in cfs cfs-nogroup ule; do
		printf '%s-groups\twork9-app\t%s\t-\t-\t3000000000\twork9-app --count 4\n' \
			"$policy" "$policy"
	done
} > "$out/matrix.tsv"
sh scripts/run-suite.sh "$out/matrix.tsv" "$out/run" --ns-per-step "$step"

value()
{
	awk -F, -v name="$2" '$1 == name { print $2; found = 1 } END { if (!found) print "nan" }' \
		"$out/run/$1/metrics.csv"
}

# expect ROW METRIC LOW HIGH WHY
expect()
{
	got=$(value "$1" "$2")
	if awk -v v="$got" -v lo="$3" -v hi="$4" 'BEGIN { exit !(v != "nan" && v >= lo && v <= hi) }'; then
		printf 'PASS %-18s %-22s %-12s %s\n' "$1" "$2" "$got" "$5"
	else
		printf 'FAIL %-18s %-22s %-12s expected [%s, %s]: %s\n' "$1" "$2" "$got" "$3" "$4" "$5"
		failed=1
	fi
}

# ratio ROW NUMERATOR DENOMINATOR: one metric as a fraction of another.
ratio()
{
	awk -v a="$(value "$1" "$2")" -v b="$(value "$1" "$3")" \
		'BEGIN { if (a == "nan" || b == "nan" || b == 0) print "nan"; else print a / b }'
}

# expect_ratio ROW NUMERATOR DENOMINATOR LOW HIGH WHY
expect_ratio()
{
	got=$(ratio "$1" "$2" "$3")
	if awk -v v="$got" -v lo="$4" -v hi="$5" 'BEGIN { exit !(v != "nan" && v >= lo && v <= hi) }'; then
		printf 'PASS %-18s %-22s %-12s %s\n' "$1" "$2/$3" "$got" "$6"
	else
		printf 'FAIL %-18s %-22s %-12s expected [%s, %s]: %s\n' "$1" "$2/$3" "$got" "$4" "$5" "$6"
		failed=1
	fi
}

failed=0
for row in floor-hogs cfs-hogs cfs-nogroup-hogs ule-hogs floor-timer cfs-timer ule-timer \
	   cfs-forkramp ule-forkramp cfs-groups cfs-nogroup-groups ule-groups; do
	expect "$row" policy_unaccounted_gaps 0 0 'every run charged once'
	expect "$row" policy_guard_events 0 0 'no task waited for the watchdog guard'
done
# Two equal CPU-bound tasks share the CPU equally over the run (ULE's ~94 ms slices
# make single seconds lumpier, so whole-run shares are compared; ULE's run is 60 s).
for policy in floor cfs cfs-nogroup ule; do
	expect "$policy-hogs" g0_jain_total 0.9975 1 'two hogs within 5% of 50/50'
done
# ULE: each hog starts with ~100 ms of sleep history (the start barrier), so it is
# interactive for its first ~60 ms of CPU, then scores 50 and stays batch.
expect_ratio ule-hogs policy_batch_picks policy_decisions 0.75 1 'hogs are mostly batch'
# ULE: batch threads that yield are requeued at their own priority on a calendar that
# rotates at 127 Hz, so none waits longer than about half a second (D17).
expect ule-yield policy_max_wait_ns 0 2e9 'the calendar keeps rotating'
# ULE: a sleeper is interactive; its strictly better priority sets NEEDRESCHED on the
# running batch thread (sched_setpreempt), so it runs within a tick of waking.
expect_ratio ule-timer policy_interactive_picks g0_completed 0.9 1.2 'timer is interactive'
expect ule-timer g0_wait_ms_p50 0 1 'NEEDRESCHED switches to the timer promptly'
# Paper §5.2: threads created late inherit the creator's computing and start batch;
# interactive siblings saturate the CPU, so ULE starves them and CFS does not.
expect ule-forkramp g0_starved_threads 1 1e9 'late-created threads starve under ULE'
expect cfs-forkramp g0_starved_threads 0 0 'CFS serves every thread'
# A 1 ms timer thread placed latency/2 behind min_vruntime preempts a hog on wakeup
# (check_preempt_wakeup); floor never preempts, so a timer waits for the rest of the
# hog's 4 ms slice, about 2 ms at the median. Medians test the mechanism; tails also
# carry this VM's timing noise and are reported, not gated.
expect cfs-timer policy_preempt_kicks 1 1e12 'wakeups trigger CFS preemption'
expect cfs-timer g0_wait_ms_p50 0 1 'timer runs within 1 ms of release'
expect floor-timer g0_wait_ms_p50 1 4 'FIFO timer waits out the hog slice'
# One thread against four: fairness between cgroups first gives the single-thread
# application half the CPU; without groups it gets one fifth.
expect cfs-groups g0_cpu_share 0.4 0.6 'cgroup fairness: 1 thread gets about 1/2'
expect cfs-nogroup-groups g0_cpu_share 0.1 0.3 'thread fairness: 1 thread gets about 1/5'
expect ule-groups g0_cpu_share 0.1 0.3 'ULE has no groups: 1 thread gets about 1/5'
test "$(cat /sys/kernel/sched_ext/state)" = disabled
if [ "$failed" -ne 0 ]; then
	echo 'Model conformance FAILED' >&2
	exit 1
fi
echo 'Model conformance passed'
