#!/bin/sh
# Finite smoke test. Run inside the intended Linux guest after building.
set -eu

if [ "$#" -lt 1 ]; then
	echo "Usage: sh scripts/check-fair.sh CPU [LOADER OPTIONS]" >&2
	exit 2
fi
cpu=$1
shift
sys=/sys/kernel/sched_ext
if [ "$(cat "$sys/state")" != disabled ]; then
	echo 'Expected sched_ext to be disabled before the smoke test.' >&2
	exit 1
fi
before=$(cat "$sys/enable_seq")
log=$(mktemp)
loader=
cleanup()
{
	if [ -n "$loader" ]; then
		kill -TERM "$loader" 2>/dev/null || :
		wait "$loader" || :
	fi
	cat "$log"
	rm -f "$log"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

build/bwb --cpu "$cpu" "$@" > "$log" 2>&1 &
loader=$!
for attempt in 1 2 3 4 5; do
	kill -0 "$loader"
	if [ "$(cat "$sys/state")" = enabled ]; then
		break
	fi
	sleep 1
done
test "$(cat "$sys/state")" = enabled
test "$(cat "$sys/root/ops")" = bwb
during=$(cat "$sys/enable_seq")
test "$during" -gt "$before"

# Both commands perform finite CPU work and block once before running again.
worker()
{
	timeout 8 build/enroll --cpu "$cpu" -- sh -ec '
		work() {
			awk "BEGIN {
				for (i = 0; i < 3000000; i++) n += i % 17
				print n
				exit (n != 23999965)
			}"
		}
		work
		sleep .05
		work
	'
}
worker &
first=$!
worker &
second=$!
status=0
wait "$first" || status=1
wait "$second" || status=1
test "$status" -eq 0
sleep 1
test "$(cat "$sys/root/ops")" = bwb
test "$(cat "$sys/enable_seq")" = "$during"
awk '/^running=[1-9][0-9]* fair_service_ns=[1-9]/ { found=1 } END { exit !found }' "$log"
if grep -Eq '^bwb attached mode=(fair-only|fair-wake) ' "$log"; then
	if grep -Eq 'boost_service_ns=[1-9]|boost_episodes=[1-9]' "$log"; then
		echo 'A fair-selection mode unexpectedly reported a boost.' >&2
		exit 1
	fi
elif ! grep -q '^bwb attached mode=bounded-override ' "$log"; then
	# Override boosts only when the pick changes, which this small workload may not cause.
	grep -Eq 'boost_service_ns=[1-9][0-9]* boost_episodes=[1-9]' "$log"
fi

kill -TERM "$loader"
wait "$loader"
loader=
test "$(cat "$sys/state")" = disabled
printf 'Scheduler smoke passed. enable_seq before=%s attached=%s after=%s\n' \
	"$before" "$during" "$(cat "$sys/enable_seq")"
