#!/bin/sh
# Source from a research runner started at the project root.
sys=/sys/kernel/sched_ext
loader=
epoch=
ops=

# Policy registry: the ops name each label attaches. "linux" is the native kernel
# scheduler (EEVDF on Linux 7.0) with no sched_ext program attached.
policy_ops()
{
	case "$1" in
		linux) echo - ;;
		fair-only|fair-wake|bounded|bounded-override|uncapped) echo bwb ;;
		floor) echo floor ;;
		cfs|cfs-nogroup) echo cfs ;;
		ule) echo ule ;;
		*) return 1 ;;
	esac
}

# Attach a policy. Attaching initialises every task in the system; a rare transient
# failure of that step (ops.init_task() returning -ENOMEM from task storage, seen once in
# about 1,500 attaches) aborts the attach before any workload runs, so it is retried up
# to twice. The failed attempt's log is kept as LOG.attach-N.
start_policy()
{
	for try in 1 2 3; do
		start_policy_once "$@" && return 0
		grep -q 'ops.init_task() failed' "$2" 2>/dev/null || return 1
		if [ -n "$loader" ]; then
			wait "$loader" || :
			loader=
		fi
		mv "$2" "$2.attach-$try"
		for wait_try in 1 2 3 4 5 6 7 8 9 10; do
			[ "$(cat "$sys/state")" = disabled ] && break
			sleep .1
		done
	done
	return 1
}

start_policy_once()
{
	policy=$1
	policy_log=$2
	shift 2
	ops=$(policy_ops "$policy") || return 1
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
	case "$policy" in
		cfs) set -- --policy cfs --group cgroup "$@" ;;
		cfs-nogroup) set -- --policy cfs --group none "$@" ;;
		floor|ule) set -- --policy "$policy" "$@" ;;
		*) set -- --mode "$policy" "$@" ;;
	esac
	if [ "$ops" = bwb ]; then
		build/bwb --cpu 0 "$@" > "$policy_log" 2>&1 &
	else
		build/sched-model --cpu 0 "$@" > "$policy_log" 2>&1 &
	fi
	loader=$!
	for attempt in 1 2 3 4 5 6 7 8 9 10; do
		kill -0 "$loader" || return 1
		if [ "$(cat "$sys/state")" = enabled ] &&
		   grep -q '^\(bwb\|model\) attached ' "$policy_log"; then
			break
		fi
		sleep .1
	done
	grep -q '^\(bwb\|model\) attached ' "$policy_log" || return 1
	test "$(cat "$sys/root/ops")" = "$ops" || return 1
	active=$(cat "$sys/enable_seq") || return 1
	test "$active" -gt "$epoch" || return 1
	epoch=$active
}

on_workload_cpu()
{
	if [ "$policy" = linux ]; then
		exec build/enroll --cpu 0 --class normal -- "$@"
	else
		exec build/enroll --cpu 0 --ops "$ops" -- "$@"
	fi
}

verify_policy()
{
	test "$(cat "$sys/enable_seq")" = "$epoch" || return 1
	if [ "$policy" = linux ]; then
		test "$(cat "$sys/state")" = disabled
	else
		test "$(cat "$sys/state")" = enabled &&
			test "$(cat "$sys/root/ops")" = "$ops"
	fi
}

# True while any thread is in SCHED_EXT (policy 7, stat field 41).
ext_threads_present()
{
	cat /proc/[0-9]*/task/[0-9]*/stat 2>/dev/null |
		awk '{ sub(/^.*\) /, ""); if ($39 == 7) { found = 1; exit } } END { exit !found }'
}

# A parent's wait() returns before its exiting child's final schedule(). Detaching
# then leaves that child queued while sched_ext aborts, so the kernel refuses the
# policy's dispatch move and runs the child itself (decision D11). Wait up to 5 s
# for every enrolled thread to leave, then one more interval for final switches.
drain_policy()
{
	tries=0
	while ext_threads_present; do
		tries=$((tries + 1))
		if [ "$tries" -gt 100 ]; then
			echo 'Enrolled threads outlived the workload' >&2
			return 1
		fi
		sleep 0.05
	done
	sleep 0.05
}

stop_policy()
{
	if [ -n "$loader" ]; then
		drain_policy || return 1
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
