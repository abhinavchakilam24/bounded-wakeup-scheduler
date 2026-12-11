#!/bin/bash
# The final experiment session (decision D16), on one CPU and then on two.
#
#   sudo bash scripts/run-final.sh NEW_DIRECTORY [ROUNDS] [one|two]
#
# ROUNDS defaults to 5. Naming a platform runs only that one. A failed trial is recorded
# and the session continues; figures are drawn even when some rows are invalid.
set -u
test "$#" -ge 1 && test "$#" -le 3 || { sed -n '4p' "$0" | sed 's/^#   /Usage: /' >&2; exit 2; }
out=$1
rounds=${2:-5}
platforms=${3:-one two}
matrix=${MATRIX:-experiments/final.tsv}
modes='linux cfs ule fair-only fair-wake bounded bounded-override uncapped'
mkdir "$out" || exit 1
out=$(cd "$out" && pwd)
for platform in $platforms; do
	dir=$out/$platform
	mkdir "$dir"
	sh scripts/session-platform.sh "$platform" > "$dir/platform.log" 2>&1 || exit 1
	echo "$(date '+%F %T') $platform: workload suite, $rounds rounds" | tee -a "$out/progress.log"
	sh scripts/run-repeats.sh suite "$matrix" "$rounds" "$dir/suite" --ns-per-step 0.34 \
		> "$dir/suite.log" 2>&1
	echo "$(date '+%F %T') $platform: suite exit $?, database" | tee -a "$out/progress.log"
	bash scripts/run-repeats.sh database "$rounds" "$dir/database" --modes "$modes" \
		paper-80 paper-128 > "$dir/database.log" 2>&1
	echo "$(date '+%F %T') $platform: database exit $?, analysis" | tee -a "$out/progress.log"
	build/aggregate --metrics --reference linux --reference fair-only --reference cfs \
		--reference ule "$dir/suite-agg" "$dir"/suite/round-* 2>> "$dir/suite.log"
	build/aggregate --database --reference linux --reference fair-only --reference cfs \
		--reference ule "$dir/database-agg" $(dirname "$dir"/database/round-*/summary.csv) \
		2>> "$dir/database.log"
	mkdir "$dir/figures"
	gnuplot -e "summary='$dir/suite-agg/summary.csv'; db='$dir/database-agg/summary.csv'; outdir='$dir/figures'" \
		analysis/plot-final.gp 2> "$dir/figures/gnuplot.log"
done
sh scripts/session-platform.sh two >> "$out/progress.log" 2>&1
echo "$(date '+%F %T') done" | tee -a "$out/progress.log"
