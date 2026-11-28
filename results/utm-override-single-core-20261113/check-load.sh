#!/bin/bash
set -eu
cd "$(dirname "$0")"
exec >evidence/load.log 2>&1
online=/sys/devices/system/cpu/online
state=/sys/kernel/sched_ext/state
restore=0
finish() {
    rc=$?
    if [ "$restore" = 1 ]; then
        if ! printf '1\n' > /sys/devices/system/cpu/cpu1/online; then rc=1; fi
    fi
    { cat "$online" "$state"; pgrep -x mysqld || :; } > evidence/load-final
    printf '%s\n' "$rc" > evidence/load-status
}
trap finish EXIT
test "$(cat "$online")" = 0-1
test "$(cat "$state")" = disabled
printf '0\n' > /sys/devices/system/cpu/cpu1/online
restore=1
test "$(cat "$online")" = 0
taskset -c 0 build/fibo calibrate > evidence/fibo-calibration.csv
awk 'BEGIN{FS=OFS="\t"} NR==1 {print;next}
$1 ~ /^S6-over-(linux|fair-only|bounded|bounded-override|uncapped)$/ {
    sub("S6-over", "S6-low", $1); $2="S6-low"; rows[++n]=$0
}
END {for(r=1;r<=3;r++) for(i=1;i<=n;i++) print "r" r "-" rows[(i+(r-1)*2-1)%n+1]}' full.tsv > lower-load.tsv
sh scripts/run.sh lower-load.tsv evidence/lower-load
taskset -c 0 build/fibo calibrate > evidence/fibo-calibration-after.csv
test "$(cat "$online")" = 0
test "$(cat "$state")" = disabled
