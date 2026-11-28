#!/bin/sh
# Source from a research runner started at the project root.
sys=/sys/kernel/sched_ext
loader=
epoch=

start_policy()
{
	policy=$1
	policy_log=$2
	shift 2
	test "$(cat "$sys/state")" = disabled || return 1
	epoch=$(cat "$sys/enable_seq") || return 1
	case "$policy" in
		linux) return ;;
		bounded|bounded-override)
			if [ "$#" -eq 0 ]; then
				set -- --period-ns 100000000 --budget-ns 20000000 --grant-floor-ns 1000000
			fi
			;;
	esac
	build/bwb --cpu 0 --mode "$policy" "$@" > "$policy_log" 2>&1 &
	loader=$!
	for attempt in 1 2 3 4 5 6 7 8 9 10; do
		kill -0 "$loader" || return 1
		if [ "$(cat "$sys/state")" = enabled ] &&
		   grep -q '^bwb attached ' "$policy_log"; then
			break
		fi
		sleep .1
	done
	grep -q '^bwb attached ' "$policy_log" || return 1
	test "$(cat "$sys/root/ops")" = bwb || return 1
	active=$(cat "$sys/enable_seq") || return 1
	test "$active" -gt "$epoch" || return 1
	epoch=$active
}

on_workload_cpu()
{
	if [ "$policy" = linux ]; then
		exec taskset -c 0 "$@"
	else
		exec build/enroll --cpu 0 -- "$@"
	fi
}

verify_policy()
{
	test "$(cat "$sys/enable_seq")" = "$epoch" || return 1
	if [ "$policy" = linux ]; then
		test "$(cat "$sys/state")" = disabled
	else
		test "$(cat "$sys/state")" = enabled &&
			test "$(cat "$sys/root/ops")" = bwb
	fi
}

stop_policy()
{
	if [ -n "$loader" ]; then
		kill -TERM "$loader" || return 1
		wait "$loader" || return 1
		loader=
	fi
	test "$(cat "$sys/state")" = disabled
}

cleanup_policy()
{
	if [ -n "$loader" ]; then
		kill -TERM "$loader" 2>/dev/null || :
		wait "$loader" || :
	fi
}
