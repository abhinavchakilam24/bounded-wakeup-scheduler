#!/bin/sh
# Capture an independent kernel timeline for one synthetic matrix row.
set -eu
usage='Usage: sh scripts/trace-synthetic.sh SINGLE_ROW_MATRIX.tsv NEW_RESULT_DIRECTORY'
if [ "${1-}" = --help ] && [ "$#" -eq 1 ]; then
	echo "$usage"
	exit 0
fi
test "$#" -eq 2 || { echo "$usage" >&2; exit 2; }
id=$(awk -F '\t' 'NR==2 { print $1 } END { if (NR!=2) exit 1 }' "$1")
case "$id" in
	''|*[!A-Za-z0-9_-]*) echo 'Invalid trial ID' >&2; exit 2 ;;
esac
out=$2
mkdir "$out"
perf version > "$out/perf-version"
perf record --clockid mono -a -m 256 -o "$out/perf.data" \
	-e sched:sched_switch -e sched:sched_wakeup -e sched:sched_wakeup_new \
	-- sh scripts/run.sh "$1" "$out/trial" > "$out/record.log" 2>&1
awk -F '\t' 'NR==2 && $4=="valid" { valid=1 } END { exit !valid }' "$out/trial/run-index.tsv"

perf script -i "$out/perf.data" --ns --show-lost-events > "$out/events.log" 2> "$out/script.log"
if grep -q 'PERF_RECORD_LOST' "$out/events.log"; then
	echo 'Incomplete kernel timeline. Perf reported lost records.' >&2
	exit 1
fi

csv=$out/trial/$id/workload.csv
tids=$(awk -F, '
	/^task,kind,/ { active=1; next }
	/^task,request,/ { active=0; next }
	active { printf "%s%s", sep, $7; sep="," }
' "$csv")
test -n "$tids"
read -r _ start_field horizon_field _ < "$csv"
start=${start_field#start_ns=}
end=$((start + ${horizon_field#horizon_ns=}))
start_time=$(printf '%d.%09d' "$((start / 1000000000))" "$((start % 1000000000))")
end_time=$(printf '%d.%09d' "$((end / 1000000000))" "$((end % 1000000000))")
printf 'tids=%s\nmonotonic_start=%s\nmonotonic_end=%s\n' "$tids" "$start_time" "$end_time" > "$out/window.log"
perf sched timehist -i "$out/perf.data" --tid "$tids" --time "$start_time,$end_time" \
	--state --wakeups --with-summary > "$out/timehist.log" 2> "$out/timehist.stderr"
awk -v tids="$tids" '
	BEGIN { count=split(tids, expected, ",") }
	{
		for (i=1; i<=count; i++) {
			label="synthetic[" expected[i]
			if (index($0, label "/") || index($0, label "]"))
				seen[i]=1
		}
	}
	END {
		for (i=1; i<=count; i++)
			if (!seen[i]) exit 1
	}
' "$out/timehist.log"
