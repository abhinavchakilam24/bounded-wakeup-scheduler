#!/bin/sh
# Execute a frozen synthetic matrix serially in the two-CPU guest.
set -eu
if [ "${1-}" = --help ] && [ "$#" -eq 1 ]; then
	echo 'Usage: sh scripts/run.sh MATRIX.tsv [NEW_RESULT_DIRECTORY]'
	echo 'Run synthetic trials serially in the ARM64 guest. Times in the TSV are nanoseconds.'
	exit 0
fi
if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
	echo 'Usage: sh scripts/run.sh MATRIX.tsv [NEW_RESULT_DIRECTORY]' >&2
	exit 2
fi
matrix=$1
tab=$(printf '\t')
header=$(printf 'id\tscenario\tpolicy\tworkers\tslice_ns\tperiod_ns\tbudget_ns\tgrant_floor_ns\tphase_ns\ttrace')
# The extended header adds the measured horizon and interactive interval/work overrides.
extended=$(printf '%s\thorizon_ns\tinterval_ns\tsteps' "$header")
awk -F "$tab" -v header="$header" -v extended="$extended" '
function bad() { print "Invalid or duplicate matrix row " NR > "/dev/stderr"; failed=1; exit 2 }
function ns(x) { return x ~ /^(0|[1-9][0-9]*)$/ && length(x) <= 10 && x+0 <= 1000000000 }
function big(x) { return x ~ /^(0|[1-9][0-9]*)$/ && length(x) <= 12 && x+0 <= 120000000000 }
NR==1 { if ($0 == header) columns=10; else if ($0 == extended) columns=13; else bad(); next }
{
	if (NF!=columns ||
	    (columns==13 && (!big($11) || ($11!=0 && $11+0 < 100000000) || !ns($12) || !ns($13))) || $1 !~ /^[A-Za-z0-9][A-Za-z0-9_-]*$/ || ids[$1]++ ||
	    $2 !~ /^S[0-6](-[A-Za-z0-9]+)?$/ ||
	    $3 !~ /^(linux|fair-only|fair-wake|bounded|bounded-override|uncapped|floor|cfs|cfs-nogroup|ule)$/ ||
	    !ns($4) || $4<1 || $4>17 || !ns($5) || !ns($6) || !ns($7) || !ns($8) ||
	    ($9!="-" && (!ns($9) || $9+0 >= $6+0)) || $10 !~ /^[01]$/) bad()
	# The native kernel and the baseline ports choose their own slices and have no BWB trace.
	native = $3 ~ /^(linux|floor|cfs|cfs-nogroup|ule)$/
	if ((native && ($5!=0 || $10!=0)) || (!native && $5==0)) bad()
	if ($3=="bounded" || $3=="bounded-override") {
		if ($7==0 || $7+0 >= $6+0 || $8==0 || $8+0 > $7+0 || $8+0 > $5+0) bad()
	} else if ($7!=0 || $8!=0 || ($9=="-" && $6!=0)) bad()
}
END { if (failed || NR<2) exit 2 }
' "$matrix"
out=${2:-results/matrix-$(date -u +%Y%m%dT%H%M%SZ)}
mkdir "$out"
cp "$matrix" "$out/matrix.tsv"
. scripts/research-common.sh
test "$(cat "$sys/state")" = disabled
make check-environment check-policy scheduler models workloads build/check-trace build/summarize-synthetic > "$out/build.log" 2>&1
{
	date -u
	cat /proc/self/cgroup /proc/self/autogroup
	sha256sum "$out/matrix.tsv" Makefile src/*.c include/*.h baselines/*/*.c baselines/*/*.h \
		workloads/*.c workloads/*.h \
		scripts/run.sh scripts/research-common.sh analysis/check-trace.c analysis/summarize-synthetic.c \
		"/sys/kernel/btf/vmlinux" build/bwb.bpf.o build/bwb build/sched-model build/enroll build/synthetic
} > "$out/manifest.log"
printf 'id\tscenario\tpolicy\tstatus\tstage\tenable_seq\texit_code\n' > "$out/run-index.tsv"

{
	IFS= read -r ignored
	failed=0
	while IFS="$tab" read -r id scenario mode workers slice period budget floor phase trace horizon interval steps || [ -n "$id" ]; do
		dir=$out/$id
		mkdir "$dir"
		horizon=${horizon:-0}
		interval=${interval:-0}
		steps=${steps:-0}
		printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
			"$id" "$scenario" "$mode" "$workers" "$slice" "$period" "$budget" "$floor" "$phase" "$trace" \
			"$horizon" "$interval" "$steps" > "$dir/config.tsv"

		set +e
		(
			set -e
			stage=attach
			result=invalid
			work=
			finish()
			{
				rc=$?
				if [ -n "$work" ]; then
					kill -TERM "$work" 2>/dev/null || :
					wait "$work" || :
				fi
				cleanup_policy
				printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
					"$id" "$scenario" "$mode" "$result" "$stage" "${epoch:--}" "$rc" >> "$out/run-index.tsv"
			}
			trap finish EXIT
			trap 'exit 1' HUP INT TERM
			set --
			if [ "$slice" != 0 ]; then set -- --slice-ns "$slice"; fi
			if { [ "$mode" = bounded ] || [ "$mode" = bounded-override ]; }; then
				set -- "$@" --period-ns "$period" --budget-ns "$budget" --grant-floor-ns "$floor"
			fi
			if [ "$trace" = 1 ]; then set -- "$@" --trace "$dir/policy.bin"; fi
			start_policy "$mode" "$dir/loader.log" "$@"
			verify_policy
			{
				printf 'before_workload_seq=%s\n' "$epoch"
				cat "$sys/state"
			} > "$dir/lifecycle.log"

			stage=release
			set -- "$scenario"
			if [ "$phase" != - ]; then
				anchor=0
				if { [ "$mode" = bounded ] || [ "$mode" = bounded-override ]; }; then
					anchor=$(sed -n 's/^bwb attached .* epoch_ns=\([0-9][0-9]*\)$/\1/p' "$dir/loader.log")
					test -n "$anchor" && test "$anchor" -gt 0
				fi
				set -- "$@" "$anchor" "$period" "$phase"
			fi

			# Zero keeps the preset 1.5 s horizon; allow ten seconds of setup and drain.
			limit=12
			if [ "$horizon" != 0 ]; then
				set -- "$@" --horizon-ns "$horizon"
				limit=$(( horizon / 1000000000 + 11 ))
			fi
			if [ "$interval" != 0 ]; then set -- "$@" --interval-ns "$interval"; fi
			if [ "$steps" != 0 ]; then set -- "$@" --steps "$steps"; fi

			stage=workload
			result=failed
			(on_workload_cpu timeout --kill-after=2 "$limit" build/synthetic "$@") > "$dir/workload.csv" 2> "$dir/workload.stderr" &
			work=$!
			sleep .2
			if kill -0 "$work" 2>/dev/null; then
				stage=during
				result=invalid
				verify_policy
				printf 'during_workload_seq=%s\n' "$epoch" >> "$dir/lifecycle.log"
			fi
			stage=workload
			result=failed
			worker_status=0
			wait "$work" || worker_status=$?
			work=
			if [ "$worker_status" -ne 0 ]; then exit "$worker_status"; fi

			stage=verify
			result=invalid
			grep -q '^during_workload_seq=' "$dir/lifecycle.log"
			verify_policy
			printf 'after_workload_seq=%s\n' "$epoch" >> "$dir/lifecycle.log"
			if [ "$phase" != - ]; then
				read -r _ start_field _ anchor_field period_field phase_field < "$dir/workload.csv"
				test "$anchor_field" = "epoch_ns=$anchor"
				test "$period_field" = "period_ns=$period"
				test "$phase_field" = "phase_ns=$phase"
				test "$(( (${start_field#start_ns=} - anchor) % period ))" -eq "$phase"
			fi
			expected=7
			if [ "$mode" = linux ]; then expected=0; fi
			awk -F, -v expected="$expected" -v workers="$workers" '
				/^task,kind,/ { active=1; next }
				/^task,request,/ { active=0; next }
				active {
					if (NF!=11 || $7<1 || $8!=expected || $9!=0 || $10!=1 ||
					    $11!=0 || tids[$7]++ || slots[$1]++) exit 1
					count++
				}
				END { if (count!=workers) exit 1 }
			' "$dir/workload.csv"
			stop_policy
			printf 'after_detach=%s\n' "$(cat "$sys/state")" >> "$dir/lifecycle.log"
			if [ "$trace" = 1 ]; then
				stage=trace
				build/check-trace "$dir/policy.bin" > "$dir/trace.check"
			fi
			stage=summary
			build/summarize-synthetic "$dir/workload.csv" > "$dir/summary.csv"
			stage=complete
			result=valid
		)
		rc=$?
		set -e
		if [ "$rc" -ne 0 ]; then failed=1; fi
	done
	find "$out" -mindepth 2 -type f -print0 | sort -z | xargs -0 -r sha256sum > "$out/raw-files.sha256"
	exit "$failed"
} < "$out/matrix.tsv"
