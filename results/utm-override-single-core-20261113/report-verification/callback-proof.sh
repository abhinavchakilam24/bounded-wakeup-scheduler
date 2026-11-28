#!/bin/bash
set -eu
cd /var/tmp/bwb-override.IkC9Vxxi
mkdir report-callback
exec >report-callback/proof.txt 2>&1
online=/sys/devices/system/cpu/online
state=/sys/kernel/sched_ext/state
cpu1=/sys/devices/system/cpu/cpu1/online
restore=0
finish() {
    rc=$?
    if [ "$restore" = 1 ]; then
        if ! printf '1\n' > "$cpu1"; then rc=1; fi
    fi
    printf 'Guest CPUs restored: %s\n' "$(cat "$online")"
    printf '%s\n' "$rc" >report-callback/status
}
trap finish EXIT
test "$(cat "$online")" = 0-1
test "$(cat "$state")" = disabled
printf '0\n' > "$cpu1"
restore=1
test "$(cat "$online")" = 0
awk 'NR==1 || $1=="S1-bounded-override"' trace.tsv >report-callback/matrix.tsv
sh scripts/run.sh report-callback/matrix.tsv report-callback/run
result=report-callback/run/S1-bounded-override
test "$(cat "$state")" = disabled
printf 'UTM Linux guest: %s\n' "$(uname -r)"
printf 'Online CPU during trial: %s\n' "$(cat "$online")"
awk 'NR==1 {print "BWB " $3 ", " $4 ", " $9}
/^running=/ {callbacks=$1}
END {sub(/^running=/,"",callbacks); if(callbacks+0<1) exit 1; print "bwb_running callbacks sampled: " callbacks}' "$result/loader.log"
awk -F, 'NR==2 {printf "S1 requests: %s total, %s on time, %s dropped\n",$5,$6,$8}' "$result/summary.csv"
awk '{print "Trace replay: " $1 ", " $4 ", " $5 ", " $10; if($1!="PASS") exit 1}' "$result/trace.check"
printf 'sched_ext after trial: %s\n' "$(cat "$state")"
