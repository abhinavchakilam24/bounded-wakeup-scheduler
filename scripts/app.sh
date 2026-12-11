#!/bin/sh
# Run one application recipe (docs/workload-suite.md work5, work10, work12) and print the
# tool's own output for analysis/summarize-apps.c. scripts/run-suite.sh starts this script
# enrolled in the policy under test, so every process it starts, clients included, runs
# under that policy on CPU 0, as in the paper's single-core runs. Fixed-work tools repeat
# until the horizon and at least twice; analysis/summarize-apps.c drops the first, cold
# run. ab and schbench warm up for 1 s before their measured run (decision D14).
# cyclictest is not offered: it always calls sched_setscheduler(), which would move its
# thread out of the policy.
#
#   sh scripts/app.sh RECIPE HORIZON_NS
#   sh scripts/app.sh --list
set -eu
recipes='apache-ab schbench pingpong hackbench-pipe hackbench-socket make 7zip gzip'
if [ "$#" -eq 1 ] && [ "$1" = --list ]; then
	for recipe in $recipes; do echo "app-$recipe"; done
	exit 0
fi
test "$#" -eq 2 || { echo 'Usage: app.sh RECIPE HORIZON_NS | --list' >&2; exit 2; }
recipe=$1
seconds=$(($2 / 1000000000))
test "$seconds" -ge 1 || seconds=1
tools=${BWB_TOOLS:-/var/tmp/bwb-tools}
work=$(mktemp -d /var/tmp/bwb-app.XXXXXXXX)
server=
cleanup()
{
	if [ -n "$server" ]; then
		kill -TERM "$server" 2>/dev/null || :
		wait "$server" 2>/dev/null || :
	fi
	rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
echo "app recipe=$recipe seconds=$seconds"
end=$(($(date +%s) + seconds))
runs=0

# True while the horizon has not passed, or before the second run: the first run is cold
# and is discarded, so a trial needs at least one warm run.
more()
{
	runs=$((runs + 1))
	test "$runs" -le 2 || test "$(date +%s)" -lt "$end"
}

case "$recipe" in
apache-ab)
	# Paper §5.3: httpd with 100 threads and one ab client keeping 100 requests open.
	mkdir "$work/htdocs" "$work/run"
	head -c 1024 /dev/zero | tr '\0' a > "$work/htdocs/index.html"
	chmod -R a+rX "$work"
	cat > "$work/httpd.conf" <<-EOF
		ServerRoot "$work"
		Listen 127.0.0.1:18080
		LoadModule mpm_event_module /usr/lib/apache2/modules/mod_mpm_event.so
		LoadModule authz_core_module /usr/lib/apache2/modules/mod_authz_core.so
		ServerName localhost
		PidFile $work/run/httpd.pid
		ErrorLog $work/error.log
		DocumentRoot "$work/htdocs"
		StartServers 1
		ServerLimit 1
		ThreadLimit 100
		ThreadsPerChild 100
		MaxRequestWorkers 100
		MinSpareThreads 25
		MaxSpareThreads 100
		User www-data
		Group www-data
	EOF
	/usr/sbin/apache2 -f "$work/httpd.conf" -DFOREGROUND &
	server=$!
	for attempt in 1 2 3 4 5 6 7 8 9 10; do
		if ab -q -n 1 http://127.0.0.1:18080/index.html > /dev/null 2>&1; then break; fi
		sleep .3
	done
	# An unmeasured second warms the server's threads, caches and the policy's history.
	ab -q -t 1 -n 2000000 -c 100 http://127.0.0.1:18080/index.html > /dev/null 2>&1
	# ab allocates per-request statistics for -n; -t ends the run first.
	/usr/bin/time -v ab -t "$seconds" -n 2000000 -c 100 http://127.0.0.1:18080/index.html \
		> "$work/ab.out" 2> "$work/ab.time"
	cat "$work/ab.out" "$work/ab.time"
	;;
schbench)
	# -w resets the statistics after a 1 s warm-up within the same threads.
	"$tools/schbench/schbench" -m 1 -t 4 -w 1 -r "$((seconds + 1))" -i "$seconds" 2>&1
	;;
pingpong)
	# O1: seconds for 200,000 round trips, each two wakeups and two context switches.
	while more; do
		build/pingpong --round-trips 200000 |
			awk -F, 'NR == 2 { printf "elapsed_s=%.6f\n", $2 / 1e9 }'
	done
	;;
hackbench-pipe|hackbench-socket)
	set --
	if [ "$recipe" = hackbench-pipe ]; then set -- -p; fi
	while more; do hackbench "$@" -g 4 -f 10 -l 1000; done
	;;
make)
	# A fixed C build: this project's userspace programs, from a fresh copy each run.
	while more; do
		rm -rf "$work/tree"
		mkdir "$work/tree"
		cp -R Makefile src include workloads analysis tests "$work/tree"
		/usr/bin/time -f 'elapsed_s=%e' make -s -C "$work/tree" -j4 workloads 2>&1 | tail -1
	done
	;;
7zip)
	while more; do 7z b -mmt1 | grep '^Tot:'; done
	;;
gzip)
	# Deterministic, compressible input: the project's sources repeated.
	for i in $(seq 100); do cat src/*.c workloads/*.c analysis/*.c; done > "$work/input"
	ls -l "$work/input" | awk '{ print "input_bytes=" $5 }'
	while more; do
		/usr/bin/time -f 'elapsed_s=%e' gzip -6 -c "$work/input" 2>&1 > /dev/null
	done
	;;
*)
	echo "Unknown recipe: $recipe" >&2
	exit 2
	;;
esac
