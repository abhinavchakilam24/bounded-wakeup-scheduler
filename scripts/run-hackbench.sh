#!/bin/sh
set -eu
test "$#" -eq 1 || { echo 'Usage: run-hackbench.sh NEW_DIRECTORY' >&2; exit 2; }
out=$1
mkdir "$out"
. scripts/research-common.sh
fibo=
cleanup()
{
	if [ -n "$fibo" ]; then
		kill -TERM "$fibo" 2>/dev/null || :
		wait "$fibo" || :
	fi
	cleanup_policy
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
command -v hackbench > "$out/tool"
dpkg-query -W rt-tests >> "$out/tool"
for transport in pipe socket; do
	for load in alone colocated; do
		for mode in linux fair-only bounded uncapped; do
			log=$out/$transport-$load-$mode
			start_policy "$mode" "$log.scheduler"
			if [ "$load" = colocated ]; then
				(on_workload_cpu build/fibo 3) > "$log.fibo.csv" &
				fibo=$!
				sleep .2
			fi
			set --
			if [ "$transport" = pipe ]; then set -- -p; fi
			(on_workload_cpu timeout 10 hackbench -g 1 -f 4 -l 2000 "$@") > "$log.hackbench" 2>&1
			if [ -n "$fibo" ]; then
				wait "$fibo"
				fibo=
			fi
			verify_policy
			stop_policy
			printf '%s %s %s\n' "$transport" "$load" "$mode" >> "$out/completed.log"
		done
	done
done
