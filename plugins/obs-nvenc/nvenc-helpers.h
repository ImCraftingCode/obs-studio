#pragma once

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <obs-module.h>
#include <ffnvcodec/nvEncodeAPI.h>

#define NVCODEC_CONFIGURED_VERSION ((NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION)

#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 1)
#define NVENC_12_1_OR_LATER
#endif

#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 2)
#define NVENC_12_2_OR_LATER
#endif

#if NVENCAPI_MAJOR_VERSION >= 13
#define NVENC_13_0_OR_LATER
#endif

#if NVENCAPI_MAJOR_VERSION > 13 || (NVENCAPI_MAJOR_VERSION == 13 && NVENCAPI_MINOR_VERSION >= 1)
#define NVENC_13_1_OR_LATER
#endif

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

struct encoder_caps {
	bool codec_supported;
	int rate_control_modes;
	int bframes;
	int bref_modes;
	int engines;

	int max_width;
	int max_height;

	int temporal_filter; /* Broken prior to the 551.21 driver. */
	int lookahead_level; /* Broken prior to the 570.20 driver. */

	bool dyn_bitrate;
	bool lookahead;
	bool lossless;
	bool temporal_aq;
	bool iterative_encoding;
	bool recon_output;
	bool uhq;

	/* Yeah... */
	bool ten_bit;
	bool four_four_four;
	bool four_two_two;
};

typedef NVENCSTATUS(NVENCAPI *NV_CREATE_INSTANCE_FUNC)(NV_ENCODE_API_FUNCTION_LIST *);

extern NV_ENCODE_API_FUNCTION_LIST nv;
extern NV_CREATE_INSTANCE_FUNC nv_create_instance;

const char *nv_error_name(NVENCSTATUS err);

bool init_nvenc(obs_encoder_t *encoder);
bool nv_fail2(obs_encoder_t *encoder, void *session, const char *format, ...);
bool nv_failed2(obs_encoder_t *encoder, void *session, NVENCSTATUS err, const char *func, const char *call);

struct encoder_caps *get_encoder_caps(enum codec_type codec);
struct encoder_caps *get_encoder_caps_for_device(enum codec_type codec, int encoder_device_index);
int num_encoder_devices(void);
int encoder_cuda_device_index(int encoder_device_index);
bool is_codec_supported(enum codec_type codec);
bool is_codec_supported_for_device(enum codec_type codec, int encoder_device_index);
bool has_broken_split_encoding(void);

void register_encoders(void);
void register_compat_encoders(void);

#define nv_fail(encoder, format, ...) nv_fail2(encoder, enc->session, format, ##__VA_ARGS__)

#define nv_failed(encoder, err, func, call) nv_failed2(encoder, enc->session, err, func, call)
