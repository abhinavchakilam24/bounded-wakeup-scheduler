#!/bin/sh
set -eu
test "$#" -ge 1 || { echo 'Usage: run-synthetic.sh NEW_DIRECTORY [SCENARIO ...]' >&2; exit 2; }
out=$1
shift
if [ "$#" -eq 0 ]; then
	set -- S0-one S0-two S0-four S0-eight S0-sleeper S1 S2-four S2-sixteen \
		S3-cluster S3-stagger S3-offset S4-short S4-long S5 S6-low S6-high S6-over
fi
mkdir "$out"
. scripts/research-common.sh
trap cleanup_policy EXIT
trap 'exit 1' HUP INT TERM
test "$(cat "$sys/state")" = disabled
make check-environment check-policy scheduler workloads > "$out/build.log" 2>&1
sha256sum Makefile workloads/*.c workloads/*.h src/*.c include/*.h scripts/research-common.sh scripts/run-synthetic.sh > "$out/sources.sha256"
taskset -c 0 build/fibo calibrate > "$out/calibration.csv"

n=0
for scenario do
	case "$scenario" in
		''|*[!A-Za-z0-9-]*) echo "Invalid scenario: $scenario" >&2; exit 2 ;;
	esac
	case "$((n % 4))" in
		0) order='linux fair-only bounded uncapped' ;;
		1) order='fair-only uncapped linux bounded' ;;
		2) order='bounded linux uncapped fair-only' ;;
		3) order='uncapped bounded fair-only linux' ;;
	esac
	n=$((n + 1))
	for mode in $order; do
		log=$out/$scenario-$mode
		printf '%s %s\n' "$scenario" "$mode" > "$log.status"
		start_policy "$mode" "$log.scheduler"
		(on_workload_cpu build/synthetic "$scenario") > "$log.csv" 2> "$log.stderr" &
		work=$!
		# A timeout around the entire runner provides a second bound.
		status=0
		wait "$work" || status=$?
		printf 'worker_exit=%s enable_seq=%s\n' "$status" "$epoch" >> "$log.status"
		test "$status" -eq 0
		verify_policy
		stop_policy
		printf '%s %s %s\n' "$scenario" "$mode" "$epoch" >> "$out/completed.log"
	done
done
