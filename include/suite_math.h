// SPDX-License-Identifier: GPL-2.0
#ifndef SUITE_MATH_H
#define SUITE_MATH_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Deterministic generator: the same seed gives every policy identical offered work. */
static inline uint64_t suite_next(uint64_t *state)
{
	uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));

	z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

/* Uniform in (0, 1]; never 0, so logarithms stay finite. */
static inline double suite_unit(uint64_t *state)
{
	return (double)((suite_next(state) >> 11) + 1) / 9007199254740992.0;
}

static inline double suite_exponential(uint64_t *state, double mean)
{
	return -mean * log(suite_unit(state));
}

/* Inverse CDF of the Pareto distribution truncated to [low, high]. */
static inline double suite_bounded_pareto(uint64_t *state, double alpha, double low,
					  double high)
{
	double ratio = pow(low / high, alpha);

	return low / pow(1.0 - suite_unit(state) * (1.0 - ratio), 1.0 / alpha);
}

/* Mean of the same truncated Pareto, for offered-load arithmetic. */
static inline double suite_bounded_pareto_mean(double alpha, double low, double high)
{
	double ratio = pow(low / high, alpha);

	return alpha * low / (alpha - 1.0) * (1.0 - pow(low / high, alpha - 1.0)) /
	       (1.0 - ratio);
}

/*
 * A q-quantile (in parts per thousand) is reported only with at least ten samples
 * beyond it: p50 needs 20, p99 needs 1,000 and p99.9 needs 10,000.
 */
static inline bool suite_quantile_reportable(size_t n, unsigned int per_mille)
{
	return per_mille < 1000 && n >= (size_t)10 * 1000 / (1000 - per_mille);
}

/* Nearest-rank index of a quantile in a sorted array of n > 0 values. */
static inline size_t suite_quantile_index(size_t n, unsigned int per_mille)
{
	size_t rank = (n * per_mille + 999) / 1000;

	return rank ? rank - 1 : 0;
}

/* Jain's index (sum x)^2 / (n sum x^2): 1 when equal, 1/n when one gets all. */
static inline double suite_jain(const double *x, size_t n)
{
	double sum = 0, squares = 0;

	for (size_t i = 0; i < n; i++) {
		sum += x[i];
		squares += x[i] * x[i];
	}
	return squares > 0 ? sum * sum / ((double)n * squares) : NAN;
}

/*
 * Algorithm R: after `seen` items, slot < capacity receives the new item, or
 * capacity when it is discarded. Every item ends in the sample with equal chance.
 */
static inline size_t suite_reservoir_slot(uint64_t *state, uint64_t seen, size_t capacity)
{
	uint64_t pick;

	if (seen < capacity)
		return (size_t)seen;
	pick = suite_next(state) % (seen + 1);
	return pick < capacity ? (size_t)pick : capacity;
}

#endif
