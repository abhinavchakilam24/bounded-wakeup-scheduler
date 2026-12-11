// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "suite_math.h"

static void check_close(double actual, double expected, double tolerance)
{
	if (fabs(actual - expected) > tolerance) {
		fprintf(stderr, "expected %.6f, got %.6f\n", expected, actual);
		assert(0);
	}
}

int main(void)
{
	uint64_t a = 42, b = 42, state = 7;
	double sum = 0, x[4] = { 1, 1, 1, 1 }, y[4] = { 4, 0, 0, 0 };
	size_t hits[10] = {0};

	/* Same seed, same sequence: identical offered work for every policy. */
	for (int i = 0; i < 1000; i++)
		assert(suite_next(&a) == suite_next(&b));

	for (int i = 0; i < 200000; i++) {
		double u = suite_unit(&state);

		assert(u > 0 && u <= 1);
		sum += suite_exponential(&state, 50.0);
	}
	check_close(sum / 200000, 50.0, 0.5);

	/* Truncated Pareto stays in range and matches its analytic mean. */
	sum = 0;
	for (int i = 0; i < 400000; i++) {
		double v = suite_bounded_pareto(&state, 1.5, 50.0, 50000.0);

		assert(v >= 50.0 && v <= 50000.0 * (1 + 1e-9));
		sum += v;
	}
	check_close(sum / 400000, suite_bounded_pareto_mean(1.5, 50.0, 50000.0), 2.0);
	check_close(suite_bounded_pareto_mean(1.5, 50.0, 50000.0), 145.26, 0.01);

	assert(!suite_quantile_reportable(19, 500) && suite_quantile_reportable(20, 500));
	assert(!suite_quantile_reportable(999, 990) && suite_quantile_reportable(1000, 990));
	assert(!suite_quantile_reportable(9999, 999) && suite_quantile_reportable(10000, 999));
	assert(suite_quantile_index(100, 990) == 98 && suite_quantile_index(100, 500) == 49);
	assert(suite_quantile_index(1, 999) == 0);

	check_close(suite_jain(x, 4), 1.0, 1e-12);
	check_close(suite_jain(y, 4), 0.25, 1e-12);
	assert(isnan(suite_jain(y + 1, 3)));

	/* A reservoir of 10 over 100,000 items keeps each position about equally often. */
	for (int trial = 0; trial < 20000; trial++) {
		uint64_t seen, rng = (uint64_t)trial;
		size_t owner[10];

		for (seen = 0; seen < 100; seen++) {
			size_t slot = suite_reservoir_slot(&rng, seen, 10);

			if (slot < 10)
				owner[slot] = (size_t)seen;
		}
		for (size_t s = 0; s < 10; s++)
			hits[owner[s] / 10]++;
	}
	for (size_t d = 0; d < 10; d++)
		check_close((double)hits[d] / 20000, 1.0, 0.05);

	puts("Suite math checks passed");
	return 0;
}
