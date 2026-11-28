#!/bin/bash
set -eu
cd "$(dirname "$0")"
exec >evidence/client-cpu0.log 2>&1
trap 'rc=$?; printf "%s\n" "$rc" > evidence/client-cpu0-exit-status' EXIT
test "$(cat /sys/devices/system/cpu/online)" = 0-2
test "$(cat /sys/kernel/sched_ext/state)" = disabled
sed 's/^client_cpu=1$/client_cpu=0/' scripts/run-database.sh > evidence/run-database-client-cpu0.sh
bash evidence/run-database-client-cpu0.sh evidence/database-client-cpu0 vm-one vm-small paper-80
build/summarize-database evidence/database-client-cpu0 vm-one vm-small paper-80 > evidence/database-client-cpu0/summary.csv
grep -qx 'client_cpu=0' evidence/database-client-cpu0/manifest.log
grep -qx 'online_cpus=0-2' evidence/database-client-cpu0/manifest.log
test "$(cat /sys/kernel/sched_ext/state)" = disabled
! pgrep -x mysqld
