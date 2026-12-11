#!/bin/sh
# Repeat a frozen experiment in rotated policy order and gate the session on calibration.
#
#   sudo sh scripts/run-repeats.sh synthetic MATRIX.tsv ROUNDS NEW_DIR [GATE]
#   sudo sh scripts/run-repeats.sh database ROUNDS NEW_DIR [GATE] [--modes "M ..."] PROFILE...
#   sudo sh scripts/run-repeats.sh suite MATRIX.tsv ROUNDS NEW_DIR [GATE] --ns-per-step X
#
# GATE is [--reference-ns N] [--tolerance-pct P]. The session is valid when the
# 120000-step Fibonacci median before and after the rounds each lie within P percent
# (default 25) of the reference (default 39000 ns, frozen in docs/decisions.md D5).
# NEW_DIR/session.verdict records valid or invalid; aggregate refuses
# rounds from an invalid session unless told otherwise. Failed rows stay indexed.
set -eu
usage()
{
	sed -n '4,6p' "$0" | sed 's/^#   /Usage: /' >&2
	exit 2
}
test "$#" -ge 1 || usage
kind=$1
shift
case "$kind" in
	synthetic|suite) test "$#" -ge 3 || usage; matrix=$1; rounds=$2; out=$3; shift 3 ;;
	database) test "$#" -ge 2 || usage; matrix=; rounds=$1; out=$2; shift 2 ;;
	*) usage ;;
esac
case "$rounds" in
	''|*[!0-9]*) usage ;;
esac
test "$rounds" -ge 1 && test "$rounds" -le 64 || usage
reference=39000
tolerance=25
modes='linux fair-only fair-wake bounded-override bounded uncapped'
step=
while [ "$#" -gt 0 ]; do
	case "$1" in
		--reference-ns) test "$#" -ge 2 || usage; reference=$2; shift 2 ;;
		--tolerance-pct) test "$#" -ge 2 || usage; tolerance=$2; shift 2 ;;
		--modes) test "$kind" = database && test "$#" -ge 2 || usage; modes=$2; shift 2 ;;
		--ns-per-step) test "$kind" = suite && test "$#" -ge 2 || usage; step=$2; shift 2 ;;
		--*) usage ;;
		*) break ;;
	esac
done
if [ "$kind" = database ]; then
	test "$#" -ge 1 || usage
fi
if [ "$kind" = suite ]; then
	test -n "$step" && test "$#" -eq 0 || usage
fi

. scripts/research-common.sh
test "$(cat "$sys/state")" = disabled
mkdir "$out"
make check-environment check-policy scheduler models workloads build/check-trace \
	build/summarize-synthetic build/summarize-database build/summarize-calibration \
	> "$out/build.log" 2>&1
{
	date -u
	uname -a
	printf 'online_cpus=%s\n' "$(cat /sys/devices/system/cpu/online)"
	printf 'kind=%s rounds=%s tolerance_pct=%s reference_ns=%s\n' \
		"$kind" "$rounds" "$tolerance" "${reference:-session}"
	if [ "$kind" = database ]; then printf 'modes=%s profiles=%s\n' "$modes" "$*"; fi
	free -m
	sha256sum Makefile src/*.c include/*.h baselines/*/*.c baselines/*/*.h \
		workloads/*.c workloads/*.h scripts/*.sh analysis/*.c
} > "$out/session.manifest"
if [ -n "$matrix" ]; then cp "$matrix" "$out/matrix.tsv"; fi

taskset -c 0 build/fibo calibrate > "$out/calibration-before.csv"

# Rotate the rows of each workload group so every policy takes each position in turn.
rotate()
{
	awk -F '\t' -v round="$1" '
		NR == 1 { print; next }
		{
			# A workload is its scenario or preset plus every field that defines offered work.
			if (NF == 7)
				key = $2 "\t" $5 "\t" $6 "\t" $7
			else
				key = $2 "\t" (NF >= 13 ? $11 "\t" $12 "\t" $13 : "")
			if (!(key in size)) order[++groups] = key
			rows[key, size[key]++] = $0
		}
		END {
			for (g = 1; g <= groups; g++) {
				key = order[g]
				for (i = 0; i < size[key]; i++)
					print rows[key, (i + round - 1) % size[key]]
			}
		}
	' "$out/matrix.tsv"
}

status=0
round=1
while [ "$round" -le "$rounds" ]; do
	name=$(printf 'round-%02d' "$round")
	if [ "$kind" = synthetic ]; then
		# Only round directories start with "round-", so "$out"/round-* globs them alone.
		rotate "$round" > "$out/matrix-$name.tsv"
		sh scripts/run.sh "$out/matrix-$name.tsv" "$out/$name" > "$out/log-$name.txt" 2>&1 || status=1
	elif [ "$kind" = suite ]; then
		rotate "$round" > "$out/matrix-$name.tsv"
		# A new seed per round, shared by its policies: rounds sample the workload too.
		sh scripts/run-suite.sh "$out/matrix-$name.tsv" "$out/$name" --ns-per-step "$step" \
			--seed "$round" > "$out/log-$name.txt" 2>&1 || status=1
	else
		# Rotate the policy list by one position per round.
		order=$(printf '%s\n' $modes | awk -v round="$round" '
			{ m[NR - 1] = $0 } END { for (i = 0; i < NR; i++) printf "%s%s", (i ? " " : ""), m[(i + round - 1) % NR] }')
		if bash scripts/run-database.sh "$out/$name" --modes "$order" "$@" > "$out/log-$name.txt" 2>&1; then
			build/summarize-database "$out/$name" "$@" > "$out/$name/summary.csv" ||
				status=1
		else
			status=1
		fi
	fi
	printf '%s\texit=%s\n' "$name" "$status" >> "$out/rounds.log"
	round=$((round + 1))
done

taskset -c 0 build/fibo calibrate > "$out/calibration-after.csv"
verdict=valid
build/summarize-calibration --reference-ns "$reference" --tolerance-pct "$tolerance" \
	"$out/calibration-before.csv" "$out/calibration-after.csv" > "$out/calibration.csv" ||
	verdict=invalid
echo "$verdict" > "$out/session.verdict"
test "$(cat "$sys/state")" = disabled
find "$out" -type f ! -name raw-files.sha256 -print0 | sort -z | xargs -0 -r sha256sum > "$out/raw-files.sha256"
printf 'Session %s: %s rounds, rows %s, calibration %s\n' "$out" "$rounds" \
	"$([ "$status" = 0 ] && echo 'all valid' || echo 'with failures (see round run-index.tsv)')" "$verdict"
exit "$status"
