#!/bin/sh
# Use the same interruption fixture for both stock tick and deadline-timer traces.
set -eu
test "$#" -eq 1 || test "$#" -eq 2 || {
	echo 'Usage: check-boost-timing.sh RESULT_DIRECTORY [SLICE_NS]' >&2
	exit 2
}
out=$1
slice=${2:-4000000}
mkdir -p "$out"
for evidence in "$out"/interruption.* "$out/interruptor.log"; do
	if [ -e "$evidence" ]; then
		echo "Refusing to overwrite $evidence" >&2
		exit 1
	fi
done
. scripts/research-common.sh
trap cleanup_policy EXIT
trap 'exit 1' HUP INT TERM
test "$(cat "$sys/state")" = disabled
before=$(cat "$sys/enable_seq")
build/bwb --cpu 0 --mode bounded --slice-ns "$slice" \
	--period-ns 100000000 --budget-ns 20000000 --grant-floor-ns 1000000 \
	--trace "$out/interruption.bin" > "$out/interruption.scheduler" 2>&1 &
loader=$!
for attempt in 1 2 3 4 5 6 7 8 9 10; do
	kill -0 "$loader"
	if [ "$(cat "$sys/state")" = enabled ]; then break; fi
	sleep .1
done
test "$(cat "$sys/root/ops")" = bwb
policy=bounded
ops=bwb
epoch=$(cat "$sys/enable_seq")
test "$epoch" -gt "$before"
timeout 8 build/enroll --cpu 0 -- build/fibo 2 > "$out/interruption.fibo" &
background=$!
timeout 8 build/enroll --cpu 0 -- build/exercise-scheduler > "$out/interruption.workload" &
interactive=$!
sleep .05
# The normal Linux class can interrupt sched_ext on CPU 0 in partial mode.
taskset -c 0 awk 'BEGIN { for (i = 0; i < 5000000; i++) x += i % 17; print x }' > "$out/interruptor.log"
wait "$interactive"
wait "$background"
verify_policy
stop_policy
build/check-trace --grants "$out/interruption.bin" > "$out/interruption.check"
