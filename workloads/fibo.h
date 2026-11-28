// SPDX-License-Identifier: GPL-2.0
#ifndef BWB_FIBO_H
#define BWB_FIBO_H
#include <stdint.h>

static inline uint64_t fibo_work(uint64_t seed, unsigned int steps)
{
	uint64_t a = seed, b = seed ^ UINT64_C(0x9e3779b97f4a7c15);

	for (unsigned int i = 0; i < steps; i++) {
		uint64_t next = a + b;
		a = b;
		b = next;
	}
	return a ^ b;
}
#endif
