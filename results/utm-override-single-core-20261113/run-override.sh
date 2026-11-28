#!/bin/bash
set -eu
cd "$(dirname "$0")"
mkdir evidence
exec >evidence/run.log 2>&1
online=/sys/devices/system/cpu/online
state=/sys/kernel/sched_ext/state
restore=0
finish() {
    rc=$?
    if [ "$restore" = 1 ]; then
        if ! printf '1\n' > /sys/devices/system/cpu/cpu1/online; then rc=1; fi
    fi
    { cat "$online" "$state"; pgrep -x mysqld || :; } > evidence/guest-final
    printf '%s\n' "$rc" > evidence/exit-status
}
trap finish EXIT
test "$(cat "$online")" = 0-1
test "$(cat "$state")" = disabled
printf '0\n' > /sys/devices/system/cpu/cpu1/online
restore=1
test "$(cat "$online")" = 0
test "$(getconf _NPROCESSORS_ONLN)" = 1
lscpu > evidence/guest-topology
make check-environment check-policy scheduler workloads build/summarize-database build/check-trace
awk 'BEGIN{FS=OFS="\t"} {print} NR>1 && $3=="bounded" {$1=$1 "-override"; $3="bounded-override"; print}' experiments/core.tsv > full.tsv
awk 'BEGIN{FS=OFS="\t"} NR==1 {print;next}
$1 ~ /^(S1-(linux|fair-only|bounded|bounded-override|uncapped)|S6-over-(linux|fair-only|bounded|bounded-override|uncapped|budget10|budget10-override|budget30|budget30-override))$/ { rows[++n]=$0 }
END {for (r=1;r<=3;r++) for(i=1;i<=n;i++) print "r" r "-" rows[(i+(r-1)*5-1)%n+1]}' full.tsv > repeats.tsv
awk 'BEGIN{FS=OFS="\t"} NR==1 {print;next} $1 ~ /^S1-(bounded|bounded-override)$/ {$10=1;print}' full.tsv > trace.tsv
status=0
sh scripts/run.sh full.tsv evidence/synthetic || status=1
sh scripts/run.sh repeats.tsv evidence/repeats || status=1
sh scripts/run.sh trace.tsv evidence/trace || status=1
test "$(cat "$online")" = 0
test "$(cat "$state")" = disabled
bash scripts/run-database.sh evidence/database --compare-override vm-one vm-small paper-80
build/summarize-database evidence/database --compare-override vm-one vm-small paper-80 > evidence/database/summary.csv
test "$(cat "$online")" = 0
test "$(cat "$state")" = disabled
exit "$status"
