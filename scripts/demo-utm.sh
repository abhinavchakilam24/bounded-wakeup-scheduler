#!/bin/sh
# Run in the guest after make scheduler workloads build/check-trace build/summarize-synthetic.
set -eu
test "$#" -eq 1 || { echo 'Usage: sh scripts/demo-utm.sh NEW_RESULT_DIRECTORY' >&2; exit 2; }
out=$1
mkdir "$out"
. scripts/research-common.sh
fibo=
work=
cleanup()
{
	for pid in "$fibo" "$work"; do
		if [ -n "$pid" ]; then
			kill -TERM "$pid" 2>/dev/null || :
			wait "$pid" || :
		fi
	done
	cleanup_policy
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

printf 'BWB live workload demonstration | Ubuntu ARM64 on UTM\n'
uname -r
printf '\n1. Attach bounded BWB to CPU 0\n'
printf 'Maximum slice 4 ms. Shared boost budget 20 ms per 100 ms.\n'
before=$(cat "$sys/enable_seq")
start_policy bounded "$out/loader.log" --slice-ns 4000000 --period-ns 100000000 \
	--budget-ns 20000000 --grant-floor-ns 1000000 --trace "$out/policy.bin"

printf '\n2. Launch real workloads through the enrollment tool\n'
printf '$ build/enroll --cpu 0 -- build/fibo 6\n'
(on_workload_cpu build/fibo 6) > "$out/fibo.csv" 2> "$out/fibo.stderr" &
fibo=$!
printf '$ build/enroll --cpu 0 -- build/synthetic S1\n'
(on_workload_cpu build/synthetic S1) > "$out/s1.csv" 2> "$out/s1.stderr" &
work=$!
sleep .4
verify_policy
printf '\n3. Inspect the live workloads from the guest kernel\n'
printf 'sched_ext state=%s ops=%s enable_seq=%s (before=%s)\n' \
	"$(cat "$sys/state")" "$(cat "$sys/root/ops")" "$epoch" "$before"
for pid in "$fibo" "$work"; do
	kill -0 "$pid"
	name=$(cat "/proc/$pid/comm")
	mask=$(awk '$1 == "Cpus_allowed_list:" {print $2}' "/proc/$pid/status")
	class=$(awk '$1 == "policy" {print $3}' "/proc/$pid/sched")
	test "$mask" = 0 && test "$class" = 7
	printf 'PID %s  %-12s CPU=%s  policy=%s (SCHED_EXT)\n' "$pid" "$name" "$mask" "$class"
done
first=$(awk '{ print $1 }' "/proc/$fibo/schedstat")
sleep .2
second=$(awk '{ print $1 }' "/proc/$fibo/schedstat")
test "$second" -gt "$first"
verify_policy
printf 'Fibonacci CPU service increased from %s to %s ns.\n' "$first" "$second"
printf 'Both commands are live. BWB is still attached.\n'
touch "$out/live.ready"

wait "$work"
work=
wait "$fibo"
fibo=
verify_policy
stop_policy
build/check-trace "$out/policy.bin" > "$out/trace.check"
build/summarize-synthetic "$out/s1.csv" > "$out/s1.summary"
awk -F, 'NR==2 { if ($5 != 150 || $6+$7 != 150) exit 1; found=1 } END { if (!found) exit 1 }' "$out/s1.summary"
grep -Eq '^PASS .*grants=[1-9]' "$out/trace.check"

printf '\n4. Verify completion, accounting and detach\n'
awk -F, 'NR==2 { printf "S1 requests=%s on_time=%s late=%s dropped=%s pending=%s\n", $5,$6,$7,$8,$9 }' "$out/s1.summary"
tail -1 "$out/fibo.csv" | awk -F, '{ printf "Fibonacci completed %s chunks and received %s ns of CPU service.\n", $3,$2 }'
awk '/^PASS/ { printf "Trace replay %s | %s %s %s %s\n", $1,$2,$4,$10,$11 }' "$out/trace.check"
printf 'sched_ext state=%s enable_seq=%s\n' "$(cat "$sys/state")" "$(cat "$sys/enable_seq")"
touch "$out/done.ready"
