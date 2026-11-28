#!/bin/bash
set -eu
cd "$(dirname "$0")"
mkdir evidence
exec >evidence/run.log 2>&1
online=/sys/devices/system/cpu/online
scx=/sys/kernel/sched_ext/state
finish()
{
    rc=$?
    { printf 'online='; cat "$online"; printf 'sched_ext='; cat "$scx"; if pgrep -x mysqld; then rc=1; fi; } > evidence/guest-final
    printf '%s\n' "$rc" > evidence/exit-status
}
trap finish EXIT
test "$(cat "$online")" = 0-2
test "$(getconf _NPROCESSORS_ONLN)" = 3
test "$(cat "$scx")" = disabled
{ date; uname -a; lscpu; grep Cpus_allowed_list /proc/self/status; cat /proc/self/cgroup /proc/self/autogroup; } > evidence/guest-topology
make check-environment check-policy scheduler workloads build/summarize-database
phase_failed=0
sh scripts/run.sh experiments/core.tsv evidence/synthetic || phase_failed=1
test "$(cat "$scx")" = disabled
awk 'NR==1 || $1=="S1-bounded" { if ($1=="S1-bounded") sub(/0$/, "1"); print }' experiments/core.tsv > trace-matrix.tsv
sh scripts/run.sh trace-matrix.tsv evidence/trace || phase_failed=1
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
sh scripts/run.sh repeat-matrix.tsv evidence/synthetic-repeat || phase_failed=1
test "$(cat "$online")" = 0-2
test "$(cat "$scx")" = disabled
for round in 1 2; do
    result=evidence/database-r$round
    bash scripts/run-database.sh "$result" vm-one vm-small paper-80
    build/summarize-database "$result" vm-one vm-small paper-80 > "$result/summary.csv"
    test "$(cat "$online")" = 0-2
    test "$(cat "$scx")" = disabled
done
exit "$phase_failed"
