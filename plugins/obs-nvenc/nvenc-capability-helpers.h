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
