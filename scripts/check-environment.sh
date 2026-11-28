#!/bin/sh
# Run inside the intended guest. Read-only and requires no elevated privileges.
set -eu

case "${1-}" in
	-h|--help)
		echo "Usage: sh scripts/check-environment.sh"
		echo "Print the Linux ARM64 guest inventory and check sched_ext and BTF availability."
		exit 0 ;;
esac
if [ "$#" -ne 0 ]; then
	echo "Unexpected arguments. Use --help." >&2
	exit 2
fi

uname -a
if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != aarch64 ]; then
	echo "Run this inventory inside the ARM64 Linux guest." >&2
	exit 1
fi

cat /etc/os-release
for file in /sys/devices/system/cpu/online /sys/kernel/sched_ext/state \
	/sys/kernel/sched_ext/enable_seq; do
	printf '%s: ' "$file"
	cat "$file"
done
awk '/Cpus_allowed_list/' /proc/self/status
cat /proc/self/cgroup
test -r /sys/kernel/btf/vmlinux
clang --version
clang --print-targets | awk '/^[[:space:]]*bpf[[:space:]]/ { print; found=1 } END { exit !found }'
gcc --version
bpftool version
pkg-config --modversion libbpf
printf '%s\n' 'Inventory complete. Callback API and attach/detach require separate checks.'
