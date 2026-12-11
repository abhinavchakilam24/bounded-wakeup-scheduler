#!/bin/bash
set -eu
usage='Usage: run-database.sh NEW_DIRECTORY [--compare-override | --modes "MODE ..."] [PROFILE ...]'
test "$#" -ge 1 || { echo "$usage" >&2; exit 2; }
out=$1
shift
modes=(linux fair-only bounded uncapped)
if [ "${1-}" = --compare-override ]; then
	modes+=(bounded-override)
	shift
elif [ "${1-}" = --modes ]; then
	# An explicit, possibly rotated policy order for repeated rounds.
	test "$#" -ge 2 || { echo "$usage" >&2; exit 2; }
	read -r -a modes <<< "$2"
	shift 2
	test "${#modes[@]}" -ge 1 || { echo "$usage" >&2; exit 2; }
	seen_modes=' '
	for mode in "${modes[@]}"; do
		case "$mode" in
			linux|fair-only|fair-wake|bounded|bounded-override|uncapped|floor|cfs|cfs-nogroup|ule) ;;
			*) printf 'Unknown policy: %s\n' "$mode" >&2; exit 2 ;;
		esac
		case "$seen_modes" in
			*" $mode "*) printf 'Duplicate policy: %s\n' "$mode" >&2; exit 2 ;;
		esac
		seen_modes="$seen_modes$mode "
	done
fi
if [ "$#" -eq 0 ]; then
	set -- paper-80 vm-small vm-medium vm-db-alone
fi
seen_profiles=' '
for profile in "$@"; do
	case "$profile" in
		paper-80|paper-128|vm-one|vm-small|vm-medium|vm-db-alone) ;;
		*) printf 'Unknown database profile: %s\n' "$profile" >&2; exit 2 ;;
	esac
	case "$seen_profiles" in
		*" $profile "*) printf 'Duplicate database profile: %s\n' "$profile" >&2; exit 2 ;;
	esac
	seen_profiles="$seen_profiles$profile "
done
mkdir "$out"
printf '%s\n' "${modes[@]}" > "$out/modes.txt"
. scripts/research-common.sh
test "$(cat "$sys/state")" = disabled
online_cpus=$(cat /sys/devices/system/cpu/online)
client_cpu=1
if [ "$online_cpus" = 0 ]; then client_cpu=0; fi
scratch=$(mktemp -d /var/tmp/bwb-mysql.XXXXXXXX)
socket=$scratch/mysql.sock
server=
fibo=
client=
timeline=
# max_connections stays 96 for every profile except paper-128, which needs 128 clients.
connections=96
cleanup()
{
	for pid in "$timeline" "$client" "$fibo" "$server"; do
		if [ -n "$pid" ]; then
			kill -TERM "$pid" 2>/dev/null || :
			wait "$pid" || :
		fi
	done
	cleanup_policy
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

# Run a command in its own cgroup, as the paper's applications are: group-fair policies
# then divide CPU 0 between MySQL, Sysbench and Fibonacci. The process keeps its PID.
scopes=0
scoped()
{
	exec systemd-run --scope --quiet --collect --unit="$1" -p CPUWeight=100 "${@:2}"
}

# on_workload_cpu inside a new scope.
scoped_on_cpu()
{
	if [ "$policy" = linux ]; then
		scoped "$1" build/enroll --cpu 0 --class normal -- "${@:2}"
	else
		scoped "$1" build/enroll --cpu 0 --ops "$ops" -- "${@:2}"
	fi
}

mysql_query()
{
	taskset -c "$client_cpu" mysql --no-defaults --protocol=SOCKET --socket="$socket" -uroot "$@"
}

wait_server()
{
	for attempt in $(seq 1 60); do
		kill -0 "$server"
		if mysql_query -Nse 'SELECT 1' >/dev/null 2>&1; then return; fi
		sleep .2
	done
	echo 'Private MySQL failed readiness' >&2
	return 1
}

start_server()
{
	scopes=$((scopes + 1))
	(scoped_on_cpu "bwb-db-$$-$scopes" setpriv --bounding-set=-sys_nice --no-new-privs /usr/sbin/mysqld --no-defaults --user=root \
		--datadir="$scratch/data" --socket="$socket" --pid-file="$scratch/mysql.pid" \
		--skip-networking --secure-file-priv=NULL --mysqlx=OFF --skip-log-bin --performance-schema=OFF \
		--innodb-buffer-pool-size=128M --innodb-redo-log-capacity=64M \
		--innodb-flush-log-at-trx-commit=1 --innodb-read-io-threads=2 \
		--innodb-write-io-threads=2 --innodb-purge-threads=1 --max-connections="$connections" \
		--thread-cache-size=0 --innodb-buffer-pool-dump-at-shutdown=OFF \
		--innodb-buffer-pool-load-at-startup=OFF) >> "$log.mysql" 2>&1 &
	server=$!
	wait_server
}

stop_server()
{
	kill -TERM "$server"
	wait "$server"
	server=
}

bench()
{
	set -- sysbench /usr/share/sysbench/oltp_read_write.lua \
		--db-driver=mysql --mysql-socket="$socket" --mysql-user=root \
		--mysql-db=bwbbench --tables=1 --table-size=10000 --rand-seed=42 "$@"
	# $BASHPID differs per call: the measured run calls bench from a subshell.
	if [ "$client_cpu" = 0 ]; then
		(scoped_on_cpu "bwb-client-$BASHPID-$RANDOM" "$@")
	else
		(scoped "bwb-client-$BASHPID-$RANDOM" taskset -c "$client_cpu" "$@")
	fi
}

snapshot()
{
	# MySQL connection threads can exit between enumeration and the procfs reads.
	expected=0
	if [ "$policy" != linux ]; then expected=7; fi
	leader_seen=0
	for thread in /proc/"$server"/task/*; do
		if ! mask=$(awk '$1 == "Cpus_allowed_list:" { print $2 }' "$thread/status" 2>/dev/null) ||
		   ! pol=$(awk '$1 == "policy" { print $3 }' "$thread/sched" 2>/dev/null) ||
		   ! nice=$(awk '{ sub(/^.*\) /, ""); print $17 }' "$thread/stat" 2>/dev/null); then
			if [ ! -d "$thread" ]; then continue; fi
			printf 'Could not inspect live MySQL thread %s\n' "${thread##*/}" >&2
			return 1
		fi
		printf '%s %s %s %s\n' "${thread##*/}" "$mask" "$pol" "$nice"
		if [ "$mask" != 0 ] || [ "$pol" != "$expected" ] || [ "$nice" != 0 ]; then
			printf 'Invalid placement or priority for %s: cpu=%s policy=%s nice=%s\n' \
				"$thread" "$mask" "$pol" "$nice" >&2
			return 1
		fi
		if [ "${thread##*/}" = "$server" ]; then leader_seen=1; fi
	done
	if [ "$leader_seen" -ne 1 ]; then
		echo 'MySQL leader missing from thread snapshot' >&2
		return 1
	fi
}

{
	/usr/sbin/mysqld --version
	sysbench --version
	sha256sum /usr/share/sysbench/oltp_read_write.lua /usr/share/sysbench/oltp_common.lua
	printf 'private_datadir=%s\n' "$scratch/data"
	printf 'online_cpus=%s\nclient_cpu=%s\n' "$online_cpus" "$client_cpu"
	free -m
} > "$out/manifest.log"
mkdir "$scratch/data"
/usr/sbin/mysqld --no-defaults --initialize-insecure --user=root \
	--datadir="$scratch/data" > "$out/initialize.log" 2>&1

for mode in "${modes[@]}"; do
	log=$out/fibo-alone-$mode
	start_policy "$mode" "$log.scheduler"
	(on_workload_cpu build/fibo 3) > "$log.csv"
	verify_policy
	stop_policy
	printf 'fibo-alone %s\n' "$mode" >> "$out/completed.log"
done

for profile in "$@"; do
	connections=96
	case "$profile" in
		vm-db-alone) threads=2; seconds=4; lead=0 ;;
		vm-one) threads=1; seconds=4; lead=1 ;;
		vm-small) threads=2; seconds=4; lead=1 ;;
		vm-medium) threads=8; seconds=4; lead=1 ;;
		paper-80) threads=80; seconds=6; lead=7 ;;
		# Paper §5.2: Sysbench alone with 128 threads; one CPU puts the client there too.
		paper-128) threads=128; seconds=6; lead=0; connections=160 ;;
	esac
	for mode in "${modes[@]}"; do
		log=$out/$profile-$mode
		# Fresh dataset outside the timed run. The socket is private and TCP is disabled.
		policy=linux
		start_server
		mysql_query -e 'DROP DATABASE IF EXISTS bwbbench; CREATE DATABASE bwbbench'
		bench --threads=1 prepare > "$log.prepare" 2>&1
		stop_server

		start_policy "$mode" "$log.scheduler"
		start_server
		bench --threads="$threads" --time=1 run > "$log.warmup" 2>&1
		snapshot > "$log.threads-before"
		if [ "$lead" -gt 0 ]; then
			(scoped_on_cpu "bwb-fibo-$$-$scopes" build/fibo "$((lead + seconds + 3))") > "$log.fibo.csv" &
			fibo=$!
			sleep "$lead"
		fi
		awk '{print "client_start_uptime_s=" $1}' /proc/uptime > "$log.window"
		clocks_before=$(build/clocks)
		(time -p bench --threads="$threads" --time="$seconds" --report-interval=1 run) > "$log.sysbench" 2> "$log.client-time" &
		client=$!
		# Cumulative per-thread runtime of the server (and fibo) for the paper's Figs. 1 and 3.
		if [ "$client_cpu" = 0 ]; then
			build/threadtime 250 "$server" $fibo > "$log.threadtime.csv" &
		else
			taskset -c "$client_cpu" build/threadtime 250 "$server" $fibo > "$log.threadtime.csv" &
		fi
		timeline=$!
		sleep 2
		snapshot > "$log.threads-during"
		verify_policy
		wait "$client"
		client=
		kill -TERM "$timeline"
		wait "$timeline" || :
		timeline=
		awk '{print "client_end_uptime_s=" $1}' /proc/uptime >> "$log.window"
		# A clock slewed by over 0.1% mismeasures the trial and fails the round (D15).
		echo "$clocks_before $(build/clocks)" | awk '{
			ppm = (($3 - $1) / ($4 - $2) - 1) * 1e6
			printf "clock_rate_ppm=%.1f\n", ppm
			exit !(ppm >= -1000 && ppm <= 1000)
		}' >> "$log.window"
		if [ -n "$fibo" ]; then
			wait "$fibo"
			fibo=
		fi
		verify_policy
		stop_server
		stop_policy
		printf '%s %s %s\n' "$profile" "$mode" "$threads" >> "$out/completed.log"
	done
done
