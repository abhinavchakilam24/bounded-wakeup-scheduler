#!/bin/bash
set -eu
cd "$(dirname "$0")"
exec >evidence/controller-cpu2.log 2>&1
online=/sys/devices/system/cpu/online
scx=/sys/kernel/sched_ext/state
trap 'rc=$?; printf "%s\n" "$rc" > evidence/controller-cpu2-exit-status' EXIT
test "$(cat evidence/exit-status)" = 0
test "$(cat "$online")" = 0-2
test "$(cat "$scx")" = disabled
# BWB inherits 0,2 and picks CPU 2. Sysbench explicitly pins itself to CPU 1.
taskset -c 0,2 bash scripts/run-database.sh evidence/database-controller-cpu2 vm-one vm-small paper-80
build/summarize-database evidence/database-controller-cpu2 vm-one vm-small paper-80 > evidence/database-controller-cpu2/summary.csv
for log in evidence/database-controller-cpu2/*.scheduler; do
    grep -q '^bwb attached .*controller_cpu=2 ' "$log"
done
test "$(cat "$online")" = 0-2
test "$(cat "$scx")" = disabled
! pgrep -x mysqld
{ printf 'online='; cat "$online"; printf 'sched_ext='; cat "$scx"; } > evidence/controller-cpu2-final
