/*
 * Copyright (c) 2026 ImCraftingCode contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "util/util_uint128.h"

/*
 * Convert an encoder timestamp using the complete rational time base.
 * The product is evaluated as 128-bit unsigned arithmetic, then saturated
 * to the signed output range. Invalid time bases return zero.
 */
static inline int64_t obs_packet_timestamp_to_usec(int64_t timestamp, int32_t timebase_num,
						   int32_t timebase_den)
{
	if (timebase_num <= 0 || timebase_den <= 0)
		return 0;

	const bool negative = timestamp < 0;
	const uint64_t magnitude = negative ? (uint64_t)(-(timestamp + 1)) + 1ULL : (uint64_t)timestamp;
	const uint64_t scale = (uint64_t)(uint32_t)timebase_num * 1000000ULL;
	const util_uint128_t product = util_mul64_64(magnitude, scale);
	const util_uint128_t quotient = util_div128_32(product, (uint32_t)timebase_den);
	const uint64_t limit = (uint64_t)INT64_MAX + (negative ? 1ULL : 0ULL);

	if (quotient.high || quotient.low > limit)
		return negative ? INT64_MIN : INT64_MAX;

	if (!negative)
		return (int64_t)quotient.low;
	if (quotient.low == limit)
		return INT64_MIN;
	return -(int64_t)quotient.low;
}
