#!/bin/sh
# Self-check every workload-suite preset under the native scheduler before comparing
# policies (docs/workload-suite.md §7). A failure invalidates the workload, not a policy.
#
#   sudo sh scripts/check-suite.sh NEW_RESULT_DIRECTORY NS_PER_STEP
set -eu
test "$#" -eq 2 || { echo 'Usage: check-suite.sh NEW_RESULT_DIRECTORY NS_PER_STEP' >&2; exit 2; }
out=$1
step=$2
mkdir "$out"
make workloads > "$out/build.log" 2>&1
{
	printf 'id\tpreset\tpolicy\tpolicy_args\tworkload_args\thorizon_ns\tcorun\n'
	build/suite --list | while read -r preset; do
		args=-
		corun=-
		case "$preset" in
			work4-rpc) args='--dist bimodal --load-pct 70' ;;
			work9-app) corun='work9-app --count 4' ;;
		esac
		printf '%s\t%s\tlinux\t-\t%s\t2000000000\t%s\n' "$preset" "$preset" "$args" "$corun"
	done
} > "$out/matrix.tsv"
# run-suite.sh fails unless every row is valid: placement, class, and no lost arrival.
sh scripts/run-suite.sh "$out/matrix.tsv" "$out/run" --ns-per-step "$step"

require()
{
	grep -q "^$2," "$out/run/$1/metrics.csv" || {
		echo "Missing $2 for $1" >&2
		exit 1
	}
}
require work1-hogs g0_jain_100ms_mean
require work2-timer g0_wait_ms_p99
require work3-think g1_cpu_share
require work4-rpc g0_class0_slowdown_p99
require work5-pair g0_response_ms_p99
require work6-mutex counter_lock_hold_ns
require work6-chain g0_wait_ms_p999
require work6-barrier counter_spin_ns
require work6-yieldlock counter_yields
require work6-pipe g0_response_ms_p50
require work7-cycle g0_response_ms_p50
require work8-churn counter_threads
require work9-app corun_g0_cpu_share
require work10-forkstorm counter_forks
require work11-audio g0_deadline_miss_ratio
require work11-frame g0_deadline_miss_ratio
require work13-odirect g0_response_ms_p99
echo 'Suite self-checks passed'
