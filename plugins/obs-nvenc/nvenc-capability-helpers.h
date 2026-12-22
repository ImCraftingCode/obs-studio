#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <ffnvcodec/nvEncodeAPI.h>

enum nvenc_profile_mask {
	NVENC_PROFILE_BASELINE = 1U << 0,
	NVENC_PROFILE_MAIN = 1U << 1,
	NVENC_PROFILE_HIGH = 1U << 2,
	NVENC_PROFILE_MAIN10 = 1U << 3,
	NVENC_PROFILE_HIGH10 = 1U << 4,
};

/* Preset masks use one bit per P1-P7 entry. */
static inline bool nvenc_preset_mask_supports(uint32_t preset_mask, uint32_t preset_index)
{
	return preset_index < 7 && (preset_mask & (UINT32_C(1) << preset_index)) != 0;
}

static inline bool nvenc_profile_mask_supports(uint32_t profile_mask, uint32_t profile)
{
	return (profile_mask & profile) != 0;
}

/* NV_ENC_CAPS_SUPPORTED_RATECONTROL_MODES returns one bit per RC enum value. */
static inline bool nvenc_rate_control_mode_supported(int supported_modes, NV_ENC_PARAMS_RC_MODE mode)
{
	if (supported_modes < 0 || mode < NV_ENC_PARAMS_RC_CONSTQP || mode > NV_ENC_PARAMS_RC_CBR)
		return false;

	return ((uint32_t)supported_modes & (UINT32_C(1) << (uint32_t)mode)) != 0;
}

/* NVENC frameIntervalP includes the anchor P-frame. AV1 hierarchical
 * references therefore allow 1, 3, 7, 15 or 31 actual B-frames. */
static inline bool nvenc_av1_hierarchical_bframes_valid(int bframes, int max_bframes)
{
	if (bframes < 1 || bframes > 31 || bframes > max_bframes)
		return false;

	const uint32_t frame_interval = (uint32_t)bframes + 1;
	return (frame_interval & (frame_interval - 1)) == 0;
}

#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 1)
static inline bool nvenc_av1_hierarchical_split_mode_valid(int split_mode)
{
	return split_mode == NV_ENC_SPLIT_AUTO_MODE || split_mode == NV_ENC_SPLIT_DISABLE_MODE;
}
#endif

/* A non-disabled B-frame reference mode requires an actual B-frame. */
static inline bool nvenc_bframe_reference_mode_valid(int bframes, int reference_mode)
{
	return reference_mode == NV_ENC_BFRAME_REF_MODE_DISABLED || bframes > 0;
}

/* Conventional temporal filtering needs a four-B-frame GOP. SDK 12.1+
 * iterative temporal filtering uses external lookahead and does not have this
 * legacy GOP restriction. */
static inline bool nvenc_temporal_filter_bframes_valid(bool iterative_external_lookahead, int bframes,
							    bool zero_reorder_delay)
{
	return iterative_external_lookahead || (bframes >= 4 && !zero_reorder_delay);
}

/* AV1 hierarchical references require single-pass rate control and lookahead
 * level 0 (when lookahead is enabled). */
static inline bool nvenc_av1_hierarchical_multipass_valid(int multipass)
{
	return multipass == NV_ENC_MULTI_PASS_DISABLED;
}

static inline bool nvenc_av1_hierarchical_lookahead_valid(bool lookahead_enabled, int lookahead_level)
{
	return !lookahead_enabled || lookahead_level == 0;
}

#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 1)
/* Forced strip modes fall back to the available NVENC count when the requested
 * number of strips exceeds the number of engines. */
static inline bool nvenc_split_mode_engine_count_valid(int split_mode, int engine_count)
{
	switch (split_mode) {
	case NV_ENC_SPLIT_AUTO_MODE:
	case NV_ENC_SPLIT_DISABLE_MODE:
		return true;
	case NV_ENC_SPLIT_AUTO_FORCED_MODE:
	case NV_ENC_SPLIT_TWO_FORCED_MODE:
	case NV_ENC_SPLIT_THREE_FORCED_MODE:
#if NVENCAPI_MAJOR_VERSION >= 13
	case NV_ENC_SPLIT_FOUR_FORCED_MODE:
#endif
		return engine_count > 1;
	default:
		return false;
	}
}

/* Frozen encoder state (iterative encoding) cannot be used while split-frame
 * encoding is active. The SDK's implicit split mode requires a minimum frame
 * height (2048 for AV1, 2112 for HEVC). Below that threshold, AUTO is
 * guaranteed not to enable splitting and avoids requesting the explicit
 * DISABLE enum. At or above the threshold, request DISABLE explicitly. */
static inline NV_ENC_SPLIT_ENCODE_MODE nvenc_effective_split_encode_mode(
	bool iterative, uint32_t frame_height, uint32_t implicit_split_min_height,
	NV_ENC_SPLIT_ENCODE_MODE requested_mode)
{
	if (!iterative)
		return requested_mode;

	return frame_height < implicit_split_min_height ? NV_ENC_SPLIT_AUTO_MODE : NV_ENC_SPLIT_DISABLE_MODE;
}
#endif
