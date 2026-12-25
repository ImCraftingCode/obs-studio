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
#include <stddef.h>
#include <stdint.h>

/*
 * Select a bounded encoder texture-pool budget from the configured cap and
 * DXGI's per-process local-memory budget. A reserve is deliberately left for
 * the rest of OBS and other graphics allocations. If DXGI budget information
 * is unavailable, retain the configured cap rather than disabling recording.
 */
static inline uint64_t gpu_encode_select_memory_budget(uint64_t configured_bytes, uint64_t adapter_budget_bytes,
						       uint64_t current_usage_bytes, uint64_t reserve_bytes,
						       bool adapter_budget_valid)
{
	if (!adapter_budget_valid || !adapter_budget_bytes)
		return configured_bytes;

	if (current_usage_bytes >= adapter_budget_bytes)
		return 0;

	const uint64_t headroom = adapter_budget_bytes - current_usage_bytes;
	if (headroom <= reserve_bytes)
		return 0;

	const uint64_t usable = headroom - reserve_bytes;
	return usable < configured_bytes ? usable : configured_bytes;
}

/*
 * Select the total pool size allowed after some of the adapter headroom has
 * already been consumed by this pool. QueryVideoMemoryInfo includes the pool's
 * allocations in CurrentUsage, so add the current pool bytes back to calculate
 * the amount of this process budget available to the pool.
 *
 * When CurrentUsage exceeds the new budget, subtract the overage and reserve
 * from the current pool target. This lets a budget reduction cause deferred
 * reclamation at the next safe idle boundary rather than pinning the old size.
 */
static inline uint64_t gpu_encode_select_total_pool_budget(uint64_t configured_bytes, uint64_t current_pool_bytes,
						    uint64_t adapter_budget_bytes, uint64_t current_usage_bytes,
						    uint64_t reserve_bytes, bool adapter_budget_valid)
{
	if (!adapter_budget_valid || !adapter_budget_bytes)
		return configured_bytes;

	uint64_t total;
	if (current_usage_bytes >= adapter_budget_bytes) {
		const uint64_t overage = current_usage_bytes - adapter_budget_bytes;
		const uint64_t required_release =
			overage > UINT64_MAX - reserve_bytes ? UINT64_MAX : overage + reserve_bytes;
		total = current_pool_bytes > required_release ? current_pool_bytes - required_release : 0;
	} else {
		const uint64_t headroom = adapter_budget_bytes - current_usage_bytes;
		const uint64_t additional = headroom > reserve_bytes ? headroom - reserve_bytes : 0;
		total = current_pool_bytes > UINT64_MAX - additional
				? UINT64_MAX
				: current_pool_bytes + additional;
	}
	return total < configured_bytes ? total : configured_bytes;
}

/*
 * A dispatcher WAIT_TIMEOUT is a transient poll miss, not proof that a shared
 * texture was abandoned. Keep retrying the same surface without blocking other
 * lanes, but bound a continuously unavailable ownership key.
 */
#define GPU_ENCODE_KEYED_MUTEX_RECOVERY_TIMEOUT_NS UINT64_C(5000000000)

static inline bool gpu_encode_keyed_mutex_recovery_expired(uint64_t started_ns, uint64_t now_ns)
{
	return started_ns && now_ns >= started_ns &&
	       now_ns - started_ns >= GPU_ENCODE_KEYED_MUTEX_RECOVERY_TIMEOUT_NS;
}

/*
 * Rotate which encoder gets the first chance to grow from the shared lane
 * reserve for each source sequence. A zero-lane dispatcher has no start lane.
 */
static inline size_t gpu_encode_round_robin_start(size_t lane_count, uint64_t sequence)
{
	return lane_count ? (size_t)(sequence % lane_count) : 0;
}
