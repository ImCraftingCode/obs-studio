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
 * A packet is safe to release from the interleaver only after every other
 * active track has reported a later decode timestamp. The candidate track is
 * excluded because its own encoder callback stream is already ordered.
 */
static inline bool obs_output_interleaver_can_emit(const int64_t *video_highest,
					   const bool *video_active, size_t video_count,
					   const int64_t *audio_highest, const bool *audio_active,
					   size_t audio_count, bool packet_is_video, size_t packet_track,
					   int64_t packet_dts_usec)
{
	if ((packet_is_video && (packet_track >= video_count || !video_active[packet_track])) ||
	    (!packet_is_video && (packet_track >= audio_count || !audio_active[packet_track])))
		return false;

	for (size_t i = 0; i < video_count; i++) {
		if (packet_is_video && i == packet_track)
			continue;
		if (video_active[i] && video_highest[i] <= packet_dts_usec)
			return false;
	}

	for (size_t i = 0; i < audio_count; i++) {
		if (!packet_is_video && i == packet_track)
			continue;
		if (audio_active[i] && audio_highest[i] <= packet_dts_usec)
			return false;
	}

	return true;
}
