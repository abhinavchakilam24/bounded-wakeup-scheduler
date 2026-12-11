# Figures for the final matrix (experiments/final.tsv), one PDF each, for a 3.33 in column.
#
#   gnuplot -e "summary='AGG/summary.csv'; db='DBAGG/summary.csv'; outdir='FIGDIR'" analysis/plot-final.gp
#
# summary and db are aggregate's summary.csv (--metrics and --database). Every mark is the
# median over rounds, with its 95% bootstrap interval (none for a single round). A missing
# row drops out.
if (!exists("summary")) summary = "summary.csv"
if (!exists("outdir")) outdir = "."
set terminal pdfcairo size 3.33in,2.0in font "Helvetica,8" linewidth 1
set border 3 lc rgb "#9c9c9c"
set tics nomirror textcolor rgb "#191919"
set grid lc rgb "#e6e6e6" lt 1 lw 0.5
unset key
policies = "linux cfs ule fair-only fair-wake bounded bounded-override uncapped"
ours(p) = strstrt("fair-only fair-wake bounded bounded-override uncapped", p) > 0
color(p) = ours(p) ? 0x257de0 : 0x666666
# Columns of summary.csv: 1 row_id, 8 metric, 10 median, 13 and 14 the interval.
row(id, metric) = sprintf("< awk -F, -v s=%%s '$1 == \"%s\" && $8 == \"%s\" { print $10 * s, ($13 == \"\" ? $10 : $13) * s, ($14 == \"\" ? $10 : $14) * s }' %s", id, metric, summary)
cell(id, metric, scale) = sprintf(row(id, metric), scale)

# One horizontal dot plot: a policy per line, with its name on the axis.
set macros
DOTS = 'plot for [i = 1:words(list)] cell(id."-".word(list, i), metric, scale) \
	using 1:(-i):2:3 with xerrorbars pt 7 ps 0.55 lw 1.5 lc rgb color(word(list, i))'
NAMES = 'set yrange [-words(list) - 0.6:-0.4]; set ytics (); \
	do for [i = 1:words(list)] { set ytics add (word(list, i) -i) }'

list = "linux floor cfs ule fair-only fair-wake bounded bounded-override uncapped"
@NAMES
set output outdir."/pingpong.pdf"
set xrange [0:*]
set xlabel "Microseconds per pipe round trip (two wakeups)"
id = "pingpong"; metric = "time_median_s"; scale = "5"
@DOTS
set output outdir."/apache.pdf"
set xlabel "Apache requests per second (thousands)"
id = "apache"; metric = "requests_per_s"; scale = "0.001"
@DOTS
set output outdir."/hackbench.pdf"
set xlabel "hackbench time (s, log scale)"
set logscale x
set xrange [0.1:10]
id = "hackbench"; metric = "time_median_s"; scale = "1"
@DOTS
unset logscale x
set xrange [0:*]

list = policies
@NAMES
set output outdir."/frame.pdf"
set xlabel "Frames past their 16.7 ms deadline (%)"
id = "frame"; metric = "g0_deadline_miss_ratio"; scale = "100"
@DOTS
set output outdir."/cheat.pdf"
set xlabel "CPU taken by a hog that naps 10 {/Symbol m}s every 1 ms (%)"
id = "cheat"; metric = "g0_cpu_share"; scale = "100"
set xrange [0:100]
@DOTS
set output outdir."/forkramp.pdf"
set xlabel "Threads (of 48) that never ran in the window"
id = "forkramp"; metric = "g0_starved_threads"; scale = "1"
set xrange [-1:*]
@DOTS
set output outdir."/timer.pdf"
set xlabel "Timer wake-to-run p99 beside a hog (ms, log scale)"
set logscale x
set xrange [*:*]
id = "timer"; metric = "g0_wait_ms_p99"; scale = "1"
@DOTS
unset logscale x

# How much preference is enough? Background share against sleeper throughput.
set output outdir."/tradeoff.pdf"
set terminal pdfcairo size 3.33in,2.4in
set ytics autofreq
set yrange [0:17]
set xrange [15:100]
set xlabel "CPU share of the background hog (%)"
set ylabel "Sleeper requests per second (thousands)"
xy = "if ($8 == \"horizon_s\") h[$1] = $10; if ($8 == \"g1_cpu_share\") x[$1] = $10 * 100; if ($8 == \"g0_completed\") y[$1] = $10 / 1000"
pair(id) = sprintf("< awk -F, '$1 == \"%s\" { %s } END { for (k in y) print x[k], y[k] / h[k] }' %s", id, xy, summary)
sweep = sprintf("< awk -F, '$1 ~ /^think-bounded(-b[0-9]+)?$/ { %s } END { for (k in y) { b = k == \"think-bounded\" ? 20 : substr(k, 16); print x[k], y[k] / h[k], b \"%%\" } }' %s | sort -n", xy, summary)
# Each label sits where the points leave room: name, side, character offset.
others = "linux cfs ule fair-only fair-wake bounded-override uncapped"
dx(p) = p eq "cfs" ? -0.8 : p eq "uncapped" ? -6.3 : 0.8
dy(p) = p eq "cfs" || p eq "ule" ? 0.9 : 0
# fair-wake and bounded-override coincide, so they share one label.
tag(p) = p eq "fair-wake" ? "" : p eq "bounded-override" ? "bounded-override, fair-wake" : p
set label 1 "bounded, 10-50% budget" at 62, 11.2 font ",7" textcolor rgb "#666666"
plot sweep using 1:2 with linespoints pt 6 ps 0.6 lw 1.5 lc rgb 0x257de0, \
	sweep using 1:2:(stringcolumn(3)) with labels left offset 0.8, 0.4 font ",7", \
	for [i = 1:words(others)] pair("think-".word(others, i)) using 1:2 \
		with points pt 7 ps 0.6 lc rgb color(word(others, i)), \
	for [i = 1:words(others)] pair("think-".word(others, i)) \
		using ($1 + dx(word(others, i)) * 1.5):($2 + dy(word(others, i))):(tag(word(others, i))) \
		with labels left font ",7"
# Short-request slowdown against offered load, bimodal sizes.
unset label 1
set logscale y
set yrange [*:*]
set output outdir."/rpc.pdf"
set xlabel "Nominal load (% of one CPU)"
set ylabel "Short-request slowdown, median (log scale)"
set xrange [25:95]
set xtics 10
set key top left samplen 2.5 font ",7" textcolor rgb "#191919"
curve(p) = sprintf("< awk -F, '$1 ~ /^rpc[0-9]+-%s$/ && $8 == \"g0_class0_slowdown_p50\" { print substr($1, 4, 2), $10, $13, $14 }' %s | sort -n", p, summary)
plot curve("linux") u 1:2 w lp dt 2 pt 5 ps 0.5 lw 1.5 lc rgb 0x666666 t "linux (EEVDF)", \
	curve("cfs") u 1:2 w lp dt 4 pt 9 ps 0.5 lw 1.5 lc rgb 0x00b894 t "cfs", \
	curve("ule") u 1:2 w lp dt 3 pt 11 ps 0.5 lw 1.5 lc rgb 0xf47230 t "ule", \
	curve("fair-wake") u 1:2 w lp dt 2 pt 4 ps 0.9 lw 1 lc rgb 0x257de0 t "fair-wake (no budget)", \
	curve("bounded") u 1:2 w lp pt 6 ps 0.5 lw 1.5 lc rgb 0x257de0 t "bounded", \
	curve("bounded-override") u 1:2 w lp pt 7 ps 0.5 lw 1.5 lc rgb 0x257de0 t "bounded-override"
unset key
unset logscale y
set yrange [*:*]

if (exists("db")) {
	set terminal pdfcairo size 3.33in,2.0in
	unset ylabel
	set xtics autofreq
	list = policies
	@NAMES
	dbcell(m, p) = sprintf("< awk -F, '$1 ~ /^paper-80/ && $4 == \"%s\" && $8 == \"%s\" { print $10, ($13 == \"\" ? $10 : $13), ($14 == \"\" ? $10 : $14) }' %s", p, m, db)
	set xrange [0:*]
	set output outdir."/db-tps.pdf"
	set xlabel "MySQL transactions/s, 80 clients beside Fibonacci"
	plot for [i = 1:words(list)] dbcell("tps", word(list, i)) using 1:(-i):2:3 \
		with xerrorbars pt 7 ps 0.55 lw 1.5 lc rgb color(word(list, i))
	set output outdir."/db-fibo.pdf"
	set xlabel "Fibonacci CPU share beside 80 MySQL clients (%)"
	plot for [i = 1:words(list)] dbcell("fibo_cpu_pct", word(list, i)) using 1:(-i):2:3 \
		with xerrorbars pt 7 ps 0.55 lw 1.5 lc rgb color(word(list, i))
}
set output
