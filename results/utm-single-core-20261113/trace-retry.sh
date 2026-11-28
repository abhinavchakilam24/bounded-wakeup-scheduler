#!/bin/bash
set -eu
cd "$(dirname "$0")"
exec >evidence/trace-run.log 2>&1
cpu_online=/sys/devices/system/cpu/cpu1/online
online=/sys/devices/system/cpu/online
scx=/sys/kernel/sched_ext/state
restore_cpu=0
finish()
{
    rc=$?
    if [ "$restore_cpu" = 1 ]; then
        if ! printf '1\n' > "$cpu_online"; then rc=1; fi
    fi
    { printf 'online='; cat "$online"; printf 'sched_ext='; cat "$scx"; } > evidence/trace-guest-final
    printf '%s\n' "$rc" > evidence/trace-exit-status
}
trap finish EXIT
test "$(cat evidence/database-retry-exit-status)" = 0
test "$(cat "$scx")" = disabled
test "$(cat "$online")" = 0-1
printf '0\n' > "$cpu_online"
restore_cpu=1
test "$(cat "$online")" = 0
awk 'NR==1 || $1=="S3-cluster-early" || $1=="S1-bounded" { if ($1=="S1-bounded") sub(/0$/, "1"); print }' experiments/core.tsv > trace-matrix.tsv
cp src/bwb.bpf.c src/bwb.c evidence/
sh scripts/run.sh trace-matrix.tsv evidence/trace-rerun
test "$(cat "$online")" = 0
test "$(cat "$scx")" = disabled
awk 'NR==1 { print; next }
     $1 ~ /^(S1-(linux|fair-only|bounded|uncapped)|S6-over-(linux|fair-only|bounded|uncapped|budget10|budget30))$/ {
         rows[++n]=$0
     }
     END {
         for (round=1; round<=3; round++)
             for (i=1; i<=n; i++)
                 print "r" round "-" rows[(i + (round-1)*3 - 1) % n + 1]
     }' experiments/core.tsv > repeat-matrix.tsv
sh scripts/run.sh repeat-matrix.tsv evidence/synthetic-repeat
test "$(cat "$online")" = 0
test "$(cat "$scx")" = disabled
