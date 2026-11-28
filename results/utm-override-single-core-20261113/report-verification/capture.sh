#!/bin/bash
set -eu
cd /var/tmp/bwb-override.IkC9Vxxi/report-callback
test "$(cat status)" = 0
previous=$(fgconsole)
test "$previous" -ne 8
trap 'chvt "$previous"' EXIT
test "$(cat /sys/class/graphics/fb0/virtual_size)" = 1280,800
test "$(cat /sys/class/graphics/fb0/bits_per_pixel)" = 32
test "$(cat /sys/class/graphics/fb0/stride)" = 5120
chvt 8
{ printf '\033[2J\033[H'; cat proof.txt; } > /dev/tty8
sleep 1
dd if=/dev/fb0 of=console.bgra bs=4096000 count=1 status=none
test "$(wc -c <console.bgra)" = 4096000
