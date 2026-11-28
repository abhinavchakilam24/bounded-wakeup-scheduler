#!/bin/bash
set -eu
cd "$(dirname "$0")"
exec >evidence/kernel-waits.log 2>&1
trap 'rc=$?; printf "%s\n" "$rc" > evidence/kernel-waits-exit-status' EXIT
test "$(cat evidence/controller-cpu2-exit-status)" = 0
test "$(cat /sys/devices/system/cpu/online)" = 0-2
for mode in linux fair-only bounded; do
    awk -v id="S1-$mode" 'NR==1 || $1==id' experiments/core.tsv > "waits-$mode.tsv"
    sh scripts/trace-synthetic.sh "waits-$mode.tsv" "evidence/kernel-waits-$mode"
done
test "$(cat /sys/kernel/sched_ext/state)" = disabled
