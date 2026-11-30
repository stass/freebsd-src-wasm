/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * __multi3, the 128-bit multiply clang calls on wasm (which has no 64x64
 * to 128-bit multiply). The kernel does not link compiler-rt.
 */

#include <sys/types.h>

__int128 __multi3(__int128 a, __int128 b);

union wasm_u128 {
	__int128	all;
	struct {
		uint64_t	low;
		uint64_t	high;
	} s;
};

/* The full 128-bit product of two 64-bit values, from 32-bit halves. */
static union wasm_u128
mul_64x64(uint64_t a, uint64_t b)
{
	union wasm_u128 r;
	uint64_t a0, a1, b0, b1, p00, p01, p10, p11, mid;

	a0 = (uint32_t)a;
	a1 = a >> 32;
	b0 = (uint32_t)b;
	b1 = b >> 32;
	p00 = a0 * b0;
	p01 = a0 * b1;
	p10 = a1 * b0;
	p11 = a1 * b1;
	mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
	r.s.low = (mid << 32) | (uint32_t)p00;
	r.s.high = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
	return (r);
}

__int128
__multi3(__int128 a, __int128 b)
{
	union wasm_u128 x, y, r;

	x.all = a;
	y.all = b;
	r = mul_64x64(x.s.low, y.s.low);
	r.s.high += x.s.high * y.s.low + x.s.low * y.s.high;
	return (r.all);
}
