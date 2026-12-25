#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <limits.h>

/* Convert OBS's source-frame time-base tick into the actual packet interval. */
static inline bool nvenc_frame_duration_ticks(int32_t timebase_num, uint32_t frame_rate_divisor,
					      uint64_t *duration)
{
	if (timebase_num <= 0 || !frame_rate_divisor || !duration)
		return false;
	const uint64_t base = (uint64_t)(uint32_t)timebase_num;
	if (base > UINT64_MAX / frame_rate_divisor)
		return false;
	const uint64_t result = base * frame_rate_divisor;
	if (!result || result > INT64_MAX)
		return false;
	*duration = result;
	return true;
}

enum codec_type {
	CODEC_H264,
	CODEC_HEVC,
	CODEC_AV1,
};

/* Iterative encoding is available only for HEVC and AV1. H.264 uses the
 * normal path even if a saved profile still has iterative_encoding=true. */
static inline bool nvenc_codec_supports_iterative(enum codec_type codec)
{
	return codec == CODEC_HEVC || codec == CODEC_AV1;
}

/* Production decision: iterative mode is active only for an eligible codec
 * with the setting enabled. A stale H.264 true setting stays inactive. */
static inline bool nvenc_iterative_enabled_for(enum codec_type codec, bool setting)
{
	return nvenc_codec_supports_iterative(codec) && setting;
}

/* Production decision: a texture encoder is rerouted to the CUDA soft path
 * only when iterative mode is active. Non-texture paths never reroute. */
static inline bool nvenc_iterative_requires_soft_reroute(enum codec_type codec, bool setting, bool texture)
{
	return texture && nvenc_iterative_enabled_for(codec, setting);
}

/* Clear a persisted iterative setting on a codec that cannot use it.
 * Call this before any callback or capability logic reads the setting. */
static inline void nvenc_sanitize_iterative_setting(enum codec_type codec, bool *setting)
{
	if (setting && !nvenc_codec_supports_iterative(codec))
		*setting = false;
}

static const char *get_codec_name(enum codec_type type)
{
	switch (type) {
	case CODEC_H264:
		return "H264";
	case CODEC_HEVC:
		return "HEVC";
	case CODEC_AV1:
		return "AV1";
	}

	return "Unknown";
}
