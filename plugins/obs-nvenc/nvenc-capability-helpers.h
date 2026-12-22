#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <ffnvcodec/nvEncodeAPI.h>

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

#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 1)
/* Frozen encoder state (iterative encoding) cannot be used while split-frame
 * encoding is active. AUTO may activate splitting based on preset, tuning and
 * resolution, so iterative mode must request an explicit DISABLE. */
static inline NV_ENC_SPLIT_ENCODE_MODE nvenc_effective_split_encode_mode(
	bool iterative, NV_ENC_SPLIT_ENCODE_MODE requested_mode)
{
	return iterative ? NV_ENC_SPLIT_DISABLE_MODE : requested_mode;
}
#endif
