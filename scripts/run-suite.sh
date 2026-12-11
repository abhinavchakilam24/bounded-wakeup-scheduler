#!/bin/sh
# Execute a workload matrix (docs/workload-suite.md) serially on CPU 0.
#
#   sudo sh scripts/run-suite.sh MATRIX.tsv NEW_RESULT_DIRECTORY [--ns-per-step X] [--seed N]
#
# --seed selects the random arrival and size traces, the same for every row of the matrix.
# Matrix columns, tab separated, "-" for none:
#   id  preset  policy  policy_args  workload_args  horizon_ns  corun
# A preset is a build/suite preset (work*) or an application recipe of scripts/app.sh
# (app-*, which takes no workload arguments). corun names a second workload started with
# the first in its own cgroup scope; its metrics are prefixed with corun_.
set -eu
usage()
{
	sed -n '4,4p' "$0" | sed 's/^#   /Usage: /' >&2
	exit 2
}
test "$#" -ge 2 || usage
matrix=$1
out=$2
shift 2
step=
seed=1
while [ "$#" -ge 2 ]; do
	case "$1" in
		--ns-per-step) step=$2 ;;
		--seed) seed=$2 ;;
		*) usage ;;
	esac
	shift 2
done
test "$#" -eq 0 || usage
tab=$(printf '\t')
. scripts/research-common.sh
test "$(cat "$sys/state")" = disabled
mkdir "$out"
cp "$matrix" "$out/matrix.tsv"
make check-environment scheduler models workloads build/summarize-suite build/summarize-apps \
	build/clocks \
	> "$out/build.log" 2>&1
{
	build/suite --list
	sh scripts/app.sh --list
} > "$out/presets.txt"
awk -F "$tab" -v presets="$out/presets.txt" '
function bad() { print "Invalid or duplicate matrix row " NR > "/dev/stderr"; exit 2 }
BEGIN { while ((getline p < presets) > 0) known[p] = 1 }
NR == 1 { if ($0 != "id\tpreset\tpolicy\tpolicy_args\tworkload_args\thorizon_ns\tcorun") bad(); next }
{
	if (NF != 7 || $1 !~ /^[A-Za-z0-9][A-Za-z0-9_-]*$/ || ids[$1]++ || !($2 in known) ||
	    $3 !~ /^(linux|fair-only|fair-wake|bounded|bounded-override|uncapped|floor|cfs|cfs-nogroup|ule)$/ ||
	    $6 !~ /^[1-9][0-9]*$/ || $6 + 0 < 100000000 || $6 + 0 > 120000000000 ||
	    $4 !~ /^(-|--[a-z-]+( [A-Za-z0-9.-]+)*)$/ || $5 !~ /^(-|--[a-z-]+( [A-Za-z0-9./-]+)*)$/ ||
	    $7 !~ /^(-|(work[0-9]+|app)-[a-z0-9-]+( --[a-z-]+ [A-Za-z0-9./-]+)*)$/ ||
	    ($2 ~ /^app-/ && $5 != "-") || ($7 ~ /^app-/ && $7 ~ / /)) bad()
	split($7, corun, " ")
	if ($7 != "-" && !(corun[1] in known)) bad()
}
' "$matrix"
{
	date -u
	uname -a
	printf 'online_cpus=%s ns_per_step=%s seed=%s\n' "$(cat /sys/devices/system/cpu/online)" "${step:--}" "$seed"
	printf 'eevdf_base_slice_ns=%s\n' "$(cat /sys/kernel/debug/sched/base_slice_ns)"
	# NTP state: a slewing clock invalidates trials (decision D15).
	chronyc tracking 2>/dev/null || echo 'chronyc unavailable'
	cat /proc/self/cgroup
	sha256sum "$out/matrix.tsv" Makefile src/*.c include/*.h baselines/*/*.c baselines/*/*.h \
		workloads/*.c workloads/*.h scripts/run-suite.sh scripts/research-common.sh \
		scripts/app.sh analysis/summarize-suite.c analysis/summarize-apps.c \
		/sys/kernel/btf/vmlinux build/bwb build/sched-model build/enroll build/suite
} > "$out/manifest.log"
printf 'id\tpreset\tpolicy\tstatus\tstage\tenable_seq\texit_code\n' > "$out/run-index.tsv"

# CPU 0's busy time so far in ns: CLOCK_MONOTONIC minus its exact idle time
# (idle_sleeptime plus iowait_sleeptime in /proc/timer_list), as build/suite measures its
# window (decision D13). The reader runs on CPU 0, in the fair class, so no idle period is
# in progress there and the counters are current.
cpu0_busy_ns()
{
	taskset -c 0 awk '/^now at / { now = $3 }
	     /^cpu: / { cpu = $2 }
	     cpu == 0 && /^ *\.(idle|iowait)_sleeptime/ { idle += $(NF - 1); n++ }
	     END {
		if (!now || n != 2 || idle > now) exit 1
		printf "%.0f\n", now - idle
	     }' /proc/timer_list
}

# One workload in its own cgroup scope, enrolled in the policy under test.
launch()
{
	unit=$1
	shift
	if [ "$policy" = linux ]; then
		set -- build/enroll --cpu 0 --class normal -- "$@"
	else
		set -- build/enroll --cpu 0 --ops "$ops" -- "$@"
	fi
	exec systemd-run --scope --quiet --collect --unit="$unit" -p CPUWeight=100 "$@"
}

# Start a suite preset or an application recipe in the background, under childtime so
# that the exact CPU time of every process it ran is recorded in BASE.time.
start_workload()
{
	unit=$1
	base=$2
	name=$3
	shift 3
	case "$name" in
	app-*)
		(launch "$unit" build/childtime "$base.time" -- \
			timeout "$limit" sh scripts/app.sh "${name#app-}" "$horizon") \
			> "$base.out" 2> "$base.stderr" &
		;;
	*)
		(launch "$unit" build/childtime "$base.time" -- \
			timeout "$limit" build/suite "$name" $suite_args "$@") \
			> "$base.csv" 2> "$base.stderr" &
		;;
	esac
}

# Every suite worker ran on CPU 0 alone, at nice 0, in the expected class (7 = SCHED_EXT),
# and an open loop released every generated arrival.
check_placement()
{
	awk -F, -v expected="$expected" '
		/^task,group,/ { active = 1; next }
		/^task,request,/ { active = 0 }
		active {
			if (NF != 17 || $8 < 1 || $9 != expected || $10 != 0 || $11 != 1 ||
			    $12 != 0 || tids[$8]++) exit 1
			if (!$17 && $15 != $16) exit 1
			count++
		}
		END { if (!count) exit 1 }
	' "$1"
}

# The same for every live thread of an application's scope; threads that exit while
# being read are skipped. Fields after the command name: 17 nice, 37 CPU, 39 policy.
check_scope()
{
	# One pass over all threads: on one CPU this check competes with the workload.
	sed 's|.*|/proc/&/stat /proc/&/status|' "/sys/fs/cgroup/system.slice/$1.scope/cgroup.threads" |
		xargs cat 2>/dev/null | awk -v expected="$expected" '
		/^[0-9]+ \(/ { tid = $1; sub(/^.*\) /, ""); nice = $17; cpu = $37; class = $39 }
		/^Cpus_allowed_list:/ {
			printf "%s nice=%s cpu=%s policy=%s allowed=%s\n", tid, nice, cpu, class, $2
			if (nice != 0 || cpu != 0 || class != expected || $2 != 0) bad = 1
			checked++
		}
		END { exit bad || !checked }' >> "$2"
}

summarize()
{
	case "$2" in
	app-*) build/summarize-apps "$1.out" ${3-} ;;
	*) build/summarize-suite "$1.csv" ${3-} ;;
	esac
}

# CPU seconds (user + system) that childtime recorded for one workload.
workload_cpu_s()
{
	awk -F= '$1 == "cpu_ns" { printf "%.9f\n", $2 / 1e9 }' "$1.time"
}

tail -n +2 "$out/matrix.tsv" | while IFS="$tab" read -r id preset policy policy_args workload_args horizon corun; do
	dir=$out/$id
	mkdir "$dir"
	printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$preset" "$policy" "$policy_args" \
		"$workload_args" "$horizon" "$corun" > "$dir/config.tsv"
	set +e
	(
		set -e
		stage=attach
		result=invalid
		apps=
		finish()
		{
			rc=$?
			for pid in $apps; do
				kill -TERM "$pid" 2>/dev/null || :
				wait "$pid" || :
			done
			cleanup_policy
			printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$preset" "$policy" "$result" \
				"$stage" "${epoch:--}" "$rc" >> "$out/run-index.tsv"
		}
		trap finish EXIT
		trap 'exit 1' HUP INT TERM
		set --
		if [ "$policy_args" != - ]; then set -- $policy_args; fi
		start_policy "$policy" "$dir/loader.log" "$@"
		verify_policy
		expected=7
		if [ "$policy" = linux ]; then expected=0; fi
		corun_name=${corun%% *}
		mixed=false
		case "$preset $corun_name" in *app-*) mixed=true ;; esac

		stage=workload
		result=failed
		suite_args="--horizon-ns $horizon --seed $seed --file /var/tmp/bwb-suite-odirect.dat"
		if [ -n "$step" ]; then suite_args="$suite_args --ns-per-step $step"; fi
		limit=$((horizon / 1000000000 + 60))
		busy_before=$(cpu0_busy_ns)
		clocks_before=$(build/clocks)
		start_workload "bwb-$$-$id-a" "$dir/workload" "$preset" \
			$(test "$workload_args" = - || echo "$workload_args")
		apps=$!
		if [ "$corun" != - ]; then
			start_workload "bwb-$$-$id-b" "$dir/corun" $corun
			apps="$apps $!"
		fi
		sleep 1
		stage=during
		result=invalid
		verify_policy
		case "$preset" in app-*) check_scope "bwb-$$-$id-a" "$dir/placement.log" ;; esac
		case "$corun_name" in app-*) check_scope "bwb-$$-$id-b" "$dir/placement.log" ;; esac
		stage=workload
		result=failed
		for pid in $apps; do
			wait "$pid"
		done
		apps=
		busy_after=$(cpu0_busy_ns)
		clocks_after=$(build/clocks)

		stage=verify
		result=invalid
		verify_policy
		case "$preset" in app-*) ;; *) check_placement "$dir/workload.csv" ;; esac
		case "$corun_name" in -|app-*) ;; *) check_placement "$dir/corun.csv" ;; esac
		stop_policy

		stage=summary
		# Not "loader": research-common.sh keeps the loader's PID under that name.
		loader_log=
		if [ "$policy" != linux ]; then loader_log=$dir/loader.log; fi
		summarize "$dir/workload" "$preset" $loader_log > "$dir/metrics.csv"
		if [ "$corun" != - ]; then
			summarize "$dir/corun" "$corun_name" | tail -n +2 | sed 's/^/corun_/' \
				>> "$dir/metrics.csv"
		fi
		if [ "$mixed" = true ]; then
			# Applications report no measured window: compare CPU 0's busy time over the
			# whole launch with the CPU time GNU time recorded for every process.
			cpu=$(workload_cpu_s "$dir/workload")
			if [ "$corun" != - ]; then cpu=$(awk -v a="$cpu" -v b="$(workload_cpu_s "$dir/corun")" \
				'BEGIN { print a + b }'); fi
			grep -v '^\(corun_\)\?\(foreign_cpu\|cpu_runtime\|cpu_busy\|workload_cpu\)_share,' "$dir/metrics.csv" \
				> "$dir/metrics.tmp"
			# Busy time is in CLOCK_MONOTONIC; CPU time follows the raw counter (D15).
			echo "$clocks_before $clocks_after" | awk -v busy="$((busy_after - busy_before))" \
				-v cpu="$cpu" '{
					wall = $4 - $2
					busy *= wall / ($3 - $1)
					printf "workload_cpu_share,%.6f\n", cpu * 1e9 / wall
					printf "foreign_cpu_share,%.6f\n", (busy - cpu * 1e9) / wall
				}' >> "$dir/metrics.tmp"
			mv "$dir/metrics.tmp" "$dir/metrics.csv"
		elif [ "$corun" != - ]; then
			# Each suite app sees the other as foreign; keep one corrected figure.
			awk -F, '{ v[$1] = $2; line[NR] = $0; key[NR] = $1 }
				END {
					for (i = 1; i <= NR; i++)
						if (key[i] == "foreign_cpu_share")
							printf "foreign_cpu_share,%.9g\n",
								v["foreign_cpu_share"] - v["corun_workload_cpu_share"]
						else if (key[i] != "corun_foreign_cpu_share" &&
							 key[i] != "corun_cpu_runtime_share" &&
							 key[i] != "corun_cpu_busy_share")
							print line[i]
				}' "$dir/metrics.csv" > "$dir/metrics.tmp"
			mv "$dir/metrics.tmp" "$dir/metrics.csv"
		fi
		# A trial during which NTP slewed CLOCK_MONOTONIC by more than 0.1% against the raw
		# counter measured every time in it wrongly (decision D15); keep it, invalid.
		ppm=$(echo "$clocks_before $clocks_after" |
			awk '{ printf "%.1f", (($3 - $1) / ($4 - $2) - 1) * 1e6 }')
		grep -v '^clock_rate_ppm,' "$dir/metrics.csv" > "$dir/metrics.tmp"
		echo "clock_rate_ppm,$ppm" >> "$dir/metrics.tmp"
		# The guest cannot see time the host takes from its vCPU. A fixed 120,000-step
		# computation after each trial records how fast CPU 0 is running.
		taskset -c 0 build/fibo calibrate | awk -F, '$1 == 120000 { print $4 }' | sort -n |
			awk '{ v[NR] = $1 } END { print "canary_ns," v[int((NR + 1) / 2)] }' \
			>> "$dir/metrics.tmp"
		mv "$dir/metrics.tmp" "$dir/metrics.csv"
		stage=clock
		result=invalid
		awk -v ppm="$ppm" 'BEGIN { exit !(ppm >= -1000 && ppm <= 1000) }'
		# Nor may anything outside the workload take over 4% of CPU 0 (decision D16).
		stage=foreign
		awk -F, '$1 == "foreign_cpu_share" { seen = 1; high = $2 > 0.04 }
			END { exit !seen || high }' "$dir/metrics.csv"
		stage=complete
		result=valid
	)
	set -e
done
find "$out" -mindepth 2 -type f -print0 | sort -z | xargs -0 -r sha256sum > "$out/raw-files.sha256"
test "$(cat "$sys/state")" = disabled
awk -F '\t' 'NR > 1 && $4 != "valid" { bad = 1 } END { exit bad }' "$out/run-index.tsv"
