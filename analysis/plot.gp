# Figures for the confirmation matrix (experiments/confirm.tsv).
#
#   gnuplot -e "runs='AGG/runs.csv'; wake='WAKE.csv'; outdir='FIGDIR'" analysis/plot.gp
#
# runs is aggregate's runs.csv (one row per valid trial). wake is optional output of
# build/wake-latency. Row IDs below follow experiments/confirm.tsv; a renamed row
# simply drops out of its figure. Each point is one trial, so the spread is visible.

if (!exists("runs")) runs = "runs.csv"
if (!exists("outdir")) outdir = "."
set datafile separator ","
set terminal svg size 720,420 dynamic font "Helvetica,12"
set grid ytics lc rgb "#dddddd"
set key outside right top
set pointsize 0.8

policies = "linux fair-only fair-wake bounded-override bounded uncapped"
# runs.csv columns: 2 row_id, 8 background_chunks, 9 requests, 10 on_time,
# 12 dropped, 14 completed_fraction, 15 p50_ms, 16 p95_ms, 19 wake_preemptions.
jitter(i) = i + 0.25 * (rand(0) - 0.5)
pick(id, wanted, value) = (id eq wanted) ? value : 1/0

set xrange [0.5:words(policies) + 0.5]
set xtics rotate by -25 nomirror
set for [i=1:words(policies)] xtics add (word(policies, i) i)

# 1. Sparse wakeups: response p95 per trial. Separates wakeup preemption
#    (fair-wake) from changing the selected task (bounded modes).
set output outdir . "/s1-response-p95.svg"
set title "S1: periodic request beside a CPU-bound worker"
set ylabel "response p95 per trial (ms)"
set logscale y
plot for [i=1:words(policies)] runs every ::1 \
	using (jitter(i)):(pick(strcol(2), "S1-" . word(policies, i), $16)) \
	with points pt 7 title word(policies, i)
unset logscale y

# 2. The same trials' background progress, to show what the latency cost.
set output outdir . "/s1-background.svg"
set title "S1: background chunks completed per trial"
set ylabel "background chunks"
plot for [i=1:words(policies)] runs every ::1 \
	using (jitter(i)):(pick(strcol(2), "S1-" . word(policies, i), $8)) \
	with points pt 7 title word(policies, i)

# 3. Sleeper saturation: the trade between sleeper completions and background
#    work, including the 10% and 30% override budgets.
s2rows = "linux fair-only fair-wake bounded-override-b10 bounded-override bounded-override-b30 bounded uncapped"
set output outdir . "/s2-tradeoff.svg"
set title "S2: sixteen think-time workers and one CPU worker"
set xlabel "background chunks per trial"
set ylabel "sleeper requests completed per trial"
unset xrange
set xtics norotate autofreq
plot for [i=1:words(s2rows)] runs every ::1 \
	using (pick(strcol(2), "S2-sixteen-" . word(s2rows, i), $8)):9 \
	with points pt 7 title word(s2rows, i)
unset xlabel

# 4. Fixed offered load at about 1.1 CPUs: on-time and dropped requests.
s6rows = "linux fair-only fair-wake bounded-override-b10 bounded-override bounded-override-b30 bounded uncapped"
set xrange [0.5:words(s6rows) + 0.5]
set xtics rotate by -25 nomirror
set xtics ()
set for [i=1:words(s6rows)] xtics add (word(s6rows, i) i)
set output outdir . "/s6-load110-on-time.svg"
set title "S6 at about 1.1 CPUs offered: requests on time per trial"
set ylabel "on-time requests"
plot for [i=1:words(s6rows)] runs every ::1 \
	using (jitter(i)):(pick(strcol(2), "S6-load110-" . word(s6rows, i), $10)) \
	with points pt 7 notitle
set output outdir . "/s6-load110-dropped.svg"
set title "S6 at about 1.1 CPUs offered: dropped requests per trial"
set ylabel "dropped requests"
plot for [i=1:words(s6rows)] runs every ::1 \
	using (jitter(i)):(pick(strcol(2), "S6-load110-" . word(s6rows, i), $12)) \
	with points pt 7 notitle

# 5. Kernel wake-to-run delay from perf, one bar group per traced trial.
if (exists("wake")) {
	set output outdir . "/wake-to-run.svg"
	set title "Kernel wakeup to first run of the interactive thread"
	set ylabel "delay (us)"
	set logscale y
	unset xrange
	set xtics ()
	set style data histogram
	set style histogram clustered gap 1
	set style fill solid 0.8 border -1
	set boxwidth 0.9
	plot wake every ::1 using 6:xtic(2) title "p50", "" every ::1 using 7 title "p95"
	unset logscale y
}
unset output
