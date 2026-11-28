#!/bin/sh
# Run inside the UTM guest with privileges to attach and enroll.
set -eu
if [ "$#" -ne 1 ]; then
	echo "Usage: sh scripts/run-pilot.sh NEW_RESULT_DIRECTORY" >&2
	exit 2
fi
out=$1
mkdir "$out"
sys=/sys/kernel/sched_ext
test "$(cat "$sys/state")" = disabled
make check-environment check-policy scheduler > "$out/environment.log" 2>&1
cc -std=c11 -O2 -Wall -Wextra -Werror -Wconversion workloads/bwb-pilot.c -o build/bwb-pilot
{
	sha256sum Makefile src/*.c include/*.h workloads/bwb-pilot.c scripts/run-pilot.sh
	cat /proc/self/cgroup
	cat /proc/self/autogroup
	taskset -pc "$$"
} > "$out/manifest.log"

loader=
cleanup()
{
	if [ -n "$loader" ]; then
		kill -TERM "$loader" 2>/dev/null || :
		wait "$loader" || :
	fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

run()
{
	mode=$1
	log=$out/$round-$mode
	before=$(cat "$sys/enable_seq")
	test "$(cat "$sys/state")" = disabled
	if [ "$mode" = linux ]; then
		timeout 8 taskset -c 0 build/bwb-pilot > "$log.csv" 2>"$log.stderr"
		test "$(cat "$sys/enable_seq")" = "$before"
	else
		shift
		build/bwb --cpu 0 --mode "$mode" "$@" > "$log.scheduler" 2>&1 &
		loader=$!
		for attempt in 1 2 3 4 5 6 7 8 9 10; do
			kill -0 "$loader"
			if [ "$(cat "$sys/state")" = enabled ]; then break; fi
			sleep .1
		done
		test "$(cat "$sys/root/ops")" = bwb
		active=$(cat "$sys/enable_seq")
		test "$active" -gt "$before"
		timeout 8 build/enroll --cpu 0 -- build/bwb-pilot > "$log.csv" 2>"$log.stderr"
		test "$(cat "$sys/root/ops")" = bwb
		test "$(cat "$sys/enable_seq")" = "$active"
		kill -TERM "$loader"
		wait "$loader"
		loader=
	fi
	test "$(cat "$sys/state")" = disabled
	printf '%s %s %s\n' "$round" "$mode" "$(cat "$sys/enable_seq")" >> "$out/completed.log"
}

for round in 1 2 3 4; do
	case "$round" in
		1) order='linux fair-only bounded uncapped';;
		2) order='fair-only uncapped linux bounded';;
		3) order='bounded linux uncapped fair-only';;
		4) order='uncapped bounded fair-only linux';;
	esac
	for mode in $order; do
		if [ "$mode" = bounded ]; then
			run bounded --period-ns 100000000 --budget-ns 20000000 --grant-floor-ns 1000000
		else
			run "$mode"
		fi
	done
done
