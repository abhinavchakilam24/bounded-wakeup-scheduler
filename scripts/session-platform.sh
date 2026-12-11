#!/bin/sh
# Prepare the guest for a measurement session. Nothing here survives a reboot.
#
#   sudo sh scripts/session-platform.sh one|two
#
# "one" takes CPU 1 offline. Linux scales EEVDF's base slice by the CPU count only at
# boot (0.7 ms on one CPU, 1.4 ms on two), so the value a one-CPU boot would choose is
# written explicitly. Either way, services and timers that woke up during earlier
# sessions are stopped and masked until the next boot (decisions D15 and D16).
set -eu
case "${1-}" in
	one) online=0; slice=700000 ;;
	two) online=1; slice=1400000 ;;
	*) echo 'Usage: session-platform.sh one|two' >&2; exit 2 ;;
esac
test "$(cat /sys/kernel/sched_ext/state)" = disabled
units=$(systemctl list-units --type=timer --all --no-legend --plain | awk '{ print $1 }')
for unit in $units fwupd.service packagekit.service ModemManager.service multipathd.service \
	multipathd.socket udisks2.service unattended-upgrades.service cron.service \
	snapd.service snapd.socket; do
	systemctl mask --runtime --now "$unit" > /dev/null 2>&1 || :
done
chronyc makestep > /dev/null
echo "$online" > /sys/devices/system/cpu/cpu1/online
echo "$slice" > /sys/kernel/debug/sched/base_slice_ns
printf 'online=%s base_slice_ns=%s\n' "$(cat /sys/devices/system/cpu/online)" \
	"$(cat /sys/kernel/debug/sched/base_slice_ns)"
chronyc tracking | sed -n 4p
