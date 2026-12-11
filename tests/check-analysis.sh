#!/bin/sh
# Recompute frozen analysis outputs from checked-in inputs. Runs on any host.
set -eu
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fixture=tests/fixtures/analysis

build/aggregate "$work/aggregate" "$fixture"/round-0[1-3] 2> "$work/aggregate.log"
diff -u "$fixture/expected-summary.csv" "$work/aggregate/summary.csv"
diff -u "$fixture/expected-paired.csv" "$work/aggregate/paired.csv"

# An invalid session must be refused unless explicitly included.
mkdir "$work/invalid"
cp -R "$fixture/round-01" "$work/invalid/"
echo invalid > "$work/invalid/session.verdict"
if build/aggregate "$work/refused" "$work/invalid/round-01" 2> /dev/null; then
	echo 'aggregate accepted a round from an invalid session' >&2
	exit 1
fi

# Kernel wake-to-run summaries saved with the three-vCPU rerun.
evidence=results/utm-three-core-20261113/evidence
if [ -d "$evidence" ]; then
	build/wake-latency "$evidence/kernel-waits-linux" "$evidence/kernel-waits-fair-only" \
		"$evidence/kernel-waits-bounded" | cut -d, -f2- > "$work/wake.csv"
	diff -u "$fixture/expected-wake.csv" "$work/wake.csv"
fi

# Suite rounds carry free-form metrics.csv files from scripts/run-suite.sh.
suite=tests/fixtures/suite
build/aggregate --metrics --reference linux "$work/suite" "$suite"/round-0[1-3] 2> "$work/suite.log"
diff -u "$suite/expected-summary.csv" "$work/suite/summary.csv"
diff -u "$suite/expected-paired.csv" "$work/suite/paired.csv"
if build/aggregate --metrics --database "$work/mixed" "$suite"/round-01 2> /dev/null; then
	echo 'aggregate accepted two input modes at once' >&2
	exit 1
fi
gzip -dc "$suite/work6-mutex-workload.csv.gz" > "$work/work6-mutex-workload.csv"
build/summarize-suite "$work/work6-mutex-workload.csv" > "$work/work6-mutex-metrics.csv"
diff -u "$suite/expected-work6-mutex-metrics.csv" "$work/work6-mutex-metrics.csv"

# Calibration gate: the progress-report session drifted far from the 39 us reference.
status=0
build/summarize-calibration --reference-ns 39000 --tolerance-pct 25 \
	"$fixture/calibration-drifted.csv" > "$work/calibration.csv" || status=$?
test "$status" -eq 3
echo 'Analysis checks passed'
