#!/bin/bash
set -eu
cd "$(dirname "$0")"
exec >evidence/diagnostic.log 2>&1
online=/sys/devices/system/cpu/online
state=/sys/kernel/sched_ext/state
restore=0
finish() {
    rc=$?
    if [ "$restore" = 1 ]; then
        if ! printf '1\n' > /sys/devices/system/cpu/cpu1/online; then rc=1; fi
    fi
    { cat "$online" "$state"; pgrep -x mysqld || :; } > evidence/diagnostic-final
    printf '%s\n' "$rc" > evidence/diagnostic-status
}
trap finish EXIT
test "$(cat "$online")" = 0-1
test "$(cat "$state")" = disabled
printf '0\n' > /sys/devices/system/cpu/cpu1/online
restore=1
test "$(cat "$online")" = 0
awk 'BEGIN{FS=OFS="\t"} NR==1 {print;next} $1 ~ /^S6-over-(bounded|bounded-override)$/ {$10=1;print}' full.tsv > trace-overload.tsv
rc=0
sh scripts/run.sh trace-overload.tsv evidence/trace-overload || rc=1
for mode in bounded bounded-override; do
    awk -v id="S1-$mode" 'NR==1 || $1==id' full.tsv > "waits-$mode.tsv"
    sh scripts/trace-synthetic.sh "waits-$mode.tsv" "evidence/kernel-waits-$mode" || rc=1
done
test "$(cat "$online")" = 0
test "$(cat "$state")" = disabled
exit "$rc"
