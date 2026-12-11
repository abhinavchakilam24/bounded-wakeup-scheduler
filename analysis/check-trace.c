// SPDX-License-Identifier: GPL-2.0
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bwb_trace.h"

struct task {
	u64 tid, birth, cursor, vruntime, grant, staged_grant, epoch, staged_epoch, actual;
	u64 installed_slice, deadline_requests, deadline_lag_ns;
	bool sleeping, eligible, queued, staged, running, suspended, boosted, staged_boost;
	bool installed_slice_known;
};

static struct task tasks[BWB_TRACE_LIMIT];
static struct task *current;
static size_t task_count;
static u64 records, decisions, changed, grants, retained, wakes, fair, boost;
static u64 interruptions, refills, debt_refills, overshoot, max_overrun, unselected, continued;
static u64 largest_overrun_grant, over_tenth;
static u64 epoch;
static u64 deadline_kicks, max_deadline_lag, wake_preemptions, residuals;
static s64 credit, lowest_credit;
static bool print_grants;

static void require(bool pass, const char *message)
{
	if (!pass) {
		fprintf(stderr, "Trace record %" PRIu64 ": %s\n", records, message);
		exit(EXIT_FAILURE);
	}
}

static struct task *find_task(const struct bwb_trace_event *e)
{
	for (size_t i = task_count; i > 0; i--) {
		struct task *t = &tasks[i - 1];

		if (t->tid == e->tid && t->birth == e->birth_ns)
			return t;
	}
	require(e->type == BWB_T_ENABLE && task_count < BWB_TRACE_LIMIT &&
		e->tid != 0 && e->birth_ns != 0, "unknown task lifetime");
	struct task *t = &tasks[task_count++];
	t->tid = e->tid;
	t->birth = e->birth_ns;
	return t;
}

static void finish_episode(struct task *t)
{
	if (print_grants && t->boosted)
		printf("grant tid=%" PRIu64 " requested_ns=%" PRIu64
		       " installed_slice_ns=%" PRIu64 " slice_recorded=%d actual_ns=%" PRIu64
		       " epoch_ns=%" PRIu64 " deadline_kicks=%" PRIu64
		       " deadline_lag_ns=%" PRIu64 "\n",
		       t->tid, t->grant, t->installed_slice, t->installed_slice_known,
		       t->actual, t->epoch,
		       t->deadline_requests, t->deadline_lag_ns);
	if (t->boosted && t->actual > t->grant) {
		u64 overrun = t->actual - t->grant;

		overshoot++;
		if (overrun > t->grant / 10)
			over_tenth++;
		if (overrun > max_overrun) {
			max_overrun = overrun;
			largest_overrun_grant = t->grant;
		}
	}
	t->running = false;
	t->suspended = false;
}

static void check_decision(const struct bwb_trace_header *h,
			   const struct bwb_trace_event *e, struct task *t)
{
	u64 ids[4] = { 0, e->field[8] & UINT32_MAX, e->field[8] >> 32, e->field[9] };
	u64 keys[4] = { 0, e->field[0], e->field[1], e->field[2] };
	unsigned int best = 0, eligible = 0, seen = 0, selected;
	u64 grant = h->slice_ns;
	bool use_boost;

	for (unsigned int slot = 1; slot <= 3; slot++) {
		if (!ids[slot])
			continue;
		seen++;
		if (!best || keys[slot] < keys[best] ||
		    (keys[slot] == keys[best] && slot == BWB_PREVIOUS))
			best = slot;
		if (slot == BWB_WAKE_HEAD ||
		    (slot == BWB_PREVIOUS && (e->flags & BWB_T_ELIGIBLE) &&
		     (!eligible || keys[slot] <= keys[eligible])))
			eligible = slot;
	}
	require(best && best == e->field[7], "incorrect fair minimum");
	require(seen < 2 || (e->flags & BWB_T_COMPETITION), "missing competition");
	require(e->credit_ns == credit, "incorrect decision credit");
	if (bwb_is_bounded(h->mode)) {
		require(e->field[4] && (!epoch || e->field[4] == epoch) &&
			e->field[5] && e->field[5] <= h->period_ns,
			"invalid decision epoch");
		epoch = e->field[4];
		if (credit <= 0)
			grant = 0;
		else if ((u64)credit < grant)
			grant = (u64)credit;
		if (e->field[5] < grant)
			grant = e->field[5];
	}
	use_boost = eligible && (e->flags & BWB_T_COMPETITION) &&
		    bwb_prefers_wakeups(h->mode) && grant && grant >= h->floor_ns &&
		    (h->mode != BWB_BOUNDED_OVERRIDE || eligible != best);
	selected = use_boost ? eligible : best;
	require(selected == e->field[6] && ids[selected] == t->tid &&
		use_boost == ((e->flags & BWB_T_BOOST) != 0) &&
		e->field[3] == (use_boost ? grant : h->slice_ns), "incorrect selection or grant");
	require(keys[selected] == t->vruntime, "selected task vtime differs from replay");
	if (selected == BWB_PREVIOUS)
		require(t->running, "retained task lacks a running episode");
	else
		require(t->queued && !t->staged &&
			t->eligible == (selected == BWB_WAKE_HEAD), "selected task lacks queue membership");
	t->queued = false;
	t->staged = true;
	t->staged_boost = use_boost;
	t->staged_grant = e->field[3];
	t->staged_epoch = e->field[4];
	decisions++;
	if (selected != best)
		changed++;
}

static void check_refill(const struct bwb_trace_header *h, const struct bwb_trace_event *e)
{
	u64 old = e->field[0], now = e->field[2], periods;
	__int128 expected;

	require(bwb_is_bounded(h->mode) && now >= old &&
		(!epoch || epoch == old) && e->field[3] == (u64)credit,
		"invalid pre-refill state");
	periods = (now - old) / h->period_ns;
	expected = (__int128)credit + (__int128)periods * h->budget_ns;
	if (expected > h->budget_ns)
		expected = h->budget_ns;
	require(periods && e->field[1] == old + periods * h->period_ns &&
		e->credit_ns == expected, "incorrect replenishment or forgiven debt");
	if (credit < 0)
		debt_refills++;
	credit = e->credit_ns;
	epoch = e->field[1];
	refills++;
}

static void check_event(const struct bwb_trace_header *h, const struct bwb_trace_event *e)
{
	struct task *t;
	u64 flags = e->flags;
	bool boosted = (flags & BWB_T_BOOST) != 0;
	u64 delta, expected;

	if (e->type >= BWB_T_DECISION && e->type <= BWB_T_REFILL)
		require(e->cpu == h->cpu, "accounting or dispatch ran on the wrong CPU");
	if (e->type == BWB_T_REFILL) {
		check_refill(h, e);
		return;
	}
	if (e->type == BWB_T_DEADLINE) {
		require(e->cpu == h->cpu && current && current->running && current->boosted &&
			e->field[0] && e->field[1] >= e->field[0],
			"deadline request outside an active boost");
		u64 lag = e->field[1] - e->field[0];

		current->deadline_requests++;
		if (lag > current->deadline_lag_ns)
			current->deadline_lag_ns = lag;
		if (lag > max_deadline_lag)
			max_deadline_lag = lag;
		deadline_kicks++;
		return;
	}
	t = find_task(e);
	switch (e->type) {
	case BWB_T_ENABLE:
		*t = (struct task){ .tid = e->tid, .birth = e->birth_ns,
				   .cursor = e->field[0], .vruntime = e->field[1] };
		break;
	case BWB_T_SLEEP:
		if (t->suspended)
			finish_episode(t);
		t->sleeping = true;
		break;
	case BWB_T_ENQUEUE:
		if (t->suspended)
			finish_episode(t);
		expected = t->vruntime;
		if (flags & BWB_T_WAKEUP) {
			u64 floor = e->field[1] > h->slice_ns ? e->field[1] - h->slice_ns : 0;

			require(t->sleeping, "wake opportunity lacks a sleep transition");
			t->sleeping = false;
			t->eligible = true;
			if (floor > expected)
				expected = floor;
			wakes++;
		}
		require(expected == e->field[0] && t->eligible == ((flags & BWB_T_ELIGIBLE) != 0),
			"incorrect enqueue vtime or wake eligibility");
		t->vruntime = expected;
		t->queued = true;
		t->staged = false;
		break;
	case BWB_T_DECISION:
		check_decision(h, e, t);
		break;
	case BWB_T_RUN:
		if (flags & BWB_T_CONTINUED) {
			require(!current && t->suspended && !t->staged && !t->running &&
				!t->eligible && boosted == t->boosted &&
				e->field[0] == t->cursor && e->field[1] == t->vruntime &&
				e->field[2] == t->grant && e->field[3] == t->epoch,
				"invalid continuation of interrupted grant");
			t->suspended = false;
			t->running = true;
			current = t;
			continued++;
			break;
		}
		if (flags & BWB_T_RETAINED) {
			require(current == t && t->running, "retention did not follow execution");
			finish_episode(t);
			retained++;
		} else {
			require(!current, "multiple tasks executing on the target CPU");
		}
		require(!t->running, "overlapping task episodes");
		if (t->suspended)
			finish_episode(t);
		require(!boosted || t->eligible, "boost without a wake opportunity");
		require(t->eligible == ((flags & BWB_T_ELIGIBLE) != 0),
			"execution did not consume recorded eligibility");
		if (t->staged) {
			require(e->field[0] == t->cursor && e->field[1] == t->vruntime &&
				e->field[2] == t->staged_grant && e->field[3] == t->staged_epoch &&
				boosted == t->staged_boost, "execution differs from staged dispatch");
			if (boosted && e->field[5])
				require(e->field[4] == t->staged_grant,
					"kernel slice differs from staged boost grant");
		} else {
			require(!boosted && !e->field[2] && !t->queued && !t->grant,
				"unexpected execution without dispatch");
			unselected++;
			t->cursor = e->field[0];
		}
		t->running = true;
		current = t;
		t->staged = false;
		t->queued = false;
		t->eligible = false;
		t->boosted = boosted;
		t->grant = e->field[2];
		t->epoch = e->field[3];
		t->installed_slice = e->field[4];
		t->installed_slice_known = e->field[5] != 0;
		t->deadline_requests = 0;
		t->deadline_lag_ns = 0;
		t->actual = 0;
		if (boosted)
			grants++;
		break;
	case BWB_T_CHARGE:
		if (flags & BWB_T_RESIDUAL) {
			/* D10: service accounted after the episode stopped, on its path. */
			require(h->version >= 2 && current != t && !t->running && !t->queued &&
				boosted == t->boosted, "residual charge outside a stopped task");
			residuals++;
		} else {
			require(current == t && t->running && boosted == t->boosted,
				"charge outside the task's execution episode");
		}
		require(e->field[0] == t->cursor && e->field[1] > t->cursor,
			"double charge or invalid runtime delta");
		delta = e->field[1] - t->cursor;
		require(e->field[2] >= t->vruntime && e->field[2] - t->vruntime == delta,
			"actual runtime did not advance fair vtime");
		t->cursor = e->field[1];
		t->vruntime = e->field[2];
		if (!(flags & BWB_T_RESIDUAL))
			t->actual += delta;
		if (boosted) {
			boost += delta;
			if (bwb_is_bounded(h->mode)) {
				__int128 next = (__int128)credit - delta;

				require(next >= INT64_MIN, "credit underflow");
				credit = (s64)next;
				if (credit < lowest_credit)
					lowest_credit = credit;
			}
		} else {
			fair += delta;
		}
		require(e->credit_ns == credit, "actual service does not match budget delta");
		break;
	case BWB_T_STOP:
		require(current == t && t->running, "stop without an execution episode");
		current = NULL;
		t->running = false;
		t->suspended = true;
		if (flags & BWB_T_INTERRUPTED)
			interruptions++;
		if (flags & BWB_T_WAKE_PREEMPT) {
			require(!t->boosted && bwb_kicks_on_wakeup(h->mode),
				"wakeup preemption outside a fair episode or kicking mode");
			wake_preemptions++;
		}
		break;
	default:
		require(false, "unknown event");
	}
}

int main(int argc, char **argv)
{
	struct bwb_trace_header header;
	struct bwb_trace_event event = {0};
	FILE *file;

	print_grants = argc == 3 && !strcmp(argv[1], "--grants");
	if (argc != 2 && !print_grants) {
		fprintf(stderr, "Usage: check-trace [--grants] TRACE.bin\n");
		return EXIT_FAILURE;
	}
	const char *path = argv[print_grants ? 2 : 1];

	file = fopen(path, "rb");
	if (!file) {
		perror(path);
		return EXIT_FAILURE;
	}
	require(fread(&header, sizeof(header), 1, file) == 1 &&
		header.magic == BWB_TRACE_MAGIC && header.version >= 1 &&
		header.version <= BWB_TRACE_VERSION &&
		header.mode < BWB_MODE_COUNT && header.slice_ns > 0, "invalid header");
	/*
	 * Read the footer first: a lost event, or a dispatch move the kernel refused
	 * (as it does once sched_ext starts to detach), makes later records unreplayable,
	 * so report that cause rather than the first invariant it breaks.
	 */
	require(fseek(file, -(long)sizeof(event), SEEK_END) == 0 &&
		fread(&event, sizeof(event), 1, file) == 1 && event.type == BWB_T_END,
		"missing clean footer or trailing data");
	require(!event.field[0] && !event.field[1], "trace was lost or truncated");
	require(!event.field[6], "a dispatch move failed: the trace includes sched_ext detach "
		"or abort while a task was queued");
	require(fseek(file, (long)sizeof(header), SEEK_SET) == 0, "cannot rewind trace");
	event = (struct bwb_trace_event){ 0 };
	if (bwb_is_bounded(header.mode)) {
		require(header.budget_ns && header.budget_ns <= INT64_MAX &&
			header.budget_ns < header.period_ns && header.floor_ns &&
			header.floor_ns <= header.budget_ns && header.floor_ns <= header.slice_ns,
			"invalid bounded configuration");
		credit = (s64)header.budget_ns;
	}
	while (fread(&event, sizeof(event), 1, file) == 1 && event.type != BWB_T_END) {
		require(++records <= BWB_TRACE_LIMIT, "trace exceeds configured bound");
		check_event(&header, &event);
	}
	require(event.type == BWB_T_END && event.flags == 1 && fgetc(file) == EOF &&
		!ferror(file), "missing clean footer or trailing data");
	require(!event.field[0] && !event.field[1] && event.field[8] == records,
		"trace was lost or truncated");
	require(event.field[2] == fair && event.field[3] == boost &&
		event.field[4] == changed && event.field[5] == interruptions &&
		event.field[7] == grants && event.field[9] == deadline_kicks &&
		event.credit_ns == credit, "footer counters disagree");
	require(decisions && fair && !event.field[6], "no fair service or dispatch move failed");
	for (size_t i = 0; i < task_count; i++)
		if (tasks[i].running || tasks[i].suspended)
			finish_episode(&tasks[i]);
	fclose(file);
	printf("PASS records=%" PRIu64 " tasks=%zu decisions=%" PRIu64
	       " changed=%" PRIu64 " retained=%" PRIu64 " wake_opportunities=%" PRIu64
	       " fair_ns=%" PRIu64 " boost_ns=%" PRIu64 " grants=%" PRIu64
	       " refills=%" PRIu64 " debt_refills=%" PRIu64 " lowest_credit_ns=%" PRId64
	       " interrupted=%" PRIu64 " unstaged_fair=%" PRIu64 " continued=%" PRIu64
	       " residual_charges=%" PRIu64 " overrun_episodes=%" PRIu64 " max_overrun_ns=%" PRIu64
	       " max_overrun_grant_ns=%" PRIu64 " over_10pct=%" PRIu64
	       " deadline_kicks=%" PRIu64 " max_deadline_lag_ns=%" PRIu64
	       " wake_preemptions=%" PRIu64 "\n",
	       records, task_count, decisions, changed, retained, wakes, fair, boost, grants,
	       refills, debt_refills, lowest_credit, interruptions, unselected, continued,
	       residuals, overshoot, max_overrun, largest_overrun_grant, over_tenth,
	       deadline_kicks, max_deadline_lag, wake_preemptions);
	return EXIT_SUCCESS;
}
