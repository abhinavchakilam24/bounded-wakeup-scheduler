#!/bin/sh
# Run the final experiments from the Mac: start the UTM guest, copy this tree into it, run
# scripts/run-final.sh there, and bring the results back.
#
#   sh scripts/final-session.sh NEW_RESULT_DIRECTORY [ROUNDS] [one|two]
#
# Five rounds on one and then two CPUs take about 5.5 hours. Keep the lid open and leave
# the Mac alone: a host sleep or a busy host spoils trials. The raw per-request files stay
# in the guest, where raw-files.sha256 lists them. MATRIX selects another matrix.
set -eu
test "$#" -ge 1 && test "$#" -le 3 || { sed -n '5p' "$0" | sed 's/^#   /Usage: /' >&2; exit 2; }
out=$1
rounds=${2:-5}
platform=${3-}
vm=srpt-linux
utm=/Applications/UTM.app/Contents/MacOS/utmctl
if ! pmset -g batt | grep -q 'AC Power' && [ -z "${ALLOW_BATTERY-}" ]; then
	echo 'Plug the Mac in first: the battery does not last for the session.' >&2
	exit 1
fi
mkdir "$out"
caffeinate -ims -w $$ &
guest=/var/tmp/bwb-session-$(date +%Y%m%d-%H%M%S)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

$utm status $vm | grep -q started || $utm start $vm
tries=0
until $utm file pull $vm /etc/hostname 2> /dev/null | grep -q .; do
	tries=$((tries + 1))
	test "$tries" -le 60 || { echo 'The guest agent did not answer' >&2; exit 1; }
	sleep 5
done
COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --exclude=./build --exclude=./results \
	--exclude=./.git --exclude=./report --exclude=./baselines/upstream -czf - . |
	base64 > "$work/tree"
$utm file push $vm /tmp/session-tree.b64 < "$work/tree"
cat > "$work/job" <<JOB
#!/bin/bash
mkdir $guest && cd $guest && base64 -d /tmp/session-tree.b64 | tar -xzmf - || exit 1
make scheduler models workloads analysis > build.log 2>&1 &&
	MATRIX=${MATRIX:-experiments/final.tsv} bash scripts/run-final.sh data $rounds $platform > session.log 2>&1
# Everything except the large per-request and per-thread files.
tar -czf results.tgz --exclude=workload.csv --exclude=corun.csv --exclude='*.threadtime.csv' \
	build.log session.log data
echo finished > finished
JOB
$utm file push $vm /tmp/session-job.sh < "$work/job"
$utm exec $vm --cmd /usr/bin/systemd-run --quiet --collect --unit=bwb-session /bin/bash /tmp/session-job.sh
echo "Started at $(date '+%H:%M'); guest directory $guest"
# Each look wakes the guest agent, so look rarely.
until [ "$($utm file pull $vm "$guest/finished" 2> /dev/null)" = finished ]; do
	sleep "${POLL:-600}"
done
$utm file pull $vm "$guest/results.tgz" > "$out/results.tgz"
tar -xzf "$out/results.tgz" -C "$out"
rm "$out/results.tgz"
cat "$out/data/progress.log"
for index in "$out"/data/*/suite/round-*/run-index.tsv; do
	awk -F '\t' -v f="${index#"$out"/data/}" 'NR > 1 { n[$4]++ } END { for (k in n) printf "%s %s=%d\n", f, k, n[k] }' "$index"
done
echo "Figures: $out/data/*/figures"
