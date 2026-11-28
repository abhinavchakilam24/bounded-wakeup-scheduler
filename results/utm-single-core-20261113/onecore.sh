#!/bin/bash
set -eu
cd "$(dirname "$0")"
mkdir evidence
exec >evidence/run.log 2>&1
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
    { printf 'online='; cat "$online"; printf 'sched_ext='; cat "$scx"; } > evidence/guest-final
    printf '%s\n' "$rc" > evidence/exit-status
}
trap finish EXIT
test "$(cat "$scx")" = disabled
test "$(cat "$online")" = 0-1
printf '0\n' > "$cpu_online"
restore_cpu=1
test "$(cat "$online")" = 0
test "$(getconf _NPROCESSORS_ONLN)" = 1
{ uname -a; lscpu; cat /proc/self/cgroup /proc/self/autogroup; } > evidence/guest-topology
make check-environment check-policy scheduler workloads build/summarize-database
sh scripts/run.sh experiments/core.tsv evidence/synthetic
test "$(cat "$online")" = 0
test "$(cat "$scx")" = disabled
bash scripts/run-database.sh evidence/database vm-one vm-small paper-80
build/summarize-database evidence/database vm-one vm-small paper-80 > evidence/database/summary.csv
test "$(cat "$online")" = 0
test "$(cat "$scx")" = disabled
