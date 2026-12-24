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
