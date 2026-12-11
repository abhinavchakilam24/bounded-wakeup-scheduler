#!/bin/sh
# Run on the two-CPU guest, with permission to attach sched_ext.
set -eu
test "$#" -eq 1 && test -n "$1" || {
	echo 'Usage: make check-scheduler RESULT_DIR=NEW_DIRECTORY' >&2
	exit 2
}
out=$1
mkdir "$out"
. scripts/research-common.sh
trap cleanup_policy EXIT
trap 'exit 1' HUP INT TERM
test "$(cat "$sys/state")" = disabled
make check-environment check-policy > "$out/environment.log" 2>&1
sha256sum Makefile src/*.c include/*.h tests/*.c analysis/check-trace.c \
	scripts/check-scheduler.sh scripts/check-fair.sh scripts/check-boost-timing.sh scripts/research-common.sh > "$out/sources.sha256"
taskset -c 0 build/exercise-scheduler clock > "$out/clock.log"
if build/enroll --cpu 0 -- true > "$out/inactive-enrollment.log" 2>&1; then
	echo 'Enrollment incorrectly accepted without BWB' >&2
	exit 1
fi

for mode in fair-only fair-wake bounded bounded-override uncapped debt; do
	set -- --mode "$mode"
	case "$mode" in
		bounded|bounded-override)
			set -- --mode "$mode" --period-ns 100000000 --budget-ns 20000000 --grant-floor-ns 1000000 ;;
		debt) set -- --mode bounded --period-ns 10000000 --budget-ns 1 --grant-floor-ns 1 ;;
	esac
	timeout 15 sh scripts/check-fair.sh 0 "$@" --trace "$out/$mode.bin" > "$out/$mode.smoke" 2>&1
	build/check-trace "$out/$mode.bin" > "$out/$mode.check"
done
grep -Eq 'debt_refills=[1-9][0-9]* lowest_credit_ns=-[1-9]' "$out/debt.check"
grep -Eq 'changed=[1-9]' "$out/uncapped.check"
# fair-wake may request preemption but must never change the fair choice or spend credit.
grep -Eq ' changed=0 .* boost_ns=0 grants=0 ' "$out/fair-wake.check"
grep -Eq ' changed=0 .* boost_ns=0 grants=0 ' "$out/fair-only.check"
grep -Eq ' wake_preemptions=0$' "$out/fair-only.check"

# Check the unchanged workload and budget against the 10% grant target.
timeout 15 sh scripts/check-boost-timing.sh "$out"
grep -Eq 'interrupted=[1-9]' "$out/interruption.check"
grep -Eq 'over_10pct=0 deadline_kicks=[1-9]' "$out/interruption.check"

head -c 100 "$out/fair-only.bin" > "$out/truncated.bin"
if build/check-trace "$out/truncated.bin" > "$out/truncated.check" 2>&1; then
	echo 'Checker accepted a truncated trace' >&2
	exit 1
fi
sha256sum "$out/fair-only.bin" > "$out/original.sha256"
if build/bwb --cpu 0 --trace "$out/fair-only.bin" > "$out/existing-trace.log" 2>&1; then
	echo 'Loader accepted an existing trace path' >&2
	exit 1
fi
sha256sum -c "$out/original.sha256" > "$out/no-overwrite.log"

# A task outside BWB's scope must abort the scheduler: on another CPU when one is
# online, otherwise at nice 1 on CPU 0 (the one-vCPU platform has no other CPU).
start_policy fair-only "$out/wrong-affinity.scheduler"
if grep -q '1' /sys/devices/system/cpu/online; then
	timeout 5 build/enroll --cpu 1 -- true > "$out/wrong-affinity.log" 2>&1 || :
else
	timeout 5 build/exercise-scheduler nice-ext > "$out/wrong-affinity.log" 2>&1 || :
fi
for attempt in 1 2 3 4 5 6 7 8 9 10; do
	if ! kill -0 "$loader" 2>/dev/null; then break; fi
	sleep .2
done
if kill -0 "$loader" 2>/dev/null; then
	echo 'Wrong CPU enrollment did not invalidate the scheduler' >&2
	exit 1
fi
if wait "$loader"; then
	echo 'Wrong CPU enrollment did not produce a failed exit status' >&2
	exit 1
fi
loader=
test "$(cat "$sys/state")" = disabled
grep -q 'outside BWB scope' "$out/wrong-affinity.scheduler"

start_policy fair-only "$out/killed-loader.scheduler"
timeout 6 build/enroll --cpu 0 -- sh -ec '
	echo "enrolled workload started"
	exec build/fibo 2
' > "$out/killed-loader.workload" &
survivor=$!
for attempt in 1 2 3 4 5 6 7 8 9 10; do
	if grep -q '^enrolled workload started$' "$out/killed-loader.workload"; then break; fi
	sleep .1
done
grep -q '^enrolled workload started$' "$out/killed-loader.workload"
kill -0 "$survivor"
kill -KILL "$loader"
wait "$loader" || :
loader=
for attempt in 1 2 3 4 5 6 7 8 9 10; do
	if [ "$(cat "$sys/state")" = disabled ]; then break; fi
	sleep .1
done
test "$(cat "$sys/state")" = disabled
wait "$survivor"
grep -q '^wall_ns,cumulative_cpu_ns,cumulative_chunks$' "$out/killed-loader.workload"
cat "$sys/state" "$sys/enable_seq" > "$out/final-state.log"
echo 'Scheduler validation passed'
