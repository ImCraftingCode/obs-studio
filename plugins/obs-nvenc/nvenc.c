#include "nvenc-internal.h"
#include "nvenc-capability-helpers.h"
#include "nvenc-busy-policy.h"
#include "nvenc-iterative-selection.h"

#include <obs-nal.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <util/platform.h>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <util/sse-intrin.h>
#define NVENC_HAVE_SSE2 1
#endif

#include <stdio.h>
#include <math.h>
#include <stddef.h>
#include <time.h>
#include <errno.h>

/* ========================================================================= */

#define EXTRA_BUFFERS 5

#ifndef _WIN32
#define min(a, b) (((a) < (b)) ? (a) : (b))
#define max(a, b) (((a) > (b)) ? (a) : (b))
#endif

void nvenc_stat_increment(struct nvenc_data *enc, uint64_t *counter)
{
	if (!enc || !counter || !enc->output_sync_initialized)
		return;

	pthread_mutex_lock(&enc->output_mutex);
	(*counter)++;
	pthread_mutex_unlock(&enc->output_mutex);
}

/* Called with output_mutex held. Retain the eight slowest completed frames. */
static void nvenc_record_slow_frame_locked(struct nvenc_pipeline_stats *stats,
					   const struct nvenc_frame_telemetry *frame)
{
	if (!stats || !frame || !frame->valid || !frame->end_to_end_ns)
		return;
	size_t at = 0;
	while (at < stats->slow_frame_count &&
	       stats->slow_frames[at].end_to_end_ns >= frame->end_to_end_ns)
		at++;
	if (at >= NVENC_SLOW_FRAME_SAMPLE_COUNT && stats->slow_frame_count >= NVENC_SLOW_FRAME_SAMPLE_COUNT)
		return;
	if (stats->slow_frame_count < NVENC_SLOW_FRAME_SAMPLE_COUNT)
		stats->slow_frame_count++;
	for (size_t i = stats->slow_frame_count - 1; i > at; i--)
		stats->slow_frames[i] = stats->slow_frames[i - 1];
	stats->slow_frames[at] = *frame;
}

/* ------------------------------------------------------------------------- */
/* Bitstream Buffer                                                          */

static bool nv_bitstream_init(struct nvenc_data *enc, struct nv_bitstream *bs)
{
	NV_ENC_CREATE_BITSTREAM_BUFFER buf = {NV_ENC_CREATE_BITSTREAM_BUFFER_VER};
	memset(&bs->telemetry, 0, sizeof(bs->telemetry));

	if (NV_FAILED(nv.nvEncCreateBitstreamBuffer(enc->session, &buf))) {
		return false;
	}

	bs->ptr = buf.bitstreamBuffer;
	bs->input_surface_index = SIZE_MAX;
	bs->external_texture_index = SIZE_MAX;
	return true;
}

static bool nv_bitstream_free(struct nvenc_data *enc, struct nv_bitstream *bs)
{
#ifdef _WIN32
	/* Unregister and close the event before destroying its associated buffer. */
	if (bs->event_registered) {
		NV_ENC_EVENT_PARAMS params = {NV_ENC_EVENT_PARAMS_VER};
		params.completionEvent = bs->completion_event;
		NVENCSTATUS status = nv.nvEncUnregisterAsyncEvent(enc->session, &params);
		if (NV_FAILED(status)) {
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnregisterAsyncEvent");
			return false;
		}
		bs->event_registered = false;
	}
	if (bs->completion_event) {
		CloseHandle(bs->completion_event);
		bs->completion_event = NULL;
	}
#endif
	if (bs->ptr) {
		NVENCSTATUS status = nv.nvEncDestroyBitstreamBuffer(enc->session, bs->ptr);
		if (NV_FAILED(status)) {
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncDestroyBitstreamBuffer");
			return false;
		}
		bs->ptr = NULL;
	}
	return true;
}

/* ------------------------------------------------------------------------- */
/* Implementation                                                            */

static const char *h264_nvenc_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "NVIDIA NVENC H.264";
}

static const char *h264_nvenc_soft_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "NVIDIA NVENC H.264 (Fallback)";
}

#ifdef ENABLE_HEVC
static const char *hevc_nvenc_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "NVIDIA NVENC HEVC";
}

static const char *hevc_nvenc_soft_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "NVIDIA NVENC HEVC (Fallback)";
}
#endif

static const char *av1_nvenc_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "NVIDIA NVENC AV1";
}

static const char *av1_nvenc_soft_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "NVIDIA NVENC AV1 (Fallback)";
}

static inline bool nv_query_cap(struct nvenc_data *enc, NV_ENC_CAPS cap, int *value)
{
	if (!enc->session || !value)
		return false;

	NV_ENC_CAPS_PARAM param = {NV_ENC_CAPS_PARAM_VER};
	int queried_value = 0;

	param.capsToQuery = cap;
	if (NV_FAILED(nv.nvEncGetEncodeCaps(enc->session, enc->codec_guid, &param, &queried_value)))
		return false;

	*value = queried_value;
	return true;
}

static inline int nv_get_cap(struct nvenc_data *enc, NV_ENC_CAPS cap)
{
	int value = 0;
	return nv_query_cap(enc, cap, &value) ? value : -1;
}

static inline bool nv_has_cap(struct nvenc_data *enc, NV_ENC_CAPS cap)
{
	int value = 0;
	return nv_query_cap(enc, cap, &value) && value != 0;
}

static inline bool nv_supports_iterative_encoding(struct nvenc_data *enc)
{
	int iterative_encoding_supported = 0;
	return nv_query_cap(enc, NV_ENC_CAPS_DISABLE_ENC_STATE_ADVANCE, &iterative_encoding_supported) &&
	       iterative_encoding_supported != 0;
}

#ifdef NVENC_12_1_OR_LATER
static const char *nvenc_split_encode_mode_name(int64_t mode);
#endif

static void nvenc_log_session_configuration(struct nvenc_data *enc, const char *operation,
					    const NV_ENC_INITIALIZE_PARAMS *params)
{
	const int requested_device = (int)enc->props.device;
	int nvenc_device_index = requested_device;
	if (nvenc_device_index < 0 || nvenc_device_index >= num_encoder_devices())
		nvenc_device_index = 0;
	const int cuda_device_index = encoder_cuda_device_index(nvenc_device_index);
	const NV_ENC_CONFIG *config = params->encodeConfig;
	const int state_advance_cap = nv_get_cap(enc, NV_ENC_CAPS_DISABLE_ENC_STATE_ADVANCE);
	const int recon_surface_cap = nv_get_cap(enc, NV_ENC_CAPS_OUTPUT_RECON_SURFACE);
	const int frame_interval_p = config ? config->frameIntervalP : -1;
	const int rate_control_mode = config ? (int)config->rcParams.rateControlMode : -1;
	const int multipass_mode = config ? (int)config->rcParams.multiPass : -1;
	const int zero_reorder_delay = config ? (int)config->rcParams.zeroReorderDelay : -1;
	const unsigned int internal_lookahead = config ? config->rcParams.enableLookahead : 0;
	const unsigned int lookahead_depth = config ? config->rcParams.lookaheadDepth : 0;
	const int lookahead_level = config ? (int)config->rcParams.lookaheadLevel : -1;
	unsigned int external_lookahead = 0;
	const int requested_split_mode = (int)enc->props.split_encode;
#ifdef NVENC_12_1_OR_LATER
	if (config)
		external_lookahead = config->rcParams.enableExtLookahead;
	const int split_mode = (int)params->splitEncodeMode;
	const char *split_mode_name = nvenc_split_encode_mode_name(split_mode);
#else
	const int split_mode = -1;
	const char *split_mode_name = "unavailable";
#endif

	info("session %s configuration: session=%p codec=%s requested_nvenc_device=%d "
	     "selected_nvenc_device=%d cuda_device=%d initializeParamsVersion=0x%08X "
	     "preset=%s requestedTune=%s iterative_enabled=%s requestedSplitEncodeMode=%d "
	     "splitEncodeMode=%d (%s) "
	     "stateAdvanceCap=%d reconSurfaceCap=%d stateBufferCount=%u maxIterations=%u bframes=%d "
	     "frameIntervalP=%d enablePTD=%u enableOutputInVidmem=%u enableReconFrameOutput=%u "
	     "numStateBuffers=%u enableEncodeAsync=%u enableSubFrameWrite=%u enableWeightedPrediction=%u "
	     "rateControlMode=%d multipass=%d zeroReorderDelay=%d internalLookahead=%u externalLookahead=%u "
	     "lookaheadDepth=%u lookaheadLevel=%d tuningInfo=%d size=%ux%u",
	     operation, enc->session, get_codec_name(enc->codec), requested_device, nvenc_device_index,
	     cuda_device_index, params->version, enc->props.preset ? enc->props.preset : "(null)",
	     enc->props.tune ? enc->props.tune : "(null)", enc->iterative_enabled ? "true" : "false",
	     requested_split_mode, split_mode, split_mode_name, state_advance_cap, recon_surface_cap,
	     enc->iterative_state_buffer_count, enc->iterative_max_iterations, enc->props.bf,
	     frame_interval_p, params->enablePTD, params->enableOutputInVidmem, params->enableReconFrameOutput,
	     params->numStateBuffers, params->enableEncodeAsync, params->enableSubFrameWrite,
	     params->enableWeightedPrediction, rate_control_mode, multipass_mode, zero_reorder_delay,
	     internal_lookahead, external_lookahead, lookahead_depth, lookahead_level, (int)params->tuningInfo,
	     params->encodeWidth, params->encodeHeight);
}

static bool nvenc_apply_reconfigure(struct nvenc_data *enc, bool preserve_encoder_state)
{
	NV_ENC_RECONFIGURE_PARAMS params = {0};
	params.version = NV_ENC_RECONFIGURE_PARAMS_VER;
	params.reInitEncodeParams = enc->params;
	/*
	 * Preserve the original non-iterative behavior: reset rate control and
	 * force an IDR. Iterative mode waits for a candidate/output boundary and
	 * can update bitrate without resetting the reference chain or forcing IDR.
	 */
	params.resetEncoder = !preserve_encoder_state;
	params.forceIDR = !preserve_encoder_state;

	nvenc_log_session_configuration(enc, "reconfigure", &params.reInitEncodeParams);
	info("session reconfigure flags: resetEncoder=%u forceIDR=%u", params.resetEncoder, params.forceIDR);
	if (NV_FAILED(nv.nvEncReconfigureEncoder(enc->session, &params)))
		return false;

	enc->iterative_reconfigure_pending = false;
	return true;
}

static uint32_t nvenc_mibs_to_bps(double bitrate_mibs)
{
	/* The UI range is validated before conversion; use a wider intermediate
	 * so rounding the largest supported value cannot overflow uint32_t. */
	const uint64_t rounded_bps = (uint64_t)(bitrate_mibs * 8388608.0 + 0.5);
	return rounded_bps > UINT32_MAX ? UINT32_MAX : (uint32_t)rounded_bps;
}

static bool nvenc_validate_rate_control_settings(struct nvenc_data *enc, double bitrate_mibs, double max_bitrate_mibs,
						 int64_t target_quality)
{
	const bool cqvbr = astrcmpi(enc->props.rate_control, "CQVBR") == 0;
	const bool vbr = cqvbr || astrcmpi(enc->props.rate_control, "VBR") == 0;
	const double max_mbs = (double)UINT32_MAX / 8388608.0;
	const int64_t max_quality = enc->codec == CODEC_AV1 ? 63 : 51;

	if (!cqvbr && (!isfinite(bitrate_mibs) || bitrate_mibs < (double)50000.0 / 8388608.0 || bitrate_mibs > max_mbs)) {
		NV_FAIL(obs_module_text("BitrateInvalid"));
		return false;
	}
	if (vbr && (!isfinite(max_bitrate_mibs) || max_bitrate_mibs < 0.0 || max_bitrate_mibs > max_mbs)) {
		NV_FAIL(obs_module_text("MaxBitrateInvalid"));
		return false;
	}
	if (vbr && !cqvbr && max_bitrate_mibs != 0.0 && max_bitrate_mibs < bitrate_mibs) {
		NV_FAIL(obs_module_text("MaxBitrateBelowAverage"));
		return false;
	}
	if (cqvbr && (target_quality < 1 || target_quality > max_quality)) {
		NV_FAIL(obs_module_text("TargetQualityInvalid"));
		return false;
	}
	return true;
}

static bool nvenc_validate_rate_control_config(struct nvenc_data *enc)
{
	const NV_ENC_RC_PARAMS *rc = &enc->config.rcParams;
	const bool quality_mode = astrcmpi(enc->props.rate_control, "CQVBR") == 0 || rc->targetQuality != 0;
	const uint32_t max_quality = enc->codec == CODEC_AV1 ? 63U : 51U;

	if (rc->rateControlMode == NV_ENC_PARAMS_RC_VBR && quality_mode && rc->targetQuality > max_quality) {
		NV_FAIL(obs_module_text("TargetQualityInvalid"));
		return false;
	}

	if ((rc->rateControlMode == NV_ENC_PARAMS_RC_CBR ||
	     (rc->rateControlMode == NV_ENC_PARAMS_RC_VBR && !quality_mode)) &&
	    rc->averageBitRate == 0) {
		NV_FAIL(obs_module_text("BitrateInvalid"));
		return false;
	}
	if (rc->rateControlMode == NV_ENC_PARAMS_RC_VBR && !quality_mode && rc->maxBitRate != 0 &&
	    rc->maxBitRate < rc->averageBitRate) {
		NV_FAIL(obs_module_text("MaxBitrateBelowAverage"));
		return false;
	}
	return true;
}

static bool nvenc_update(void *data, obs_data_t *settings)
{
	struct nvenc_data *enc = data;

	/* Active changes are limited to rate-control bitrate and quality fields. */
	if (enc->can_change_bitrate) {
		const double bitrate_mibs = obs_data_get_double(settings, "bitrate_mibs");
		const double max_bitrate_mibs = obs_data_get_double(settings, "max_bitrate_mibs");
		const int64_t target_quality = obs_data_get_int(settings, "target_quality");
		const bool cqvbr = astrcmpi(enc->props.rate_control, "CQVBR") == 0;
		const bool vbr = enc->config.rcParams.rateControlMode == NV_ENC_PARAMS_RC_VBR;

		if (!nvenc_validate_rate_control_settings(enc, bitrate_mibs, max_bitrate_mibs, target_quality))
			return false;

		const struct nvenc_properties old_props = enc->props;
		const NV_ENC_CONFIG old_config = enc->config;
		enc->props.bitrate_mibs = bitrate_mibs;
		enc->props.max_bitrate_mibs = max_bitrate_mibs;
		enc->props.target_quality = target_quality;

		const uint32_t bitrate_bps = cqvbr ? 0U : nvenc_mibs_to_bps(bitrate_mibs);
		const uint32_t max_bitrate_bps =
			vbr && max_bitrate_mibs > 0.0 ? nvenc_mibs_to_bps(max_bitrate_mibs) : 0U;
		enc->config.rcParams.targetQuality = cqvbr ? (uint8_t)target_quality : 0;
		enc->config.rcParams.targetQualityLSB = 0;
		enc->config.rcParams.averageBitRate = bitrate_bps;
		enc->config.rcParams.maxBitRate = max_bitrate_bps;
		enc->config.rcParams.vbvBufferSize = cqvbr ? 0U : bitrate_bps;
		enc->config.rcParams.vbvInitialDelay = 0;

		/* Preserve advanced custom NVENC rate-control overrides on live updates. */
		if (!apply_user_args(enc) || !nvenc_validate_rate_control_config(enc)) {
			enc->props = old_props;
			enc->config = old_config;
			return false;
		}

		if (enc->iterative_enabled) {
			/*
			 * A rate-control reset invalidates the state selected by iterative
			 * candidates. Defer the reconfigure until all saved states and
			 * queued output buffers have been restored and drained.
			 */
			enc->iterative_reconfigure_pending = true;
		} else if (!nvenc_apply_reconfigure(enc, false)) {
			enc->props = old_props;
			enc->config = old_config;
			return false;
		}
	}
	return true;
}

static bool init_session(struct nvenc_data *enc)
{
	NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS params = {NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER};
	params.apiVersion = NVENCAPI_VERSION;
#ifdef _WIN32
	if (enc->non_texture) {
		params.device = enc->cu_ctx;
		params.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
	} else {
		params.device = enc->device;
		params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
	}
#else
	params.device = enc->cu_ctx;
	params.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
#endif

	if (NV_FAILED(nv.nvEncOpenEncodeSessionEx(&params, &enc->session))) {
		return false;
	}
	return true;
}

static NVENCSTATUS nvenc_encode_picture_once(struct nvenc_data *enc, NV_ENC_PIC_PARAMS *params)
{
	/* Normal frame submission must never sleep or retry on the OBS GPU thread. */
	nvenc_stat_increment(enc, &enc->pipeline_stats.encode_picture_attempts);
	return nv.nvEncEncodePicture(enc->session, params);
}

static NVENCSTATUS nvenc_encode_picture_retry(struct nvenc_data *enc, NV_ENC_PIC_PARAMS *params)
{
	/*
	 * Iterative flush is synchronous in libobs, but repeated driver-busy
	 * submissions belong on the iterative worker rather than the caller
	 * (which may be the UI/control thread). params remains valid because the
	 * caller waits for completion before returning from this function.
	 */
	if (!enc || !params || !enc->iterative_work_thread_started)
		return NV_ENC_ERR_ENCODER_BUSY;

	pthread_mutex_lock(&enc->iterative_work_mutex);
	while ((enc->iterative_encode_requested || enc->iterative_encode_in_progress ||
		enc->iterative_encode_complete) && !enc->iterative_work_stop)
		pthread_cond_wait(&enc->iterative_work_cond, &enc->iterative_work_mutex);

	if (enc->iterative_work_stop) {
		pthread_mutex_unlock(&enc->iterative_work_mutex);
		return NV_ENC_ERR_ENCODER_BUSY;
	}

	enc->iterative_encode_params = params;
	enc->iterative_encode_requested = true;
	pthread_cond_signal(&enc->iterative_work_cond);

	while (!enc->iterative_encode_complete && !enc->iterative_work_stop)
		pthread_cond_wait(&enc->iterative_work_cond, &enc->iterative_work_mutex);

	const NVENCSTATUS status = enc->iterative_encode_complete
					   ? enc->iterative_encode_status
					   : NV_ENC_ERR_ENCODER_BUSY;
	enc->iterative_encode_params = NULL;
	enc->iterative_encode_complete = false;
	pthread_cond_broadcast(&enc->iterative_work_cond);
	pthread_mutex_unlock(&enc->iterative_work_mutex);
	return status;
}

static bool nvenc_initialize_encoder(struct nvenc_data *enc)
{
	NVENCSTATUS status = nv.nvEncInitializeEncoder(enc->session, &enc->params);
	if (status == NV_ENC_SUCCESS)
		return true;

	if (!enc->async_enabled) {
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncInitializeEncoder");
		return false;
	}

	warn("NVENC asynchronous initialization is unavailable on this driver/device (status %s); retrying synchronously.",
	     nv_error_name(status));
	status = nv.nvEncDestroyEncoder(enc->session);
	if (NV_FAILED(status)) {
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncDestroyEncoder(async fallback)");
		return false;
	}
	enc->session = NULL;
	enc->async_enabled = false;
	enc->params.enableEncodeAsync = 0;

	if (!init_session(enc))
		return false;

	nvenc_log_session_configuration(enc, "initialize synchronous fallback", &enc->params);
	status = nv.nvEncInitializeEncoder(enc->session, &enc->params);
	if (NV_FAILED(status)) {
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncInitializeEncoder(synchronous fallback)");
		return false;
	}
	return true;
}

static void initialize_params(struct nvenc_data *enc, const GUID *nv_preset, NV_ENC_TUNING_INFO nv_tuning,
			      uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den)
{
	NV_ENC_INITIALIZE_PARAMS *params = &enc->params;
	memset(params, 0, sizeof(*params));
	params->version = NV_ENC_INITIALIZE_PARAMS_VER;
	params->encodeGUID = enc->codec_guid;
	params->presetGUID = *nv_preset;
	params->encodeWidth = width;
	params->encodeHeight = height;
	params->darWidth = width;
	params->darHeight = height;
	params->frameRateNum = fps_num;
	params->frameRateDen = fps_den;
	params->enableEncodeAsync = enc->async_enabled ? 1U : 0U;
	params->enablePTD = 1;
	params->encodeConfig = &enc->config;
	params->tuningInfo = nv_tuning;
#ifdef NVENC_12_1_OR_LATER
	const uint32_t implicit_split_min_height = enc->codec == CODEC_AV1 ? 2048U : 2112U;
	params->splitEncodeMode = enc->codec == CODEC_H264
				  ? NV_ENC_SPLIT_AUTO_MODE
				  : nvenc_effective_split_encode_mode(
					  enc->iterative_enabled, height, implicit_split_min_height,
					  (NV_ENC_SPLIT_ENCODE_MODE)enc->props.split_encode);
#endif
}

static inline GUID get_nv_preset(const char *preset2)
{
	if (astrcmpi(preset2, "p1") == 0) {
		return NV_ENC_PRESET_P1_GUID;
	} else if (astrcmpi(preset2, "p2") == 0) {
		return NV_ENC_PRESET_P2_GUID;
	} else if (astrcmpi(preset2, "p3") == 0) {
		return NV_ENC_PRESET_P3_GUID;
	} else if (astrcmpi(preset2, "p4") == 0) {
		return NV_ENC_PRESET_P4_GUID;
	} else if (astrcmpi(preset2, "p6") == 0) {
		return NV_ENC_PRESET_P6_GUID;
	} else if (astrcmpi(preset2, "p7") == 0) {
		return NV_ENC_PRESET_P7_GUID;
	} else {
		return NV_ENC_PRESET_P5_GUID;
	}
}

static inline NV_ENC_TUNING_INFO get_nv_tuning(const char *tuning)
{
	if (astrcmpi(tuning, "ll") == 0) {
		return NV_ENC_TUNING_INFO_LOW_LATENCY;
	} else if (astrcmpi(tuning, "ull") == 0) {
		return NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
#ifdef NVENC_12_2_OR_LATER
	} else if (astrcmpi(tuning, "uhq") == 0) {
		return NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY;
#endif
	} else {
		return NV_ENC_TUNING_INFO_HIGH_QUALITY;
	}
}

static inline NV_ENC_MULTI_PASS get_nv_multipass(const char *multipass)
{
	if (astrcmpi(multipass, "qres") == 0) {
		return NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
	} else if (astrcmpi(multipass, "fullres") == 0) {
		return NV_ENC_TWO_PASS_FULL_RESOLUTION;
	} else {
		return NV_ENC_MULTI_PASS_DISABLED;
	}
}

#ifdef NVENC_12_1_OR_LATER
static const char *nvenc_split_encode_mode_name(int64_t mode)
{
	switch (mode) {
	case NV_ENC_SPLIT_AUTO_MODE:
		return "Auto";
	case NV_ENC_SPLIT_AUTO_FORCED_MODE:
		return "Auto (forced)";
	case NV_ENC_SPLIT_TWO_FORCED_MODE:
		return "Two-way";
	case NV_ENC_SPLIT_THREE_FORCED_MODE:
		return "Three-way";
#ifdef NVENC_13_0_OR_LATER
	case NV_ENC_SPLIT_FOUR_FORCED_MODE:
		return "Four-way";
#endif
	case NV_ENC_SPLIT_DISABLE_MODE:
		return "Disabled";
	default:
		return "Invalid";
	}
}
#endif

static bool is_10_bit(const struct nvenc_data *enc)
{
	return enc->non_texture ? enc->in_format == VIDEO_FORMAT_P010
				: obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010);
}

static bool is_hdr(const enum video_colorspace space)
{
	return space == VIDEO_CS_2100_HLG || space == VIDEO_CS_2100_PQ;
}

/* NVENC inputPitch is a byte count; P010 rows contain two bytes per luma sample. */
static uint32_t nvenc_input_pitch(const struct nvenc_data *enc)
{
	return enc->cx * (is_10_bit(enc) ? 2U : 1U);
}


/* Return the specific reason an iterative configuration is invalid. */
static const char *nvenc_iterative_settings_error(const struct nvenc_data *enc)
{
	if (!enc || !enc->iterative_enabled)
		return NULL;

	if (astrcmpi(enc->props.rate_control, "lossless") == 0)
		return "IterativeLosslessConflict";
	if (enc->config.rcParams.enableLookahead)
		return "IterativeInternalLookaheadConflict";

	/* Iterative submissions that freeze encoder state require split encoding
	 * to be explicitly disabled in NV_ENC_INITIALIZE_PARAMS. */
	return NULL;
}

static bool init_encoder_base(struct nvenc_data *enc, obs_data_t *settings)
{
	UNUSED_PARAMETER(settings);

	uint32_t bitrate_bps = 0;
	uint32_t max_bitrate_bps = 0;
	int rc_lookahead = 0;

	bool cqvbr = astrcmpi(enc->props.rate_control, "CQVBR") == 0;
	bool vbr = cqvbr || astrcmpi(enc->props.rate_control, "VBR") == 0;
	bool lossless = strcmp(enc->props.rate_control, "lossless") == 0;
	bool cqp = strcmp(enc->props.rate_control, "CQP") == 0;

	if (!cqp && !lossless &&
	    !nvenc_validate_rate_control_settings(enc, enc->props.bitrate_mibs, enc->props.max_bitrate_mibs,
						   enc->props.target_quality))
		return false;
	if (!cqp && !lossless) {
		bitrate_bps = nvenc_mibs_to_bps(enc->props.bitrate_mibs);
		max_bitrate_bps = vbr && enc->props.max_bitrate_mibs > 0.0
					  ? nvenc_mibs_to_bps(enc->props.max_bitrate_mibs)
					  : 0U;
	}

	if (enc->iterative_enabled) {
		const int64_t maximum_iterations = enc->codec == CODEC_AV1 ? 32 : 16;
		if (!nvenc_iterative_settings_valid(enc->props.iterative_max_iterations, maximum_iterations,
						    enc->props.iterative_target_psnr)) {
			if (enc->props.iterative_max_iterations < 2 ||
			    enc->props.iterative_max_iterations > maximum_iterations)
				NV_FAIL(obs_module_text("IterativeIterationsInvalid"));
			else
				NV_FAIL(obs_module_text("IterativeTargetPSNRInvalid"));
			return false;
		}
	}

	if (lossless && !nv_has_cap(enc, NV_ENC_CAPS_SUPPORT_LOSSLESS_ENCODE)) {
		NV_FAIL(obs_module_text("LosslessUnsupported"));
		return false;
	}

	if (enc->iterative_enabled && lossless) {
		NV_FAIL(obs_module_text("IterativeLosslessConflict"));
		return false;
	}

	NVENCSTATUS err;

	video_t *video = obs_encoder_video(enc->encoder);
	const struct video_output_info *voi = video_output_get_info(video);

	enc->cx = obs_encoder_get_width(enc->encoder);
	enc->cy = obs_encoder_get_height(enc->encoder);

	/* -------------------------- */
	/* get preset                 */

	GUID nv_preset = get_nv_preset(enc->props.preset);
	NV_ENC_TUNING_INFO nv_tuning = get_nv_tuning(enc->props.tune);
	NV_ENC_MULTI_PASS nv_multipass = get_nv_multipass(enc->props.multipass);

	if (nv_tuning == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY && enc->codec == CODEC_H264) {
		warn("UHQ tuning is supported only for HEVC and AV1; using High Quality tuning for H.264.");
		nv_tuning = NV_ENC_TUNING_INFO_HIGH_QUALITY;
	}

	if (lossless) {
		nv_tuning = NV_ENC_TUNING_INFO_LOSSLESS;
		nv_multipass = NV_ENC_MULTI_PASS_DISABLED;
		enc->props.aq_mode = NVENC_AQ_DISABLED;
		enc->props.lookahead = false;
		enc->props.temporal_filter = false;
		enc->props.bframe_ref_mode = NV_ENC_BFRAME_REF_MODE_DISABLED;
		enc->props.cqp = 0;
		enc->props.rate_control = "Lossless";
	}

#ifdef NVENC_12_2_OR_LATER
	enc->uhq_tuning = nv_tuning == NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY;
#else
	enc->uhq_tuning = false;
#endif

	/* -------------------------- */
	/* get preset default config  */

	NV_ENC_PRESET_CONFIG preset_config = {0};
	preset_config.version = NV_ENC_PRESET_CONFIG_VER;
	preset_config.presetCfg.version = NV_ENC_CONFIG_VER;

	err = nv.nvEncGetEncodePresetConfigEx(enc->session, enc->codec_guid, nv_preset, nv_tuning, &preset_config);
	if (nv_failed(enc->encoder, err, __FUNCTION__, "nvEncGetEncodePresetConfig")) {
		return false;
	}

	/* -------------------------- */
	/* main configuration         */

	enc->config = preset_config.presetCfg;
	const bool preset_lookahead_enabled = enc->config.rcParams.enableLookahead != 0;
	const int preset_lookahead_depth = (int)enc->config.rcParams.lookaheadDepth;

	int keyint = (int)enc->props.keyint_sec * voi->fps_num / voi->fps_den;
	if (!obs_data_has_user_value(settings, "keyint_sec")) {
		get_user_arg_int(enc, "keyint", &keyint);
		get_user_arg_int(enc, "gopLength", &keyint);
	}

	uint32_t gop_size = keyint > 0 ? keyint : 250;

	NV_ENC_CONFIG *config = &enc->config;

	initialize_params(enc, &nv_preset, nv_tuning, voi->width, voi->height, voi->fps_num, voi->fps_den);

	config->gopLength = gop_size;
	if (enc->uhq_tuning) {
		/* UHQ selects a codec- and GPU-specific B-frame structure in the preset. */
		if (config->frameIntervalP <= 1) {
			NV_FAIL(obs_module_text("UHQPresetInvalid"));
			return false;
		}
		enc->props.bf = config->frameIntervalP - 1;
	} else if (enc->props.frame_interval_p_override >= 0) {
		const int legacy_frame_interval_p = (int)enc->props.frame_interval_p_override;
		/* frameIntervalP=0 is the SDK's I-only pattern; 1 is IPP. */
		config->frameIntervalP = legacy_frame_interval_p;
		enc->props.bf = legacy_frame_interval_p > 1 ? legacy_frame_interval_p - 1 : 0;
	} else {
		config->frameIntervalP = gop_size == 1 ? 0 : (int32_t)enc->props.bf + 1;
		if (gop_size == 1)
			enc->props.bf = 0;
	}

	if (enc->iterative_enabled) {
		if (!nv_supports_iterative_encoding(enc) || !nv_has_cap(enc, NV_ENC_CAPS_OUTPUT_RECON_SURFACE)) {
			NV_FAIL(obs_module_text("IterativeUnsupported"));
			return false;
		}
		if (enc->props.bf < 0 ||
		    !nvenc_iterative_state_budget_ok(enc->iterative_max_iterations, (uint32_t)enc->props.bf,
						    enc->iterative_state_buffer_count)) {
			NV_FAIL(obs_module_text("IterativeStateBuffersInsufficient"));
			return false;
		}

		/*
		 * PTD iterative encoding preserves the selected GOP structure. NVENC
		 * saves each candidate state independently while it reorders bitstream
		 * and reconstruction outputs into decode order. Reserve the SDK maximum
		 * state-buffer pool so B-frame reordering does not consume the user's
		 * per-frame candidate budget.
		 */
#ifdef NVENC_12_1_OR_LATER
		enc->params.numStateBuffers = enc->iterative_state_buffer_count;
		enc->params.enableReconFrameOutput = 1;
#endif
		/* Internal lookahead cannot be combined with iterative encoding. */
		config->rcParams.enableLookahead = 0;
		config->rcParams.qpMapMode = NV_ENC_QP_MAP_DELTA;
	}

	/* Look-ahead */

	const int max_bframes = nv_get_cap(enc, NV_ENC_CAPS_NUM_MAX_BFRAMES);
	if (enc->props.bf < 0 || enc->props.bf > max_bframes) {
		NV_FAIL(obs_module_text("BFramesUnsupported"));
		return false;
	}

	const bool lookahead_supported = nv_has_cap(enc, NV_ENC_CAPS_SUPPORT_LOOKAHEAD);
	const bool lookahead_requested =
		nvenc_lookahead_requested(enc->iterative_enabled, enc->uhq_tuning, preset_lookahead_enabled,
					  enc->props.lookahead, enc->props.temporal_filter);
	if (enc->uhq_tuning && !lookahead_requested) {
		NV_FAIL(obs_module_text("UHQPresetInvalid"));
		return false;
	}
	if (lookahead_requested && !lookahead_supported) {
		NV_FAIL(obs_module_text("LookAheadUnsupported"));
		return false;
	}
	bool lookahead = lookahead_requested;

	if (lookahead) {
		const int max_lookahead_depth = max(0, 31 - (int)enc->props.bf);
		rc_lookahead = enc->uhq_tuning ? preset_lookahead_depth : (int)enc->props.lookahead_depth;

		if (rc_lookahead < 1 || max_lookahead_depth < 1 ||
		    rc_lookahead > max_lookahead_depth) {
			if (enc->uhq_tuning) {
				NV_FAIL(obs_module_text("UHQPresetInvalid"));
				return false;
			}
			NV_FAIL(obs_module_text("LookAheadDepthInvalid"));
			return false;
		}
	}

	if (nvenc_iterative_uses_external_lookahead(enc->iterative_enabled, lookahead)) {
		/* SDK 13.1 requires external lookahead for iterative temporal filtering/level.
		 * HEVC iterative UHQ always takes this path when lookahead is required. */
		config->rcParams.enableLookahead = 0;
#ifdef NVENC_12_1_OR_LATER
		config->rcParams.enableExtLookahead = 1;
		config->rcParams.lookaheadDepth = (uint32_t)rc_lookahead;
		enc->iterative_external_lookahead = true;
#else
		NV_FAIL("Iterative external lookahead requires NVENC SDK 12.1 or later.");
		return false;
#endif
	} else if (enc->iterative_enabled) {
		config->rcParams.enableLookahead = 0;
#ifdef NVENC_12_1_OR_LATER
		config->rcParams.enableExtLookahead = 0;
#endif
		enc->iterative_external_lookahead = false;
	}

	const char *iterative_settings_error = nvenc_iterative_settings_error(enc);
	if (iterative_settings_error) {
		NV_FAIL(obs_module_text(iterative_settings_error));
		return false;
	}

	/*
	 * Normal recording uses asynchronous completion, but its bitstream ring
	 * must still absorb short driver/worker service-time outliers without
	 * immediately applying submission backpressure to the GPU lane. The recent
	 * 4K60 run reached a 14-request submission queue while the five-slot ring
	 * was full. Keep at least sixteen normal-mode slots; the ring remains
	 * bounded by 64, and iterative mode retains its separate sizing policy.
	 */
	int buf_count = enc->iterative_enabled ? max(4, config->frameIntervalP * 4)
					       : max(16, config->frameIntervalP + 3);
	if (lookahead)
		buf_count = max(buf_count, config->frameIntervalP + rc_lookahead + EXTRA_BUFFERS);

	buf_count = min(64, buf_count);
	enc->buf_count = (uint32_t)buf_count;
	/*
	 * Each accepted NVENC picture retains its input surface until completion.
	 * Match the normal-mode staging pool to the configured bitstream ring:
	 * this supports the full lookahead/reorder depth without allocating a
	 * second, redundant set of full-resolution GPU surfaces.
	 */
	enc->input_surface_count = enc->buf_count;
	if (!enc->iterative_enabled)
		da_reserve(enc->submit_queue, enc->input_surface_count);

	if (lookahead) {
		if (!enc->uhq_tuning) {
			/* Iterative mode configured external lookahead above. Do not
			 * re-enable the incompatible internal lookahead path here. */
			if (!enc->iterative_enabled)
				config->rcParams.enableLookahead = 1;
			config->rcParams.lookaheadDepth = rc_lookahead;
#ifdef NVENC_12_2_OR_LATER
			if (enc->props.lookahead || (enc->iterative_enabled && enc->props.temporal_filter)) {
				const int requested_level = (int)enc->props.lookahead_level;
				const int max_level = nv_get_cap(enc, NV_ENC_CAPS_SUPPORT_LOOKAHEAD_LEVEL);
				if (requested_level < NV_ENC_LOOKAHEAD_LEVEL_0 ||
				    requested_level > NV_ENC_LOOKAHEAD_LEVEL_3 || requested_level > max_level) {
					NV_FAIL(obs_module_text("LookAheadLevelUnsupported"));
					return false;
				}
				config->rcParams.lookaheadLevel = (NV_ENC_LOOKAHEAD_LEVEL)requested_level;
			}
#endif
			config->rcParams.disableIadapt = 0;
			config->rcParams.disableBadapt = 0;
		} else {
#ifdef NVENC_12_2_OR_LATER
			const int preset_level = (int)config->rcParams.lookaheadLevel;
			const int max_level = nv_get_cap(enc, NV_ENC_CAPS_SUPPORT_LOOKAHEAD_LEVEL);
			if (preset_level < NV_ENC_LOOKAHEAD_LEVEL_0 ||
			    preset_level > NV_ENC_LOOKAHEAD_LEVEL_3 || preset_level > max_level) {
				NV_FAIL(obs_module_text("LookAheadLevelUnsupported"));
				return false;
			}
#else
			NV_FAIL(obs_module_text("UHQPresetInvalid"));
			return false;
#endif
		}
	} else if (!enc->uhq_tuning) {
		config->rcParams.enableLookahead = 0;
	}

	if (enc->uhq_tuning) {
		/* UHQ uses a fixed GOP structure with no adaptive I/B-frame decisions. */
		config->rcParams.disableIadapt = 1;
		config->rcParams.disableBadapt = 1;
	} else {
		config->rcParams.disableIadapt = enc->props.disable_scenecut;
	}

	/* Spatial and Temporal AQ are alternatives, not simultaneous switches. */
	config->rcParams.enableAQ = 0;
	config->rcParams.enableTemporalAQ = 0;
	switch (enc->props.aq_mode) {
	case NVENC_AQ_DISABLED:
		break;
	case NVENC_AQ_SPATIAL:
		if (enc->props.aq_strength < 1 || enc->props.aq_strength > 15) {
			NV_FAIL(obs_module_text("AQStrengthInvalid"));
			return false;
		}
		config->rcParams.enableAQ = 1;
		config->rcParams.aqStrength = (uint32_t)enc->props.aq_strength;
		break;
	case NVENC_AQ_TEMPORAL:
		if (!nv_has_cap(enc, NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ)) {
			NV_FAIL(obs_module_text("TemporalAQUnsupported"));
			return false;
		}
		config->rcParams.enableTemporalAQ = 1;
		break;
	default:
		NV_FAIL(obs_module_text("AQModeInvalid"));
		return false;
	}

	/* -------------------------- */
	/* rate control               */

	enc->can_change_bitrate = nv_has_cap(enc, NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE);

	config->rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
	config->rcParams.averageBitRate = bitrate_bps;
	config->rcParams.maxBitRate = max_bitrate_bps;
	config->rcParams.vbvBufferSize = bitrate_bps;
	config->rcParams.vbvInitialDelay = 0;

	if (cqp || lossless) {
		int cqp_val = enc->codec == CODEC_AV1 ? (int)enc->props.cqp * 4 : (int)enc->props.cqp;

		config->rcParams.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
		config->rcParams.constQP.qpInterP = cqp_val;
		config->rcParams.constQP.qpInterB = cqp_val;
		config->rcParams.constQP.qpIntra = cqp_val;
		enc->can_change_bitrate = false;

		/* CQP/lossless do not use bitrate-based rate control fields. */
		config->rcParams.averageBitRate = 0;
		config->rcParams.maxBitRate = 0;
		config->rcParams.vbvBufferSize = 0;
		config->rcParams.vbvInitialDelay = 0;
		config->rcParams.targetQuality = 0;
		config->rcParams.targetQualityLSB = 0;

		bitrate_bps = 0;
		max_bitrate_bps = 0;

	} else if (!vbr) { /* CBR by default */
		config->rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
	} else if (cqvbr) {
		config->rcParams.targetQuality = (uint8_t)enc->props.target_quality;
		config->rcParams.averageBitRate = 0;
		config->rcParams.vbvBufferSize = 0;
		config->rcParams.vbvInitialDelay = 0;
	}

	const int supported_rate_control_modes = nv_get_cap(enc, NV_ENC_CAPS_SUPPORTED_RATECONTROL_MODES);
	if (!nvenc_rate_control_mode_supported(supported_rate_control_modes,
					       config->rcParams.rateControlMode)) {
		NV_FAIL(obs_module_text("RateControlModeUnsupported"));
		return false;
	}

	config->rcParams.multiPass = nv_multipass;
	config->rcParams.qpMapMode = NV_ENC_QP_MAP_DELTA;

#ifdef NVENC_12_1_OR_LATER
	if (enc->codec != CODEC_H264) {
		const NV_ENC_SPLIT_ENCODE_MODE split_mode = (NV_ENC_SPLIT_ENCODE_MODE)enc->props.split_encode;
		switch (split_mode) {
		case NV_ENC_SPLIT_AUTO_MODE:
		case NV_ENC_SPLIT_AUTO_FORCED_MODE:
		case NV_ENC_SPLIT_TWO_FORCED_MODE:
		case NV_ENC_SPLIT_THREE_FORCED_MODE:
		case NV_ENC_SPLIT_FOUR_FORCED_MODE:
		case NV_ENC_SPLIT_DISABLE_MODE:
			break;
		default:
			NV_FAIL(obs_module_text("SplitEncodeInsufficientEngines"));
			return false;
		}

		/* The SDK explicitly falls back to the available engine count for
		 * forced strip modes. Only require a usable engine, not one per strip. */
		if (split_mode != NV_ENC_SPLIT_AUTO_MODE && split_mode != NV_ENC_SPLIT_DISABLE_MODE) {
			const int available_engines = nv_get_cap(enc, NV_ENC_CAPS_NUM_ENCODER_ENGINES);
			if (available_engines < 1 || has_broken_split_encoding()) {
				NV_FAIL(obs_module_text("SplitEncodeInsufficientEngines"));
				return false;
			}
		}
	}
#endif

	/* -------------------------- */
	/* log settings	              */

	struct dstr log = {0};

	dstr_catf(&log, "\tcodec:        %s\n", get_codec_name(enc->codec));
	dstr_catf(&log, "\trate_control: %s\n", enc->props.rate_control);

	if (bitrate_bps && !cqvbr)
		dstr_catf(&log, "\tbitrate:      %.3f MiB/s\n", enc->props.bitrate_mibs);
	if (vbr) {
		if (max_bitrate_bps)
			dstr_catf(&log, "\tmax_bitrate:  %.3f MiB/s\n", enc->props.max_bitrate_mibs);
		else
			dstr_cat(&log, "\tmax_bitrate:  automatic (NVENC default)\n");
	}
	if (cqp)
		dstr_catf(&log, "\tcqp:          %ld\n", enc->props.cqp);
	if (cqvbr) {
		dstr_catf(&log, "\tcq:           %ld\n", enc->props.target_quality);
	}

	dstr_catf(&log, "\tkeyint:       %d\n", gop_size);
	dstr_catf(&log, "\tpreset:       %s\n", enc->props.preset);
	dstr_catf(&log, "\ttuning:       %s\n", enc->props.tune);
	dstr_catf(&log, "\tmultipass:    %s\n", enc->props.multipass);
	dstr_catf(&log, "\tprofile:      %s\n", enc->props.profile);
	dstr_catf(&log, "\twidth:        %d\n", enc->cx);
	dstr_catf(&log, "\theight:       %d\n", enc->cy);
	dstr_catf(&log, "\tb-frames:     %ld\n", enc->props.bf);
	dstr_catf(&log, "\tlookahead:    %s (%d frames, level %d)\n", lookahead ? "true" : "false",
		  config->rcParams.lookaheadDepth,
		  (int)config->rcParams.lookaheadLevel);
	dstr_catf(&log, "\taq:           %s\n",
		  enc->props.aq_mode == NVENC_AQ_SPATIAL ? "spatial" :
		  (enc->props.aq_mode == NVENC_AQ_TEMPORAL ? "temporal" : "disabled"));

#ifdef NVENC_12_1_OR_LATER
	dstr_catf(&log, "\tsplit encode: %s (%d)\n",
		  nvenc_split_encode_mode_name(enc->params.splitEncodeMode), (int)enc->params.splitEncodeMode);
#endif
	dstr_catf(&log, "\titerative search: %s\n", enc->iterative_enabled ? "enabled" : "disabled");
	if (enc->props.opts.count)
		dstr_catf(&log, "\tuser opts:    %s\n", enc->props.opts_str);

	info("settings:\n%s", log.array);
	dstr_free(&log);

	return true;
}

static bool validate_codec_options(struct nvenc_data *enc)
{
#ifdef NVENC_12_1_OR_LATER
	if (enc->iterative_enabled && enc->codec != CODEC_H264) {
		const uint32_t implicit_split_min_height = enc->codec == CODEC_AV1 ? 2048U : 2112U;
		const NV_ENC_SPLIT_ENCODE_MODE effective_mode = nvenc_effective_split_encode_mode(
			true, enc->cy, implicit_split_min_height,
			(NV_ENC_SPLIT_ENCODE_MODE)enc->props.split_encode);
		if (enc->params.splitEncodeMode != effective_mode) {
			warn("Correcting split encoding mode for iterative search: requested=%d effective=%d.",
			     (int)enc->props.split_encode, (int)effective_mode);
			enc->params.splitEncodeMode = effective_mode;
		}
	}
#endif

	NV_ENC_BFRAME_REF_MODE bframe_ref_mode;
	NV_ENC_TEMPORAL_FILTER_LEVEL temporal_filter_level;
	NV_ENC_CONFIG *config = &enc->config;

	switch (enc->codec) {
	case CODEC_H264:
		bframe_ref_mode = enc->config.encodeCodecConfig.h264Config.useBFramesAsRef;
		temporal_filter_level = enc->config.encodeCodecConfig.h264Config.tfLevel;
		break;
	case CODEC_HEVC:
		bframe_ref_mode = enc->config.encodeCodecConfig.hevcConfig.useBFramesAsRef;
		temporal_filter_level = enc->config.encodeCodecConfig.hevcConfig.tfLevel;
		break;
	case CODEC_AV1:
		bframe_ref_mode = enc->config.encodeCodecConfig.av1Config.useBFramesAsRef;
		temporal_filter_level = enc->config.encodeCodecConfig.av1Config.tfLevel;
		break;
	default:
		return false;
	}

	if (bframe_ref_mode != NV_ENC_BFRAME_REF_MODE_DISABLED) {
		if (bframe_ref_mode != NV_ENC_BFRAME_REF_MODE_EACH &&
		    bframe_ref_mode != NV_ENC_BFRAME_REF_MODE_MIDDLE &&
		    bframe_ref_mode != NV_ENC_BFRAME_REF_MODE_HIERARCHICAL) {
			NV_FAIL(obs_module_text("BFrameRefUnsupported"));
			return false;
		}

		const int supported_ref_modes = nv_get_cap(enc, NV_ENC_CAPS_SUPPORT_BFRAME_REF_MODE);
		if (supported_ref_modes < 0 || (supported_ref_modes & (int)bframe_ref_mode) != (int)bframe_ref_mode) {
			NV_FAIL(obs_module_text("BFrameRefUnsupported"));
			return false;
		}
		if (!nvenc_bframe_reference_mode_valid(config->frameIntervalP - 1, (int)bframe_ref_mode)) {
			NV_FAIL(obs_module_text("BFrameRefRequiresBFrames"));
			return false;
		}
	}

	if (temporal_filter_level != NV_ENC_TEMPORAL_FILTER_LEVEL_0) {
		if (temporal_filter_level != NV_ENC_TEMPORAL_FILTER_LEVEL_4 ||
		    !nv_has_cap(enc, NV_ENC_CAPS_SUPPORT_TEMPORAL_FILTER)) {
			NV_FAIL(obs_module_text("TemporalFilterUnsupported"));
			return false;
		}

		bool iterative_external_lookahead = false;
#ifdef NVENC_12_1_OR_LATER
		iterative_external_lookahead = enc->iterative_enabled && enc->params.enablePTD &&
					       enc->iterative_external_lookahead &&
					       config->rcParams.enableExtLookahead &&
					       !config->rcParams.enableLookahead;
#endif
		/* Conventional temporal filtering requires the legacy B-frame
		 * structure. SDK 12.1+ explicitly supports it with iterative PTD
		 * when external lookahead is enabled, including IP-only coding. */
		if (!nvenc_temporal_filter_bframes_valid(iterative_external_lookahead,
							 config->frameIntervalP - 1,
							 config->rcParams.zeroReorderDelay)) {
			NV_FAIL(obs_module_text("TemporalFilterRequiresBFrames"));
			return false;
		}
	}

	if (enc->uhq_tuning &&
	    config->frameIntervalP - 1 > nv_get_cap(enc, NV_ENC_CAPS_NUM_MAX_BFRAMES)) {
		NV_FAIL(obs_module_text("UHQPresetInvalid"));
		return false;
	}

	bool uhq_lookahead_enabled = config->rcParams.enableLookahead != 0;
#ifdef NVENC_12_1_OR_LATER
	if (enc->iterative_enabled && enc->iterative_external_lookahead)
		uhq_lookahead_enabled = uhq_lookahead_enabled || config->rcParams.enableExtLookahead != 0;
#endif

	if (enc->uhq_tuning &&
	    (!uhq_lookahead_enabled || temporal_filter_level != NV_ENC_TEMPORAL_FILTER_LEVEL_4 ||
	     !config->rcParams.disableIadapt || !config->rcParams.disableBadapt)) {
		NV_FAIL(obs_module_text("UHQPresetInvalid"));
		return false;
	}

	if (bframe_ref_mode == NV_ENC_BFRAME_REF_MODE_HIERARCHICAL) {
		if (enc->codec != CODEC_AV1) {
			NV_FAIL(obs_module_text("HierarchicalBFrameCodecUnsupported"));
			return false;
		}

		if (!nvenc_av1_hierarchical_bframes_valid((int)enc->props.bf,
							  nv_get_cap(enc, NV_ENC_CAPS_NUM_MAX_BFRAMES))) {
			NV_FAIL(obs_module_text("HierarchicalBFrameCountInvalid"), (long long)enc->props.bf);
			return false;
		}

		if (enc->params.enablePTD != 1) {
			NV_FAIL(obs_module_text("HierarchicalBFramePTDRequired"));
			return false;
		}

		bool lookahead_enabled = config->rcParams.enableLookahead != 0;
#ifdef NVENC_12_1_OR_LATER
		lookahead_enabled = lookahead_enabled || config->rcParams.enableExtLookahead != 0;
#endif
		if (!nvenc_av1_hierarchical_lookahead_valid(lookahead_enabled,
								  (int)config->rcParams.lookaheadLevel)) {
			NV_FAIL(obs_module_text("HierarchicalBFrameLookaheadLevelInvalid"));
			return false;
		}

		if (!nvenc_av1_hierarchical_multipass_valid((int)config->rcParams.multiPass)) {
			NV_FAIL(obs_module_text("HierarchicalBFrameMultipassInvalid"));
			return false;
		}

#ifdef NVENC_12_1_OR_LATER
		if (!nvenc_av1_hierarchical_split_mode_valid((int)enc->params.splitEncodeMode)) {
			NV_FAIL(obs_module_text("HierarchicalBFrameSplitModeInvalid"));
			return false;
		}
#endif

		/* The SDK requires both adaptive decisions disabled for this mode. */
		if (lookahead_enabled &&
		    (!config->rcParams.disableIadapt || !config->rcParams.disableBadapt)) {
			warn("Disabling adaptive I/B-frame decisions for hierarchical B-frame references.");
		}
		config->rcParams.disableIadapt = 1;
		config->rcParams.disableBadapt = 1;
	}

	enc->props.bframe_ref_mode = bframe_ref_mode;
	enc->props.temporal_filter = temporal_filter_level != NV_ENC_TEMPORAL_FILTER_LEVEL_0;

	info("final codec options:\n"
	     "\tb-frame reference mode: %d\n"
	     "\ttemporal filter: %s (level %d)",
	     (int)bframe_ref_mode,
	     enc->props.temporal_filter ? "enabled" : "disabled",
	     (int)temporal_filter_level);
	return true;
}

static bool init_encoder_h264(struct nvenc_data *enc, obs_data_t *settings)
{
	bool lossless = strcmp(enc->props.rate_control, "lossless") == 0;

	if (!init_encoder_base(enc, settings)) {
		return false;
	}

	NV_ENC_CONFIG *config = &enc->config;
	NV_ENC_CONFIG_H264 *h264_config = &config->encodeCodecConfig.h264Config;
	NV_ENC_CONFIG_H264_VUI_PARAMETERS *vui_params = &h264_config->h264VUIParameters;

	video_t *video = obs_encoder_video(enc->encoder);
	const struct video_output_info *voi = video_output_get_info(video);

	if (enc->props.repeat_headers) {
		h264_config->repeatSPSPPS = 1;
		h264_config->disableSPSPPS = 0;
		h264_config->outputAUD = 1;
	}

	h264_config->idrPeriod = config->gopLength;

	h264_config->sliceMode = 3;
	h264_config->sliceModeData = 1;

	if (!enc->uhq_tuning) {
		h264_config->useBFramesAsRef = (NV_ENC_BFRAME_REF_MODE)enc->props.bframe_ref_mode;
	}
	if (!enc->uhq_tuning && (enc->iterative_enabled || enc->props.temporal_filter))
		h264_config->tfLevel = enc->props.temporal_filter ? NV_ENC_TEMPORAL_FILTER_LEVEL_4
							     : NV_ENC_TEMPORAL_FILTER_LEVEL_0;

	/* Enable CBR padding */
	if (config->rcParams.rateControlMode == NV_ENC_PARAMS_RC_CBR)
		h264_config->enableFillerDataInsertion = 1;

	vui_params->videoSignalTypePresentFlag = 1;
	vui_params->videoFullRangeFlag = (voi->range == VIDEO_RANGE_FULL);
	vui_params->colourDescriptionPresentFlag = 1;

	switch (voi->colorspace) {
	case VIDEO_CS_601:
		vui_params->colourPrimaries = 6;
		vui_params->transferCharacteristics = 6;
		vui_params->colourMatrix = 6;
		break;
	case VIDEO_CS_DEFAULT:
	case VIDEO_CS_709:
		vui_params->colourPrimaries = 1;
		vui_params->transferCharacteristics = 1;
		vui_params->colourMatrix = 1;
		break;
	case VIDEO_CS_SRGB:
		vui_params->colourPrimaries = 1;
		vui_params->transferCharacteristics = 13;
		vui_params->colourMatrix = 1;
		break;
	default:
		break;
	}

	if (lossless) {
		h264_config->qpPrimeYZeroTransformBypassFlag = 1;
	} else if (strcmp(enc->props.rate_control, "CBR") == 0) { /* CBR */
		h264_config->outputBufferingPeriodSEI = 1;
	}

	h264_config->outputPictureTimingSEI = 1;

	/* -------------------------- */
	/* profile                    */

	if (enc->in_format == VIDEO_FORMAT_I444) {
		config->profileGUID = NV_ENC_H264_PROFILE_HIGH_444_GUID;
		h264_config->chromaFormatIDC = 3;
#ifdef NVENC_13_0_OR_LATER
	} else if (astrcmpi(enc->props.profile, "high10") == 0) {
		config->profileGUID = NV_ENC_H264_PROFILE_HIGH_10_GUID;
	} else if (is_10_bit(enc)) {
		warn("Forcing high10 for P010");
		config->profileGUID = NV_ENC_H264_PROFILE_HIGH_10_GUID;
#endif
	} else if (astrcmpi(enc->props.profile, "main") == 0) {
		config->profileGUID = NV_ENC_H264_PROFILE_MAIN_GUID;
	} else if (astrcmpi(enc->props.profile, "baseline") == 0) {
		config->profileGUID = NV_ENC_H264_PROFILE_BASELINE_GUID;
	} else if (!lossless) {
		config->profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
	}

#ifdef NVENC_13_0_OR_LATER
	/* Note: Only supported on Blackwell! */
	h264_config->inputBitDepth = is_10_bit(enc) ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
	h264_config->outputBitDepth = memcmp(&config->profileGUID, &NV_ENC_H264_PROFILE_HIGH_10_GUID, sizeof(GUID)) == 0
					      ? NV_ENC_BIT_DEPTH_10
					      : NV_ENC_BIT_DEPTH_8;
#endif

	if (!apply_user_args(enc)) {
		obs_encoder_set_last_error(enc->encoder, obs_module_text("Opts.Invalid"));
		return false;
	}
	if (!nvenc_validate_rate_control_config(enc))
		return false;
	if (!validate_codec_options(enc))
		return false;

	nvenc_log_session_configuration(enc, "initialize", &enc->params);
	if (!nvenc_initialize_encoder(enc))
		return false;

	return true;
}

static bool init_encoder_hevc(struct nvenc_data *enc, obs_data_t *settings)
{
	if (!init_encoder_base(enc, settings)) {
		return false;
	}

	NV_ENC_CONFIG *config = &enc->config;
	NV_ENC_CONFIG_HEVC *hevc_config = &config->encodeCodecConfig.hevcConfig;
	NV_ENC_CONFIG_HEVC_VUI_PARAMETERS *vui_params = &hevc_config->hevcVUIParameters;

	video_t *video = obs_encoder_video(enc->encoder);
	const struct video_output_info *voi = video_output_get_info(video);

	if (enc->props.repeat_headers) {
		hevc_config->repeatSPSPPS = 1;
		hevc_config->disableSPSPPS = 0;
		hevc_config->outputAUD = 1;
	}

	hevc_config->idrPeriod = config->gopLength;

	hevc_config->sliceMode = 3;
	hevc_config->sliceModeData = 1;

	/*
	 * Preserve the UHQ preset's selected B-reference structure. For other
	 * tunings, apply the user's requested mode; iterative PTD uses the same
	 * frameIdxDisplay and state-buffer ordering as ordinary PTD submissions.
	 */
	if (!enc->uhq_tuning)
		hevc_config->useBFramesAsRef = (NV_ENC_BFRAME_REF_MODE)enc->props.bframe_ref_mode;
	if (!enc->uhq_tuning && (enc->iterative_enabled || enc->props.temporal_filter))
		hevc_config->tfLevel = enc->props.temporal_filter ? NV_ENC_TEMPORAL_FILTER_LEVEL_4
							      : NV_ENC_TEMPORAL_FILTER_LEVEL_0;

	/* Enable CBR padding */
	if (config->rcParams.rateControlMode == NV_ENC_PARAMS_RC_CBR)
		hevc_config->enableFillerDataInsertion = 1;

	vui_params->videoSignalTypePresentFlag = 1;
	vui_params->videoFullRangeFlag = (voi->range == VIDEO_RANGE_FULL);
	vui_params->colourDescriptionPresentFlag = 1;

	switch (voi->colorspace) {
	case VIDEO_CS_601:
		vui_params->colourPrimaries = 6;
		vui_params->transferCharacteristics = 6;
		vui_params->colourMatrix = 6;
		break;
	case VIDEO_CS_DEFAULT:
	case VIDEO_CS_709:
		vui_params->colourPrimaries = 1;
		vui_params->transferCharacteristics = 1;
		vui_params->colourMatrix = 1;
		break;
	case VIDEO_CS_SRGB:
		vui_params->colourPrimaries = 1;
		vui_params->transferCharacteristics = 13;
		vui_params->colourMatrix = 1;
		break;
	case VIDEO_CS_2100_PQ:
		vui_params->colourPrimaries = 9;
		vui_params->transferCharacteristics = 16;
		vui_params->colourMatrix = 9;
		vui_params->chromaSampleLocationFlag = 1;
		vui_params->chromaSampleLocationTop = 2;
		vui_params->chromaSampleLocationBot = 2;
		break;
	case VIDEO_CS_2100_HLG:
		vui_params->colourPrimaries = 9;
		vui_params->transferCharacteristics = 18;
		vui_params->colourMatrix = 9;
		vui_params->chromaSampleLocationFlag = 1;
		vui_params->chromaSampleLocationTop = 2;
		vui_params->chromaSampleLocationBot = 2;
	}

	if (astrcmpi(enc->props.rate_control, "cbr") == 0) {
		hevc_config->outputBufferingPeriodSEI = 1;
	}

	hevc_config->outputPictureTimingSEI = 1;

	/* -------------------------- */
	/* profile                    */

	bool profile_is_10bpc = false;

	if (enc->in_format == VIDEO_FORMAT_I444) {
		config->profileGUID = NV_ENC_HEVC_PROFILE_FREXT_GUID;
		hevc_config->chromaFormatIDC = 3;
	} else if (astrcmpi(enc->props.profile, "main10") == 0) {
		config->profileGUID = NV_ENC_HEVC_PROFILE_MAIN10_GUID;
		profile_is_10bpc = true;
	} else if (is_10_bit(enc)) {
		warn("Forcing main10 for P010");
		config->profileGUID = NV_ENC_HEVC_PROFILE_MAIN10_GUID;
		profile_is_10bpc = true;
	} else {
		config->profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
	}

#ifndef NVENC_12_2_OR_LATER
	hevc_config->pixelBitDepthMinus8 = is_10_bit(enc) ? 2 : 0;
#else
	hevc_config->inputBitDepth = is_10_bit(enc) ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
	hevc_config->outputBitDepth = profile_is_10bpc ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
#endif

#ifdef NVENC_13_0_OR_LATER
	if (is_10_bit(enc) && is_hdr(voi->colorspace)) {
		hevc_config->outputMasteringDisplay = 1;
		hevc_config->outputMaxCll = 1;
	}
#endif

	if (!apply_user_args(enc)) {
		obs_encoder_set_last_error(enc->encoder, obs_module_text("Opts.Invalid"));
		return false;
	}
	if (!nvenc_validate_rate_control_config(enc))
		return false;
	if (!validate_codec_options(enc))
		return false;

	nvenc_log_session_configuration(enc, "initialize", &enc->params);
	if (!nvenc_initialize_encoder(enc))
		return false;

	return true;
}

static bool init_encoder_av1(struct nvenc_data *enc, obs_data_t *settings)
{
	if (!init_encoder_base(enc, settings)) {
		return false;
	}

	NV_ENC_CONFIG *config = &enc->config;
	NV_ENC_CONFIG_AV1 *av1_config = &config->encodeCodecConfig.av1Config;

	video_t *video = obs_encoder_video(enc->encoder);
	const struct video_output_info *voi = video_output_get_info(video);

	av1_config->idrPeriod = config->gopLength;

	if (!enc->uhq_tuning)
		av1_config->useBFramesAsRef = (NV_ENC_BFRAME_REF_MODE)enc->props.bframe_ref_mode;
	if (!enc->uhq_tuning && (enc->iterative_enabled || enc->props.temporal_filter))
		av1_config->tfLevel = enc->props.temporal_filter ? NV_ENC_TEMPORAL_FILTER_LEVEL_4
							    : NV_ENC_TEMPORAL_FILTER_LEVEL_0;

	av1_config->colorRange = (voi->range == VIDEO_RANGE_FULL);

	/* Enable CBR padding */
	if (config->rcParams.rateControlMode == NV_ENC_PARAMS_RC_CBR)
		av1_config->enableBitstreamPadding = 1;

#define PIXELCOUNT_4K (3840 * 2160)

	/* If size is 4K+, set tiles to 2 uniform columns. */
	if ((voi->width * voi->height) >= PIXELCOUNT_4K)
		av1_config->numTileColumns = 2;

	switch (voi->colorspace) {
	case VIDEO_CS_601:
		av1_config->colorPrimaries = 6;
		av1_config->transferCharacteristics = 6;
		av1_config->matrixCoefficients = 6;
		break;
	case VIDEO_CS_DEFAULT:
	case VIDEO_CS_709:
		av1_config->colorPrimaries = 1;
		av1_config->transferCharacteristics = 1;
		av1_config->matrixCoefficients = 1;
		break;
	case VIDEO_CS_SRGB:
		av1_config->colorPrimaries = 1;
		av1_config->transferCharacteristics = 13;
		av1_config->matrixCoefficients = 1;
		break;
	case VIDEO_CS_2100_PQ:
		av1_config->colorPrimaries = 9;
		av1_config->transferCharacteristics = 16;
		av1_config->matrixCoefficients = 9;
		break;
	case VIDEO_CS_2100_HLG:
		av1_config->colorPrimaries = 9;
		av1_config->transferCharacteristics = 18;
		av1_config->matrixCoefficients = 9;
	}

	/* -------------------------- */
	/* profile                    */

	config->profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
	av1_config->tier = NV_ENC_TIER_AV1_0;

	av1_config->level = NV_ENC_LEVEL_AV1_AUTOSELECT;
	av1_config->chromaFormatIDC = 1;
#ifndef NVENC_12_2_OR_LATER
	av1_config->pixelBitDepthMinus8 = is_10_bit(enc) ? 2 : 0;
	av1_config->inputPixelBitDepthMinus8 = av1_config->pixelBitDepthMinus8;
#else
	av1_config->inputBitDepth = is_10_bit(enc) ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
	av1_config->outputBitDepth = av1_config->inputBitDepth;
#endif
	/* Preserve the UHQ/hierarchical preset's reference counts. Ordinary
	 * non-UHQ configurations use the documented single fwd/bwd defaults. */
	{
		uint32_t fwd = 0, bwd = 0;
		nvenc_av1_reference_counts(enc->uhq_tuning, av1_config->numFwdRefs, av1_config->numBwdRefs,
					   &fwd, &bwd);
		av1_config->numFwdRefs = fwd;
		av1_config->numBwdRefs = bwd;
	}
	av1_config->repeatSeqHdr = 1;

#ifdef NVENC_13_0_OR_LATER
	if (is_10_bit(enc) && is_hdr(voi->colorspace)) {
		av1_config->outputMasteringDisplay = 1;
		av1_config->outputMaxCll = 1;
	}
#endif

	if (!apply_user_args(enc)) {
		obs_encoder_set_last_error(enc->encoder, obs_module_text("Opts.Invalid"));
		return false;
	}
	if (!nvenc_validate_rate_control_config(enc))
		return false;
	if (!validate_codec_options(enc))
		return false;

	nvenc_log_session_configuration(enc, "initialize", &enc->params);
	if (!nvenc_initialize_encoder(enc))
		return false;

	return true;
}

static bool init_bitstreams(struct nvenc_data *enc)
{
	da_reserve(enc->bitstreams, enc->buf_count);
	for (uint32_t i = 0; i < enc->buf_count; i++) {
		struct nv_bitstream bitstream = {0};
#ifdef _WIN32
		if (enc->async_enabled) {
			if (!nv.nvEncRegisterAsyncEvent || !nv.nvEncUnregisterAsyncEvent) {
				enc->async_event_failed = true;
				return false;
			}
			bitstream.completion_event = CreateEventW(NULL, FALSE, FALSE, NULL);
			if (!bitstream.completion_event) {
				enc->async_event_failed = true;
				return false;
			}
			NV_ENC_EVENT_PARAMS event_params = {NV_ENC_EVENT_PARAMS_VER};
			event_params.completionEvent = bitstream.completion_event;
			NVENCSTATUS status = nv.nvEncRegisterAsyncEvent(enc->session, &event_params);
			if (NV_FAILED(status)) {
				warn("Could not register NVENC completion event (status %s); synchronous fallback will be used.",
				     nv_error_name(status));
				CloseHandle(bitstream.completion_event);
				bitstream.completion_event = NULL;
				enc->async_event_failed = true;
				return false;
			}
			bitstream.event_registered = true;
		}
#endif
		if (!nv_bitstream_init(enc, &bitstream)) {
			/* Keep event ownership visible to teardown if release fails. */
			if (!nv_bitstream_free(enc, &bitstream))
				da_push_back(enc->bitstreams, &bitstream);
			return false;
		}

		da_push_back(enc->bitstreams, &bitstream);
	}

	return true;
}

static enum video_format get_preferred_format(enum video_format format)
{
	switch (format) {
	case VIDEO_FORMAT_I010:
	case VIDEO_FORMAT_P010:
		return VIDEO_FORMAT_P010;
	case VIDEO_FORMAT_RGBA:
	case VIDEO_FORMAT_BGRA:
	case VIDEO_FORMAT_BGRX:
	case VIDEO_FORMAT_I444:
		return VIDEO_FORMAT_I444;
	default:
		return VIDEO_FORMAT_NV12;
	}
}

static void nvenc_destroy(void *data);
static bool nvenc_get_sequence_header(struct nvenc_data *enc);
static bool get_encoded_packet(struct nvenc_data *enc);
static void *nvenc_output_thread(void *data);
static void *nvenc_submission_thread(void *data);
static bool nvenc_stop_submission_thread(struct nvenc_data *enc);
static bool nvenc_map_input_surface(struct nvenc_data *enc, size_t input_surface_index);
static bool nvenc_unmap_input_surface(struct nvenc_data *enc, size_t input_surface_index);
static bool nvenc_stop_output_thread(struct nvenc_data *enc);
static void nvenc_mark_sync_outputs_ready(struct nvenc_data *enc);
static bool nvenc_send_eos(struct nvenc_data *enc);
static void *nvenc_iterative_measure_thread(void *data);
static bool nvenc_iterative_queue_measurement(struct nvenc_data *enc, struct nvenc_iterative_frame *frame,
					      struct nvenc_packet *output, uint32_t candidate_index,
					      size_t recon_index, bool skipped_output);
static bool nvenc_iterative_apply_completed_measurements(struct nvenc_data *enc);
static bool nvenc_iterative_worker_progress(struct nvenc_data *enc);
static bool nvenc_iterative_wait_for_measurements(struct nvenc_data *enc);
static struct nvenc_iterative_frame *nvenc_iterative_find_frame(struct nvenc_data *enc, uint32_t frame_idx);
static bool nvenc_iterative_submit_candidate(struct nvenc_data *enc, struct nvenc_iterative_frame *frame,
					     bool *submitted);
static bool nvenc_iterative_restore_frame(struct nvenc_data *enc, struct nvenc_iterative_frame *frame);

static bool init_encoder(struct nvenc_data *enc, enum codec_type codec, obs_data_t *settings, obs_encoder_t *encoder)
{
	UNUSED_PARAMETER(codec);
	UNUSED_PARAMETER(encoder);

	const bool support_10bit = nv_has_cap(enc, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE);
	const bool support_444 = nv_has_cap(enc, NV_ENC_CAPS_SUPPORT_YUV444_ENCODE);

	video_t *video = obs_encoder_video(enc->encoder);
	const struct video_output_info *voi = video_output_get_info(video);
	enum video_format pref_format = obs_encoder_get_preferred_video_format(enc->encoder);
	if (pref_format == VIDEO_FORMAT_NONE)
		pref_format = voi->format;

	enc->in_format = get_preferred_format(pref_format);

	/* AV1 Main is 4:2:0. Redirect I444 before init_encoder_av1 sets
	 * chromaFormatIDC = 1. Non-AV1 formats are unchanged. */
	enc->in_format = nvenc_av1_input_format(enc->codec, enc->in_format);
	if (enc->in_format == VIDEO_FORMAT_I444 && !support_444) {
		NV_FAIL(obs_module_text("444Unsupported"));
		return false;
	}

	if (is_10_bit(enc) && !support_10bit) {
		NV_FAIL(obs_module_text("10bitUnsupported"));
		return false;
	}

	switch (voi->format) {
	case VIDEO_FORMAT_I010:
	case VIDEO_FORMAT_P010:
		break;
	default:
		switch (voi->colorspace) {
		case VIDEO_CS_2100_PQ:
		case VIDEO_CS_2100_HLG:
			NV_FAIL(obs_module_text("8bitUnsupportedHdr"));
			return false;
		default:
			break;
		}
	}

#ifdef NVENC_13_0_OR_LATER
	const bool pq = voi->colorspace == VIDEO_CS_2100_PQ;
	const bool hlg = voi->colorspace == VIDEO_CS_2100_HLG;
	if (pq || hlg) {
		if (!enc->cll)
			enc->cll = bzalloc(sizeof(CONTENT_LIGHT_LEVEL));
		if (!enc->mdi)
			enc->mdi = bzalloc(sizeof(MASTERING_DISPLAY_INFO));
		if (!enc->cll || !enc->mdi)
			return false;
		const uint16_t hdr_nominal_peak_level = pq ? (uint16_t)obs_get_video_hdr_nominal_peak_level()
							   : (hlg ? 1000 : 0);
		/* Currently these are hardcoded across all encoders. */
		enc->mdi->r.x = 13250;
		enc->mdi->r.y = 34500;
		enc->mdi->g.x = 7500;
		enc->mdi->g.y = 3000;
		enc->mdi->b.x = 34000;
		enc->mdi->b.y = 16000;
		enc->mdi->whitePoint.x = 15635;
		enc->mdi->whitePoint.y = 16450;
		enc->mdi->maxLuma = hdr_nominal_peak_level * 10000;
		enc->mdi->minLuma = 0;

		enc->cll->maxContentLightLevel = hdr_nominal_peak_level;
		enc->cll->maxPicAverageLightLevel = hdr_nominal_peak_level;
	}
#endif

	switch (enc->codec) {
	case CODEC_HEVC:
		return init_encoder_hevc(enc, settings);
	case CODEC_H264:
		return init_encoder_h264(enc, settings);
	case CODEC_AV1:
		return init_encoder_av1(enc, settings);
	}

	return false;
}

static bool nvenc_fallback_to_sync(struct nvenc_data *enc, enum codec_type codec, obs_data_t *settings,
				    obs_encoder_t *encoder)
{
	if (!enc || !enc->async_enabled)
		return false;


	for (size_t i = 0; i < enc->bitstreams.num; i++) {
		if (!nv_bitstream_free(enc, &enc->bitstreams.array[i]))
			return false;
	}
	da_free(enc->bitstreams);

#ifdef _WIN32
	if (enc->output_stop_event) {
		CloseHandle(enc->output_stop_event);
		enc->output_stop_event = NULL;
	}
#endif

	NVENCSTATUS status = nv.nvEncDestroyEncoder(enc->session);
	if (NV_FAILED(status)) {
		nv_failed(encoder, status, __FUNCTION__, "nvEncDestroyEncoder(event fallback)");
		return false;
	}
	enc->session = NULL;
	enc->async_enabled = false;
	enc->async_event_failed = false;
	enc->params.enableEncodeAsync = 0;

	if (!init_session(enc))
		return false;
	return init_encoder(enc, codec, settings, encoder);
}

static bool nvenc_get_video_pipeline_stats(void *data, struct obs_encoder_video_pipeline_stats *stats);

static void *nvenc_create_internal(enum codec_type codec, obs_data_t *settings, obs_encoder_t *encoder, bool texture)
{
	struct nvenc_data *enc = bzalloc(sizeof(*enc));
	if (!enc)
		return NULL;
	if (pthread_mutex_init(&enc->output_mutex, NULL) != 0) {
		bfree(enc);
		return NULL;
	}
	if (pthread_cond_init(&enc->output_cond, NULL) != 0) {
		pthread_mutex_destroy(&enc->output_mutex);
		bfree(enc);
		return NULL;
	}
	if (pthread_cond_init(&enc->submit_cond, NULL) != 0) {
		pthread_cond_destroy(&enc->output_cond);
		pthread_mutex_destroy(&enc->output_mutex);
		bfree(enc);
		return NULL;
	}
	if (pthread_cond_init(&enc->completion_cond, NULL) != 0) {
		pthread_cond_destroy(&enc->submit_cond);
		pthread_cond_destroy(&enc->output_cond);
		pthread_mutex_destroy(&enc->output_mutex);
		bfree(enc);
		return NULL;
	}
	enc->output_sync_initialized = true;
	enc->encoder = encoder;
	enc->codec = codec;
	enc->first_packet = true;
	enc->non_texture = !texture;
	enc->iterative_frame_idx = 0;

	nvenc_properties_read(&enc->props, settings);
	enc->iterative_enabled = nvenc_iterative_enabled_for(codec, enc->props.iterative_encoding);
	const uint32_t max_iterative_iterations = codec == CODEC_AV1 ? 32U : 16U;
	const int64_t configured_iterations = enc->props.iterative_max_iterations;
	enc->iterative_max_iterations =
		configured_iterations >= 0 && (uint64_t)configured_iterations <= max_iterative_iterations
			? (uint32_t)configured_iterations
			: 0;
	enc->iterative_state_buffer_count = codec == CODEC_AV1 ? 32U : 16U;

	if (enc->iterative_enabled) {
		if (pthread_mutex_init(&enc->iterative_work_mutex, NULL) != 0)
			goto fail;
		if (pthread_cond_init(&enc->iterative_work_cond, NULL) != 0) {
			pthread_mutex_destroy(&enc->iterative_work_mutex);
			goto fail;
		}
		enc->iterative_work_sync_initialized = true;
	}

	NV_ENCODE_API_FUNCTION_LIST init = {NV_ENCODE_API_FUNCTION_LIST_VER};

	switch (enc->codec) {
	case CODEC_H264:
		enc->codec_guid = NV_ENC_CODEC_H264_GUID;
		break;
	case CODEC_HEVC:
		enc->codec_guid = NV_ENC_CODEC_HEVC_GUID;
		break;
	case CODEC_AV1:
		enc->codec_guid = NV_ENC_CODEC_AV1_GUID;
		break;
	}

	if (!init_nvenc(encoder))
		goto fail;

#ifdef _WIN32
	if (texture ? !d3d11_init(enc, settings) : !init_cuda(encoder))
		goto fail;
#else
	if (!init_cuda(encoder))
		goto fail;
#endif

	if (NV_FAILED(nv_create_instance(&init)))
		goto fail;

	if (!cuda_ctx_init(enc, settings, texture))
		goto fail;

	if (!init_session(enc)) {
		goto fail;
	}
#ifdef _WIN32
	/* Query the driver capability rather than assuming every Windows device
	 * is WDDM; TCC and unsupported drivers remain synchronous. */
	enc->async_enabled = !enc->iterative_enabled && nv_has_cap(enc, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT);
	if (enc->async_enabled)
		info("NVENC asynchronous output mode is supported; enabling completion events.");
#endif
	if (!init_encoder(enc, codec, settings, encoder)) {
		goto fail;
	}
#ifdef _WIN32
	/*
	 * Direct shared-texture input is the normal path. Keep a smaller independent
	 * private texture set only for registration/map fallback; do not size it
	 * to the bitstream completion ring. The latter remains at its bounded
	 * 16-slot minimum (or the configured look-ahead depth).
	 */
	if (texture && !enc->iterative_enabled && enc->input_surface_count > 4) {
		const uint32_t ring_count = enc->buf_count;
		enc->input_surface_count = 4;
		info("D3D11 direct-input mode retains four private fallback surfaces independently of the %u-slot bitstream ring.",
		     ring_count);
	}
	if (enc->async_enabled) {
		enc->output_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
		if (!enc->output_stop_event)
			enc->async_event_failed = true;

		if (enc->async_event_failed && !nvenc_fallback_to_sync(enc, codec, settings, encoder))
			goto fail;
	}
#endif
	if (!init_bitstreams(enc)) {
		if (!enc->async_enabled || !enc->async_event_failed ||
		    !nvenc_fallback_to_sync(enc, codec, settings, encoder) || !init_bitstreams(enc))
			goto fail;
	}
	/* Sequence parameters are available immediately after encoder init. Fetch
	 * them before the completion thread can race the muxer's extra-data query. */
	if (!nvenc_get_sequence_header(enc))
		goto fail;

#ifdef _WIN32
	if (texture ? !d3d11_init_textures(enc) : !cuda_init_surfaces(enc))
		goto fail;
#else
	if (!cuda_init_surfaces(enc))
		goto fail;
#endif

	if (enc->iterative_enabled && !cuda_init_recon_surfaces(enc))
		goto fail;

	if (enc->iterative_enabled) {
		const size_t bytes_per_sample = enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT ? 2U : 1U;
		if (!enc->cx || !enc->cy || (size_t)enc->cx > SIZE_MAX / bytes_per_sample ||
		    (size_t)enc->cy > SIZE_MAX / ((size_t)enc->cx * bytes_per_sample))
			goto fail;
		enc->iterative_recon_readback_size = (size_t)enc->cx * bytes_per_sample * (size_t)enc->cy;
		enc->iterative_recon_readback = bmalloc(enc->iterative_recon_readback_size);
		if (!enc->iterative_recon_readback)
			goto fail;

		enc->iterative_work_thread_exited = false;
		if (pthread_create(&enc->iterative_work_thread, NULL, nvenc_iterative_measure_thread, enc) != 0) {
			NV_FAIL("Failed to create the iterative NVENC measurement worker.");
			goto fail;
		}
		enc->iterative_work_thread_started = true;
	}

	if (!enc->iterative_enabled) {
		enc->output_thread_exited = false;
		if (pthread_create(&enc->output_thread, NULL, nvenc_output_thread, enc) != 0) {
			NV_FAIL("Failed to create the NVENC bitstream completion thread.");
			goto fail;
		}
		enc->output_thread_started = true;
	}

	/* Both normal and iterative input paths use the same dedicated submission
	 * worker. Iterative state/measurement processing must never run in the
	 * shared OBS video-IO callback. */
	enc->submit_thread_exited = false;
	if (pthread_create(&enc->submit_thread, NULL, nvenc_submission_thread, enc) != 0) {
		NV_FAIL("Failed to create the NVENC submission worker.");
		goto fail;
	}
	enc->submit_thread_started = true;

	enc->codec = codec;
	if (!obs_encoder_set_video_pipeline_stats_callback(encoder, nvenc_get_video_pipeline_stats, enc))
		blog(LOG_WARNING, "Unable to register NVENC pipeline statistics for encoder '%s'.",
		     obs_encoder_get_name(encoder));

	return enc;

fail:
	nvenc_destroy(enc);
	return NULL;
}

static void *nvenc_create_base(enum codec_type codec, obs_data_t *settings, obs_encoder_t *encoder, bool texture)
{
	/* This encoder requires shared textures, this cannot be used on a
	 * gpu other than the one OBS is currently running on.
	 *
	 * 2024 Amendment: On Linux when using CUDA<->OpenGL interop we can
	 * in fact use shared textures even when using a different GPU, this
	 * will still copy data through the CPU, but much more efficiently than
	 * our native non-texture encoder. For now allow this via a hidden
	 * option as it may cause issues for people.
	 */
	const int gpu = (int)obs_data_get_int(settings, "device");
	const bool gpu_set = obs_data_has_user_value(settings, "device");
	const int devices = num_encoder_devices();
#ifndef _WIN32
	const bool force_tex = obs_data_get_bool(settings, "force_cuda_tex");
#else
	const bool force_tex = false;
#endif

	if (gpu_set && (gpu < -1 || gpu >= devices)) {
		if (gpu >= devices && devices == 1) {
			blog(LOG_WARNING,
			     "[obs-nvenc] Saved GPU index is invalid because only one NVENC device is available; using it instead.");
			if (texture)
				goto reroute;
		} else {
			struct dstr error_message;
			char gpu_str[16];

			dstr_init_copy(&error_message, obs_module_text("BadGPUIndex"));
			/* Selected index */
			snprintf(gpu_str, sizeof(gpu_str), "%d", gpu);
			dstr_replace(&error_message, "%1", gpu_str);
			/* Maximum valid index */
			snprintf(gpu_str, sizeof(gpu_str), "%d", devices - 1);
			dstr_replace(&error_message, "%2", gpu_str);

			obs_encoder_set_last_error(encoder, error_message.array);
			dstr_free(&error_message);

			blog(LOG_ERROR, "[obs-nvenc] User has set invalid GPU index (%d; valid range is -1..%d)", gpu, devices - 1);
			return NULL;
		}
	} else if (gpu_set && gpu != -1 && texture && !force_tex) {
		blog(LOG_INFO, "[obs-nvenc] explicit GPU index selected, falling back to non-texture encoder");
		goto reroute;
	}

	if (obs_encoder_scaling_enabled(encoder)) {
		if (obs_encoder_gpu_scaling_enabled(encoder)) {
			blog(LOG_INFO, "[obs-nvenc] GPU scaling enabled");
		} else if (texture) {
			blog(LOG_INFO, "[obs-nvenc] CPU scaling enabled, falling back to"
				       " non-texture encoder");
			goto reroute;
		}
	}

	if (nvenc_iterative_requires_soft_reroute(codec, obs_data_get_bool(settings, "iterative_encoding"),
						 texture)) {
		blog(LOG_INFO, "[obs-nvenc] iterative encoding requires retained CPU frames; routing through CUDA soft encoder");
		goto reroute;
	}

	if (texture && !obs_encoder_video_tex_active(encoder, VIDEO_FORMAT_NV12) &&
	    !obs_encoder_video_tex_active(encoder, VIDEO_FORMAT_P010)) {
		blog(LOG_INFO, "[obs-nvenc] nv12/p010 not active, falling back to "
			       "non-texture encoder");
		goto reroute;
	}

	struct nvenc_data *enc = nvenc_create_internal(codec, settings, encoder, texture);

	if (enc) {
		return enc;
	}

reroute:
	if (!texture) {
		blog(LOG_ERROR, "Already in non_texture encoder, can't fall back further!");
		return NULL;
	}

	switch (codec) {
	case CODEC_H264:
		return obs_encoder_create_rerouted(encoder, "obs_nvenc_h264_soft");
	case CODEC_HEVC:
		return obs_encoder_create_rerouted(encoder, "obs_nvenc_hevc_soft");
	case CODEC_AV1:
		return obs_encoder_create_rerouted(encoder, "obs_nvenc_av1_soft");
	}

	return NULL;
}

static void *h264_nvenc_create(obs_data_t *settings, obs_encoder_t *encoder)
{
	return nvenc_create_base(CODEC_H264, settings, encoder, true);
}

#ifdef ENABLE_HEVC
static void *hevc_nvenc_create(obs_data_t *settings, obs_encoder_t *encoder)
{
	return nvenc_create_base(CODEC_HEVC, settings, encoder, true);
}
#endif

static void *av1_nvenc_create(obs_data_t *settings, obs_encoder_t *encoder)
{
	return nvenc_create_base(CODEC_AV1, settings, encoder, true);
}

static void *h264_nvenc_soft_create(obs_data_t *settings, obs_encoder_t *encoder)
{
	return nvenc_create_base(CODEC_H264, settings, encoder, false);
}

#ifdef ENABLE_HEVC
static void *hevc_nvenc_soft_create(obs_data_t *settings, obs_encoder_t *encoder)
{
	return nvenc_create_base(CODEC_HEVC, settings, encoder, false);
}
#endif

static void *av1_nvenc_soft_create(obs_data_t *settings, obs_encoder_t *encoder)
{
	return nvenc_create_base(CODEC_AV1, settings, encoder, false);
}

static bool get_encoded_packet(struct nvenc_data *enc);
static void nvenc_take_packet(struct nvenc_data *enc, struct encoder_packet *packet, bool *received_packet);
static bool nvenc_flush(void *data, struct encoder_packet *packet, bool *received_packet);
static bool nvenc_iterative_flush_frames(struct nvenc_data *enc, struct encoder_packet *packet,
					 bool *received_packet);
static bool nvenc_iterative_release_frame(struct nvenc_data *enc, struct nvenc_iterative_frame *frame,
					  bool preserve_packet);
static bool nvenc_unmap_iterative_input(struct nvenc_data *enc, struct nv_cuda_surface *surface,
					const char *operation);

static bool nvenc_get_thread_cpu_time_ns(uint64_t *time_ns)
{
	if (!time_ns)
		return false;

#ifdef _WIN32
	FILETIME creation_time, exit_time, kernel_time, user_time;
	if (!GetThreadTimes(GetCurrentThread(), &creation_time, &exit_time, &kernel_time, &user_time))
		return false;

	ULARGE_INTEGER kernel = {0}, user = {0};
	kernel.LowPart = kernel_time.dwLowDateTime;
	kernel.HighPart = kernel_time.dwHighDateTime;
	user.LowPart = user_time.dwLowDateTime;
	user.HighPart = user_time.dwHighDateTime;
	if (kernel.QuadPart > UINT64_MAX - user.QuadPart)
		return false;
	const uint64_t cpu_time_100ns = kernel.QuadPart + user.QuadPart;
	if (cpu_time_100ns > UINT64_MAX / 100ULL)
		return false;
	*time_ns = cpu_time_100ns * 100ULL;
	return true;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
	struct timespec cpu_time = {0};
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_time) != 0 || cpu_time.tv_sec < 0)
		return false;
	const uint64_t seconds = (uint64_t)cpu_time.tv_sec;
	if (seconds > (UINT64_MAX - (uint64_t)cpu_time.tv_nsec) / 1000000000ULL)
		return false;
	*time_ns = seconds * 1000000000ULL + (uint64_t)cpu_time.tv_nsec;
	return true;
#else
	return false;
#endif
}

static uint64_t nvenc_timing_average_us(uint64_t total_ns, uint64_t samples)
{
	return samples ? total_ns / samples / 1000 : 0;
}

static const uint64_t nvenc_latency_bucket_upper_us[NVENC_LATENCY_HISTOGRAM_BUCKETS - 1] = {
	100, 250, 500, 1000, 2000, 4000, 8000, 16000, 32000, 64000, 128000, 256000, 512000, 1024000,
};

void nvenc_record_latency_histogram(uint64_t *histogram, uint64_t elapsed_ns)
{
	if (!histogram)
		return;

	for (size_t i = 0; i < NVENC_LATENCY_HISTOGRAM_BUCKETS - 1; i++) {
		if (elapsed_ns <= nvenc_latency_bucket_upper_us[i] * 1000) {
			histogram[i]++;
			return;
		}
	}
	histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS - 1]++;
}

/* Returns a bucket threshold; 1,024,001 denotes the open-ended >1,024,000 us tail. */
static uint64_t nvenc_latency_percentile_bucket_us(const uint64_t *histogram, uint64_t samples,
						    uint64_t percentile_permille)
{
	if (!samples)
		return 0;

	const uint64_t target = (samples * percentile_permille + 999) / 1000;
	uint64_t cumulative = 0;
	for (size_t i = 0; i < NVENC_LATENCY_HISTOGRAM_BUCKETS; i++) {
		cumulative += histogram[i];
		if (cumulative >= target) {
			if (i == NVENC_LATENCY_HISTOGRAM_BUCKETS - 1)
				return nvenc_latency_bucket_upper_us[i - 1] + 1;
			return nvenc_latency_bucket_upper_us[i];
		}
	}
	return nvenc_latency_bucket_upper_us[NVENC_LATENCY_HISTOGRAM_BUCKETS - 2] + 1;
}

static bool nvenc_get_video_pipeline_stats(void *data, struct obs_encoder_video_pipeline_stats *stats)
{
	struct nvenc_data *enc = data;
	if (!enc || !stats || !enc->output_sync_initialized)
		return false;

	memset(stats, 0, sizeof(*stats));
	if (pthread_mutex_trylock(&enc->output_mutex) != 0)
		return false;

	for (size_t i = 0; i < enc->input_surface_count; i++) {
		bool busy = false;
#ifdef _WIN32
		if (!enc->non_texture) {
			busy = i < enc->textures.num && enc->textures.array[i].busy;
		} else
#endif
		{
			if (i < enc->surfaces.num) {
				busy = enc->iterative_enabled ? enc->surfaces.array[i].iterative_busy
							      : enc->surfaces.array[i].busy;
			}
		}
		stats->input_slots_used += busy ? 1U : 0U;
	}
	stats->input_slots_capacity = enc->input_surface_count;
#ifdef _WIN32
	for (size_t i = 0; i < enc->pending_textures.num; i++)
		stats->deferred_slots_used += enc->pending_textures.array[i].busy ? 1U : 0U;
	stats->deferred_slots_capacity += (uint32_t)enc->pending_textures.num;
#endif
	for (size_t i = 0; i < enc->staging_surfaces.num; i++)
		stats->deferred_slots_used += enc->staging_surfaces.array[i].busy ? 1U : 0U;
	stats->deferred_slots_capacity += (uint32_t)enc->staging_surfaces.num;

	stats->submission_queue_used = (uint32_t)enc->submit_queue.num;
	stats->submission_queue_capacity = NVENC_SUBMIT_QUEUE_MAX;
	stats->nvenc_in_flight = enc->buffers_queued > 0 ? (uint32_t)enc->buffers_queued : 0;
	stats->nvenc_capacity = enc->buf_count;
	stats->completion_pending = enc->output_pending;
	stats->completion_processing = enc->output_processing;
	stats->worker_active = enc->submit_thread_started && !enc->submit_stop && !enc->output_failed;
	stats->output_failed = enc->output_failed;
	stats->async_completion_enabled = enc->async_enabled;
	stats->iterative = enc->iterative_enabled;

	stats->requests_queued = enc->pipeline_stats.requests_queued;
	stats->submissions_accepted = enc->pipeline_stats.submissions_accepted;
	stats->packets_produced = enc->pipeline_stats.packets_produced;
	stats->bytes_produced = enc->pipeline_stats.bytes_produced;
	stats->callback_failures = enc->pipeline_stats.texture_callback_failures;
	stats->submission_errors = enc->pipeline_stats.submission_errors + enc->pipeline_stats.input_pipeline_errors;
	stats->completion_timeouts = enc->pipeline_stats.completion_timeouts;
	stats->queue_dispatch_avg_us = nvenc_timing_average_us(enc->pipeline_stats.queue_dispatch_ns_total,
							       enc->pipeline_stats.queue_dispatch_samples);
	stats->queue_dispatch_max_us = enc->pipeline_stats.queue_dispatch_ns_max / 1000;
	stats->encode_call_avg_us = nvenc_timing_average_us(enc->pipeline_stats.encode_picture_call_ns_total,
							    enc->pipeline_stats.encode_picture_call_samples);
	stats->encode_call_max_us = enc->pipeline_stats.encode_picture_call_ns_max / 1000;
	stats->submit_completion_avg_us = nvenc_timing_average_us(enc->pipeline_stats.submit_to_completion_ns_total,
								  enc->pipeline_stats.submit_to_completion_samples);
	stats->submit_completion_max_us = enc->pipeline_stats.submit_to_completion_ns_max / 1000;
	stats->bitstream_lock_avg_us = nvenc_timing_average_us(enc->pipeline_stats.bitstream_lock_call_ns_total,
							       enc->pipeline_stats.bitstream_lock_call_samples);
	stats->bitstream_lock_max_us = enc->pipeline_stats.bitstream_lock_call_ns_max / 1000;

	if (stats->output_failed) {
		stats->bottleneck = OBS_ENCODER_VIDEO_PIPELINE_WORKER_FAILED;
	} else if (stats->deferred_slots_capacity &&
		   stats->deferred_slots_used >= stats->deferred_slots_capacity &&
		   stats->input_slots_capacity &&
		   stats->input_slots_used >= stats->input_slots_capacity) {
		stats->bottleneck = OBS_ENCODER_VIDEO_PIPELINE_INPUT_RETENTION_FULL;
	} else if (stats->nvenc_capacity && stats->nvenc_in_flight >= stats->nvenc_capacity) {
		stats->bottleneck = OBS_ENCODER_VIDEO_PIPELINE_NVENC_RING_FULL;
	} else if (stats->submission_queue_capacity &&
		   stats->submission_queue_used >= (stats->submission_queue_capacity + 1U) / 2U) {
		stats->bottleneck = OBS_ENCODER_VIDEO_PIPELINE_SUBMISSION_QUEUE_BACKED_UP;
	} else if (stats->input_slots_capacity &&
		   stats->input_slots_used >= stats->input_slots_capacity) {
		stats->bottleneck = OBS_ENCODER_VIDEO_PIPELINE_INPUT_SURFACES_OCCUPIED;
	} else {
		uint32_t completion_pressure_limit = stats->nvenc_capacity / 2U;
		if (completion_pressure_limit < 2U)
			completion_pressure_limit = 2U;
		stats->bottleneck = stats->completion_pending >= completion_pressure_limit
			? OBS_ENCODER_VIDEO_PIPELINE_COMPLETION_QUEUE_BACKED_UP
			: OBS_ENCODER_VIDEO_PIPELINE_NO_PRESSURE;
	}

	pthread_mutex_unlock(&enc->output_mutex);
	return true;
}

static void nvenc_log_pipeline_stats(struct nvenc_data *enc)
{
	if (!enc || !enc->output_sync_initialized)
		return;

	struct nvenc_pipeline_stats stats;
	int buffers_queued;
	size_t queued_requests;
	uint32_t output_pending;
	bool output_failed;
	bool retention_failed;
	bool async_enabled;

	pthread_mutex_lock(&enc->output_mutex);
	stats = enc->pipeline_stats;
	buffers_queued = enc->buffers_queued;
	queued_requests = enc->submit_queue.num;
	output_pending = enc->output_pending;
	output_failed = enc->output_failed;
	retention_failed = enc->retention_failed;
	async_enabled = enc->async_enabled;
	pthread_mutex_unlock(&enc->output_mutex);

	info("NVENC pipeline summary: async=%s input_callbacks=%llu callback_failures=%llu retention_waits=%llu "
	     "retention_wait_timeouts=%llu retention_drain_timeouts=%llu "
	     "input_slots_unavailable=%llu deferred_frames_queued=%llu "
	     "deferred_frames_promoted=%llu deferred_pool_exhausted=%llu "
	     "keyed_mutex_timeouts=%llu keyed_mutex_failures=%llu "
	     "requests_queued=%llu submission_requests_started=%llu unsubmitted_requests_abandoned=%llu "
	     "encode_picture_attempts=%llu submissions_accepted=%llu need_more_input=%llu submission_busy=%llu "
	     "submission_errors=%llu "
	     "input_pipeline_errors=%llu completion_waits=%llu completion_signalled=%llu completion_timeouts=%llu "
	     "completion_errors=%llu bitstream_locks=%llu empty_outputs=%llu packets_produced=%llu bytes_produced=%llu "
	     "packets_delivered=%llu bytes_delivered=%llu buffers_queued=%d queued_requests=%zu output_pending=%u "
	     "output_failed=%s retention_failed=%s submit_queue_peak=%llu buffers_queued_peak=%llu "
	     "timing_us(avg/max): queue_wait=%llu/%llu(%llu) queue_wait_bucket_us(p50/p95/p99)=%llu/%llu/%llu "
	     "queue_wait_idle_at_enqueue=%llu/%llu(%llu) queue_wait_busy_or_blocked=%llu/%llu(%llu) "
	     "capacity_wait=%llu/%llu(%llu) input_surface_wait=%llu/%llu(%llu) iterative_progress=%llu/%llu(%llu) "
	     "worker_to_submit=%llu/%llu(%llu) worker_wall_max_cycles=%llu encode_base_pre_api=%llu/%llu(%llu) "
	     "encode_base_post_api=%llu/%llu(%llu) encode_base_mutex_wait=%llu/%llu(%llu) "
	     "submission_worker_cycles=%llu/%llu(%llu) "
	     "surface_wait_call=%llu/%llu(%llu) input_map_call=%llu/%llu(%llu) "
	     "external_input_map_call=%llu/%llu(%llu) texture_lookup=%llu/%llu(%llu) "
	     "keyed_mutex_wait=%llu/%llu(%llu) external_registration=%llu/%llu(%llu) "
	     "d3d11_copy_call=%llu/%llu(%llu) queue_to_submit=%llu/%llu(%llu) encode_picture_call=%llu/%llu(%llu) "
	     "submit_to_completion=%llu/%llu(%llu) submit_to_event_wait_start=%llu/%llu(%llu) "
	     "completion_event_wait=%llu/%llu(%llu) bitstream_lock_call=%llu/%llu(%llu) "
	     "output_processing=%llu/%llu(%llu) retention_wait=%llu/%llu(%llu)",
	     async_enabled ? "true" : "false",
	     (unsigned long long)stats.input_callbacks,
	     (unsigned long long)stats.texture_callback_failures,
	     (unsigned long long)stats.retention_wait_samples,
	     (unsigned long long)stats.retention_wait_timeouts,
	     (unsigned long long)stats.retention_drain_timeouts,
	     (unsigned long long)stats.input_slots_unavailable,
	     (unsigned long long)stats.deferred_frames_queued,
	     (unsigned long long)stats.deferred_frames_promoted,
	     (unsigned long long)stats.deferred_frame_queue_exhausted,
	     (unsigned long long)stats.keyed_mutex_timeouts,
	     (unsigned long long)stats.keyed_mutex_failures,
	     (unsigned long long)stats.requests_queued,
	     (unsigned long long)stats.submission_requests_started,
	     (unsigned long long)stats.submission_requests_abandoned,
	     (unsigned long long)stats.encode_picture_attempts,
	     (unsigned long long)stats.submissions_accepted,
	     (unsigned long long)stats.submissions_need_more_input,
	     (unsigned long long)stats.submissions_busy,
	     (unsigned long long)stats.submission_errors,
	     (unsigned long long)stats.input_pipeline_errors,
	     (unsigned long long)stats.completion_event_waits,
	     (unsigned long long)stats.completion_events_signalled,
	     (unsigned long long)stats.completion_timeouts,
	     (unsigned long long)stats.completion_errors,
	     (unsigned long long)stats.bitstream_locks,
	     (unsigned long long)stats.empty_outputs,
	     (unsigned long long)stats.packets_produced,
	     (unsigned long long)stats.bytes_produced,
	     (unsigned long long)stats.packets_delivered,
	     (unsigned long long)stats.bytes_delivered,
	     buffers_queued, queued_requests, output_pending, output_failed ? "true" : "false",
	     retention_failed ? "true" : "false",
	     (unsigned long long)stats.submit_queue_depth_peak,
	     (unsigned long long)stats.buffers_queued_peak,
	     (unsigned long long)nvenc_timing_average_us(stats.queue_dispatch_ns_total, stats.queue_dispatch_samples),
	     (unsigned long long)(stats.queue_dispatch_ns_max / 1000),
	     (unsigned long long)stats.queue_dispatch_samples,
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.queue_wait_histogram,
										 stats.queue_dispatch_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.queue_wait_histogram,
										 stats.queue_dispatch_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.queue_wait_histogram,
										 stats.queue_dispatch_samples, 990),
	     (unsigned long long)nvenc_timing_average_us(stats.queue_wait_idle_ns_total,
							 stats.queue_wait_idle_samples),
	     (unsigned long long)(stats.queue_wait_idle_ns_max / 1000),
	     (unsigned long long)stats.queue_wait_idle_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.queue_wait_busy_ns_total,
							 stats.queue_wait_busy_samples),
	     (unsigned long long)(stats.queue_wait_busy_ns_max / 1000),
	     (unsigned long long)stats.queue_wait_busy_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.submit_capacity_wait_ns_total,
							 stats.submit_capacity_wait_samples),
	     (unsigned long long)(stats.submit_capacity_wait_ns_max / 1000),
	     (unsigned long long)stats.submit_capacity_wait_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.input_surface_wait_ns_total,
							 stats.input_surface_wait_samples),
	     (unsigned long long)(stats.input_surface_wait_ns_max / 1000),
	     (unsigned long long)stats.input_surface_wait_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.iterative_progress_ns_total,
							 stats.iterative_progress_samples),
	     (unsigned long long)(stats.iterative_progress_ns_max / 1000),
	     (unsigned long long)stats.iterative_progress_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.worker_to_submit_ns_total,
							 stats.worker_to_submit_samples),
	     (unsigned long long)(stats.worker_to_submit_ns_max / 1000),
	     (unsigned long long)stats.worker_to_submit_samples,
	     (unsigned long long)stats.worker_to_submit_cycles_at_max_wall,
	     (unsigned long long)nvenc_timing_average_us(stats.encode_base_pre_api_ns_total,
								 stats.encode_base_pre_api_ns_samples),
	     (unsigned long long)(stats.encode_base_pre_api_ns_max / 1000),
	     (unsigned long long)stats.encode_base_pre_api_ns_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.encode_base_post_api_ns_total,
								 stats.encode_base_post_api_ns_samples),
	     (unsigned long long)(stats.encode_base_post_api_ns_max / 1000),
	     (unsigned long long)stats.encode_base_post_api_ns_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.encode_base_output_mutex_wait_ns_total,
								 stats.encode_base_output_mutex_wait_ns_samples),
	     (unsigned long long)(stats.encode_base_output_mutex_wait_ns_max / 1000),
	     (unsigned long long)stats.encode_base_output_mutex_wait_ns_samples,
	     (unsigned long long)(stats.submission_worker_cycles_samples
							 ? stats.submission_worker_cycles_total / stats.submission_worker_cycles_samples : 0),
	     (unsigned long long)stats.submission_worker_cycles_max,
	     (unsigned long long)stats.submission_worker_cycles_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.surface_wait_call_ns_total,
							 stats.surface_wait_call_samples),
	     (unsigned long long)(stats.surface_wait_call_ns_max / 1000),
	     (unsigned long long)stats.surface_wait_call_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.input_map_call_ns_total,
							 stats.input_map_call_samples),
	     (unsigned long long)(stats.input_map_call_ns_max / 1000),
	     (unsigned long long)stats.input_map_call_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.external_input_map_call_ns_total,
							 stats.external_input_map_call_samples),
	     (unsigned long long)(stats.external_input_map_call_ns_max / 1000),
	     (unsigned long long)stats.external_input_map_call_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.external_texture_lookup_ns_total,
								 stats.external_texture_lookup_ns_samples),
	     (unsigned long long)(stats.external_texture_lookup_ns_max / 1000),
	     (unsigned long long)stats.external_texture_lookup_ns_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.keyed_mutex_wait_ns_total,
								 stats.keyed_mutex_wait_ns_samples),
	     (unsigned long long)(stats.keyed_mutex_wait_ns_max / 1000),
	     (unsigned long long)stats.keyed_mutex_wait_ns_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.external_registration_ns_total,
								 stats.external_registration_ns_samples),
	     (unsigned long long)(stats.external_registration_ns_max / 1000),
	     (unsigned long long)stats.external_registration_ns_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.d3d11_copy_call_ns_total,
							 stats.d3d11_copy_call_samples),
	     (unsigned long long)(stats.d3d11_copy_call_ns_max / 1000),
	     (unsigned long long)stats.d3d11_copy_call_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.queue_to_submit_ns_total,
							 stats.queue_to_submit_samples),
	     (unsigned long long)(stats.queue_to_submit_ns_max / 1000),
	     (unsigned long long)stats.queue_to_submit_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.encode_picture_call_ns_total,
							 stats.encode_picture_call_samples),
	     (unsigned long long)(stats.encode_picture_call_ns_max / 1000),
	     (unsigned long long)stats.encode_picture_call_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.submit_to_completion_ns_total,
							 stats.submit_to_completion_samples),
	     (unsigned long long)(stats.submit_to_completion_ns_max / 1000),
	     (unsigned long long)stats.submit_to_completion_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.submit_to_event_wait_start_ns_total,
								 stats.submit_to_event_wait_start_ns_samples),
	     (unsigned long long)(stats.submit_to_event_wait_start_ns_max / 1000),
	     (unsigned long long)stats.submit_to_event_wait_start_ns_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.completion_event_wait_ns_total,
								 stats.completion_event_wait_ns_samples),
	     (unsigned long long)(stats.completion_event_wait_ns_max / 1000),
	     (unsigned long long)stats.completion_event_wait_ns_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.bitstream_lock_call_ns_total,
							 stats.bitstream_lock_call_samples),
	     (unsigned long long)(stats.bitstream_lock_call_ns_max / 1000),
	     (unsigned long long)stats.bitstream_lock_call_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.output_processing_ns_total,
							 stats.output_processing_samples),
	     (unsigned long long)(stats.output_processing_ns_max / 1000),
	     (unsigned long long)stats.output_processing_samples,
	     (unsigned long long)nvenc_timing_average_us(stats.retention_wait_ns_total,
							 stats.retention_wait_samples),
	     (unsigned long long)(stats.retention_wait_ns_max / 1000),
	     (unsigned long long)stats.retention_wait_samples);

	info("NVENC output worker timing: event_wait_wall_us(avg/max)=%llu/%llu event_wait_cpu_us(avg/max)=%llu/%llu "
	     "bitstream_lock_wall_us(avg/max)=%llu/%llu bitstream_lock_cpu_us(avg/max)=%llu/%llu "
	     "samples(event_wait/lock_wall/lock_cpu)=%llu/%llu/%llu.",
	     (unsigned long long)nvenc_timing_average_us(stats.completion_event_wait_ns_total,
							 stats.completion_event_wait_ns_samples),
	     (unsigned long long)(stats.completion_event_wait_ns_max / 1000ULL),
	     (unsigned long long)nvenc_timing_average_us(stats.completion_event_wait_cpu_ns_total,
							 stats.completion_event_wait_cpu_ns_samples),
	     (unsigned long long)(stats.completion_event_wait_cpu_ns_max / 1000ULL),
	     (unsigned long long)nvenc_timing_average_us(stats.bitstream_lock_call_ns_total,
							 stats.bitstream_lock_call_samples),
	     (unsigned long long)(stats.bitstream_lock_call_ns_max / 1000ULL),
	     (unsigned long long)nvenc_timing_average_us(stats.bitstream_lock_cpu_ns_total,
							 stats.bitstream_lock_cpu_ns_samples),
	     (unsigned long long)(stats.bitstream_lock_cpu_ns_max / 1000ULL),
	     (unsigned long long)stats.completion_event_wait_ns_samples,
	     (unsigned long long)stats.bitstream_lock_call_samples,
	     (unsigned long long)stats.bitstream_lock_cpu_ns_samples);

	info("NVENC submission queue admission: capacity=%u waits=%llu total_us=%llu max_us=%llu.",
	     NVENC_SUBMIT_QUEUE_MAX,
	     (unsigned long long)stats.submit_queue_admission_waits,
	     (unsigned long long)(stats.submit_queue_admission_wait_ns_total / 1000),
	     (unsigned long long)(stats.submit_queue_admission_wait_ns_max / 1000));

	info("NVENC stage latency percentiles (bucket us; p50/p95/p99; 1,024,001 means >1,024,000): "
	     "worker=%llu/%llu/%llu pre_api=%llu/%llu/%llu nvenc_api=%llu/%llu/%llu "
	     "external_map=%llu/%llu/%llu texture_lookup=%llu/%llu/%llu keyed_mutex=%llu/%llu/%llu "
	     "registration=%llu/%llu/%llu submit_to_completion=%llu/%llu/%llu "
	     "submit_to_wait_start=%llu/%llu/%llu completion_wait=%llu/%llu/%llu output=%llu/%llu/%llu "
	     "input_slot_wait=%llu/%llu/%llu staging_copy=%llu/%llu/%llu staging_sync=%llu/%llu/%llu "
	     "d3d11_copy=%llu/%llu/%llu source_copy_call=%llu/%llu/%llu surface_wait=%llu/%llu/%llu "
	     "input_map=%llu/%llu/%llu bitstream_lock=%llu/%llu/%llu "
	     "d3d11_unmap=%llu/%llu/%llu keyed_release=%llu/%llu/%llu lease_release=%llu/%llu/%llu",
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.worker_to_submit_histogram, stats.worker_to_submit_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.worker_to_submit_histogram, stats.worker_to_submit_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.worker_to_submit_histogram, stats.worker_to_submit_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.encode_base_pre_api_histogram, stats.encode_base_pre_api_ns_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.encode_base_pre_api_histogram, stats.encode_base_pre_api_ns_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.encode_base_pre_api_histogram, stats.encode_base_pre_api_ns_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.encode_picture_call_histogram, stats.encode_picture_call_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.encode_picture_call_histogram, stats.encode_picture_call_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.encode_picture_call_histogram, stats.encode_picture_call_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_input_map_histogram, stats.external_input_map_call_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_input_map_histogram, stats.external_input_map_call_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_input_map_histogram, stats.external_input_map_call_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_texture_lookup_histogram, stats.external_texture_lookup_ns_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_texture_lookup_histogram, stats.external_texture_lookup_ns_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_texture_lookup_histogram, stats.external_texture_lookup_ns_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.keyed_mutex_wait_histogram, stats.keyed_mutex_wait_ns_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.keyed_mutex_wait_histogram, stats.keyed_mutex_wait_ns_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.keyed_mutex_wait_histogram, stats.keyed_mutex_wait_ns_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_registration_histogram, stats.external_registration_ns_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_registration_histogram, stats.external_registration_ns_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.external_registration_histogram, stats.external_registration_ns_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.submit_to_completion_histogram, stats.submit_to_completion_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.submit_to_completion_histogram, stats.submit_to_completion_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.submit_to_completion_histogram, stats.submit_to_completion_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.submit_to_event_wait_start_histogram, stats.submit_to_event_wait_start_ns_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.submit_to_event_wait_start_histogram, stats.submit_to_event_wait_start_ns_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.submit_to_event_wait_start_histogram, stats.submit_to_event_wait_start_ns_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.completion_event_wait_histogram, stats.completion_event_wait_ns_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.completion_event_wait_histogram, stats.completion_event_wait_ns_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.completion_event_wait_histogram, stats.completion_event_wait_ns_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.output_processing_histogram, stats.output_processing_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.output_processing_histogram, stats.output_processing_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.output_processing_histogram, stats.output_processing_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.input_slot_wait_histogram, stats.input_slot_wait_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.input_slot_wait_histogram, stats.input_slot_wait_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.input_slot_wait_histogram, stats.input_slot_wait_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.staging_copy_histogram, stats.staging_copy_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.staging_copy_histogram, stats.staging_copy_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.staging_copy_histogram, stats.staging_copy_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.staging_sync_histogram, stats.staging_sync_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.staging_sync_histogram, stats.staging_sync_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.staging_sync_histogram, stats.staging_sync_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.d3d11_copy_histogram, stats.d3d11_copy_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.d3d11_copy_histogram, stats.d3d11_copy_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.d3d11_copy_histogram, stats.d3d11_copy_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.source_copy_call_histogram, stats.source_copy_call_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.source_copy_call_histogram, stats.source_copy_call_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.source_copy_call_histogram, stats.source_copy_call_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.surface_wait_histogram, stats.surface_wait_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.surface_wait_histogram, stats.surface_wait_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.surface_wait_histogram, stats.surface_wait_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.input_map_histogram, stats.input_map_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.input_map_histogram, stats.input_map_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.input_map_histogram, stats.input_map_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.bitstream_lock_call_histogram, stats.bitstream_lock_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.bitstream_lock_call_histogram, stats.bitstream_lock_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.bitstream_lock_call_histogram, stats.bitstream_lock_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.d3d11_input_unmap_histogram, stats.d3d11_input_unmap_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.d3d11_input_unmap_histogram, stats.d3d11_input_unmap_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.d3d11_input_unmap_histogram, stats.d3d11_input_unmap_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.keyed_mutex_release_histogram, stats.keyed_mutex_release_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.keyed_mutex_release_histogram, stats.keyed_mutex_release_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.keyed_mutex_release_histogram, stats.keyed_mutex_release_histogram_samples, 990),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.gpu_texture_lease_release_histogram, stats.gpu_texture_lease_release_histogram_samples, 500),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.gpu_texture_lease_release_histogram, stats.gpu_texture_lease_release_histogram_samples, 950),
	     (unsigned long long)nvenc_latency_percentile_bucket_us(stats.gpu_texture_lease_release_histogram, stats.gpu_texture_lease_release_histogram_samples, 990));

	info("NVENC percentile histogram samples: input_slot_wait=%llu staging_copy=%llu staging_sync=%llu "
	     "d3d11_copy=%llu source_copy_call=%llu surface_wait=%llu input_map=%llu bitstream_lock=%llu "
	     "d3d11_unmap=%llu keyed_release=%llu lease_release=%llu.",
	     (unsigned long long)stats.input_slot_wait_histogram_samples,
	     (unsigned long long)stats.staging_copy_histogram_samples,
	     (unsigned long long)stats.staging_sync_histogram_samples,
	     (unsigned long long)stats.d3d11_copy_histogram_samples,
	     (unsigned long long)stats.source_copy_call_histogram_samples,
	     (unsigned long long)stats.surface_wait_histogram_samples,
	     (unsigned long long)stats.input_map_histogram_samples,
	     (unsigned long long)stats.bitstream_lock_histogram_samples,
	     (unsigned long long)stats.d3d11_input_unmap_histogram_samples,
	     (unsigned long long)stats.keyed_mutex_release_histogram_samples,
	     (unsigned long long)stats.gpu_texture_lease_release_histogram_samples);

	info("NVENC thread CPU cycles (not elapsed-time units): submission_worker_avg=%llu max=%llu samples=%llu "
	     "worker_wall_max_sample=%llu encode_pre_api_avg=%llu max=%llu samples=%llu pre_api_wall_max_sample=%llu",
	     (unsigned long long)(stats.submission_worker_cycles_samples
						 ? stats.submission_worker_cycles_total / stats.submission_worker_cycles_samples : 0),
	     (unsigned long long)stats.submission_worker_cycles_max,
	     (unsigned long long)stats.submission_worker_cycles_samples,
	     (unsigned long long)stats.worker_to_submit_cycles_at_max_wall,
	     (unsigned long long)(stats.encode_base_pre_api_cycles_samples
						 ? stats.encode_base_pre_api_cycles_total / stats.encode_base_pre_api_cycles_samples : 0),
	     (unsigned long long)stats.encode_base_pre_api_cycles_max,
	     (unsigned long long)stats.encode_base_pre_api_cycles_samples,
	     (unsigned long long)stats.encode_base_pre_api_cycles_at_max_wall);

	info("NVENC slowest submission sample: count=%llu pts=%lld output_slot=%zu external_texture=%zu "
	     "submit_queue_depth=%zu encoder_in_flight=%d worker_wall_max_us=%llu worker_cpu_cycles=%llu",
	     (unsigned long long)stats.worker_to_submit_samples,
	     (long long)stats.worker_to_submit_pts_at_max,
	     stats.worker_to_submit_output_slot_at_max,
	     stats.worker_to_submit_external_texture_at_max,
	     stats.worker_to_submit_queue_depth_at_max,
	     stats.worker_to_submit_buffers_queued_at_max,
	     (unsigned long long)(stats.worker_to_submit_ns_max / 1000),
	     (unsigned long long)stats.worker_to_submit_cycles_at_max_wall);

	info("NVENC route/failure accounting: D3D11_direct=%llu D3D11_copy=%llu "
	     "OpenGL_staged_immediate=%llu OpenGL_staged_deferred=%llu "
	     "CPU_staged_immediate=%llu CPU_staged_deferred=%llu registration_fallback=%llu "
	     "external_map_failures=%llu input_release_failures=%llu bitstream_lock_failures=%llu "
	     "bitstream_unlock_failures=%llu correlated_slow_frames=%u.",
	     (unsigned long long)stats.direct_input_requests, (unsigned long long)stats.copy_fallback_requests,
	     (unsigned long long)stats.opengl_staged_immediate_requests,
	     (unsigned long long)stats.opengl_staged_deferred_requests,
	     (unsigned long long)stats.cpu_staged_immediate_requests, (unsigned long long)stats.cpu_staged_deferred_requests,
	     (unsigned long long)stats.direct_registration_fallbacks,
	     (unsigned long long)stats.external_input_map_failures, (unsigned long long)stats.input_release_failures,
	     (unsigned long long)stats.bitstream_lock_failures, (unsigned long long)stats.bitstream_unlock_failures,
	     stats.slow_frame_count);
	for (uint32_t i = 0; i < stats.slow_frame_count; i++) {
		const struct nvenc_frame_telemetry *x = &stats.slow_frames[i];
		info("NVENC slow frame[%u]: pts=%lld output_pts=%lld slot=%zu route=%u queue=%zu in_flight=%d "
		     "cb_queue_us=%llu texture_wait_us=%llu lookup_us=%llu keyed_us=%llu register_us=%llu "
		     "queue_us=%llu worker_us=%llu worker_cycles=%llu input_wait_us=%llu "
		     "stage_copy_us=%llu stage_sync_us=%llu d3d11_copy_us=%llu source_copy_call_us=%llu "
		     "surface_wait_us=%llu input_map_us=%llu ext_map_us=%llu "
		     "pre_api_us=%llu pre_api_cycles=%llu api_us=%llu api_cycles=%llu post_api_us=%llu mutex_us=%llu "
		     "submit_to_wait_start_us=%llu completion_wait_us=%llu completion_wait_cpu_us=%llu "
		     "submit_completion_us=%llu "
		     "bitstream_lock_us=%llu bitstream_lock_cpu_us=%llu bitstream_copy_us=%llu bitstream_unlock_us=%llu input_release_us=%llu "
		     "d3d11_unmap_us=%llu keyed_release_us=%llu lease_release_us=%llu "
		     "output_us=%llu end_to_end_us=%llu bytes=%llu picture_type=%u status=%d.",
		     i, (long long)x->pts, (long long)x->output_pts, x->output_slot, x->input_route,
		     x->submit_queue_depth, x->encoder_in_flight,
		     (unsigned long long)(x->callback_to_queue_ns/1000), (unsigned long long)(x->texture_slot_wait_ns/1000),
		     (unsigned long long)(x->texture_lookup_ns/1000), (unsigned long long)(x->keyed_mutex_wait_ns/1000),
		     (unsigned long long)(x->external_registration_ns/1000), (unsigned long long)(x->queue_wait_ns/1000),
		     (unsigned long long)(x->worker_wall_ns/1000), (unsigned long long)x->worker_cpu_cycles,
		     (unsigned long long)(x->input_slot_wait_ns/1000),
		     (unsigned long long)(x->staging_copy_ns/1000), (unsigned long long)(x->staging_sync_ns/1000),
		     (unsigned long long)(x->d3d11_copy_ns/1000), (unsigned long long)(x->source_copy_call_ns/1000),
		     (unsigned long long)(x->surface_wait_ns/1000), (unsigned long long)(x->input_map_ns/1000),
		     (unsigned long long)(x->external_input_map_ns/1000), (unsigned long long)(x->encode_pre_api_ns/1000),
		     (unsigned long long)x->encode_pre_api_cycles, (unsigned long long)(x->encode_api_ns/1000),
		     (unsigned long long)x->encode_api_cycles, (unsigned long long)(x->encode_post_api_ns/1000),
		     (unsigned long long)(x->output_mutex_wait_ns/1000),
		     (unsigned long long)(x->submit_to_event_wait_start_ns/1000),
		     (unsigned long long)(x->completion_event_wait_ns/1000),
		     (unsigned long long)(x->completion_event_wait_cpu_valid ? x->completion_event_wait_cpu_ns / 1000 : 0),
		     (unsigned long long)(x->submit_to_completion_ns/1000),
		     (unsigned long long)(x->bitstream_lock_ns/1000),
		     (unsigned long long)(x->bitstream_lock_cpu_valid ? x->bitstream_lock_cpu_ns / 1000 : 0),
		     (unsigned long long)(x->bitstream_copy_ns/1000),
		     (unsigned long long)(x->bitstream_unlock_ns/1000), (unsigned long long)(x->input_release_ns/1000),
		     (unsigned long long)(x->d3d11_input_unmap_ns/1000),
		     (unsigned long long)(x->keyed_mutex_release_ns/1000),
		     (unsigned long long)(x->gpu_texture_lease_release_ns/1000),
		     (unsigned long long)(x->output_processing_ns/1000), (unsigned long long)(x->end_to_end_ns/1000),
		     (unsigned long long)x->bytes, x->picture_type, x->nvenc_status);
	}
}

static void nvenc_destroy(void *data)
{
	struct nvenc_data *enc = data;
	bool force_session_teardown = false;

	/*
	 * Drain the encoder while its output buffers and registered resources are
	 * still valid. If draining or explicit buffer destruction fails, destroy
	 * the NVENC session first; session teardown releases any resources that
	 * could not be safely released individually.
	 */
	if (enc->iterative_enabled && (enc->encode_started || enc->iterative_frames.num)) {
		struct encoder_packet discarded_packet = {0};
		discarded_packet.timebase_num = (int32_t)enc->packet_timebase_num;

		bool received_packet = false;
		do {
			const bool flush_succeeded = nvenc_flush(enc, &discarded_packet, &received_packet);
			/*
			 * nvenc_flush() transfers the current_packet view to the caller.
			 * current_packet remains the owner and is released by the next
			 * nvenc_take_packet() or by the common teardown path below.
			 */
			if (!flush_succeeded) {
				force_session_teardown = true;
				error("Failed to drain iterative NVENC output during encoder destruction.");
				break;
			}
		} while (received_packet);
	}

	if (enc->iterative_enabled) {
		bool state_slots_clear = true;
		for (uint32_t i = 0; i < enc->iterative_state_buffer_count; i++)
			state_slots_clear = state_slots_clear && !enc->iterative_state_slots[i];

		if (enc->buffers_queued || enc->iterative_ready_outputs || enc->iterative_deferred_count ||
		    enc->iterative_frames.num || enc->dts_list.size || !state_slots_clear) {
			force_session_teardown = true;
			error("Iterative NVENC output did not drain completely; forcing session teardown.");
		}
	}

	if (!enc->iterative_enabled && !nvenc_send_eos(enc)) {
		force_session_teardown = true;
		pthread_mutex_lock(&enc->output_mutex);
		enc->output_failed = true;
		pthread_cond_broadcast(&enc->submit_cond);
		pthread_cond_broadcast(&enc->completion_cond);
		pthread_cond_broadcast(&enc->output_cond);
		pthread_mutex_unlock(&enc->output_mutex);
	}

	if (!enc->iterative_enabled && enc->output_thread_started) {
		pthread_mutex_lock(&enc->output_mutex);
		while (enc->buffers_queued && !enc->output_failed)
			pthread_cond_wait(&enc->output_cond, &enc->output_mutex);
		if (enc->output_failed) {
			error("NVENC bitstream completion failed before all submitted frames were drained.");
			force_session_teardown = true;
		}
		pthread_mutex_unlock(&enc->output_mutex);
	}

	/* Drain the queued submissions before stopping the completion worker. */
	if (!nvenc_stop_submission_thread(enc)) {
		error("Unable to join the NVENC submission worker; retaining encoder resources.");
		nvenc_log_pipeline_stats(enc);
		return;
	}

	/* Join the completion worker before releasing NVENC-owned resources. */
	if (!nvenc_stop_output_thread(enc)) {
		error("Unable to join the NVENC completion worker; retaining encoder resources to avoid use-after-free.");
		nvenc_log_pipeline_stats(enc);
		return;
	}

#ifdef _WIN32
	/* Both workers have exited; no submission or bitstream callback can still
	 * reference an external input. Any leftover core lease is now retired. */
	d3d11_retire_external_inputs(enc);
#endif

	nvenc_log_pipeline_stats(enc);

	if (enc->iterative_work_sync_initialized) {
		pthread_mutex_lock(&enc->iterative_work_mutex);
		enc->iterative_work_stop = true;
		pthread_cond_broadcast(&enc->iterative_work_cond);
		pthread_mutex_unlock(&enc->iterative_work_mutex);
		if (enc->iterative_work_thread_started) {
			if (pthread_equal(pthread_self(), enc->iterative_work_thread)) {
				error("Iterative NVENC measurement worker cannot join itself.");
				return;
			}
			int join_ret = pthread_join(enc->iterative_work_thread, NULL);
			if (join_ret != 0) {
				error("Iterative NVENC measurement worker join returned %s; waiting for its explicit exit boundary.",
				      strerror(join_ret));
				pthread_mutex_lock(&enc->iterative_work_mutex);
				while (!enc->iterative_work_thread_exited)
					pthread_cond_wait(&enc->iterative_work_cond, &enc->iterative_work_mutex);
				pthread_mutex_unlock(&enc->iterative_work_mutex);

				const int detach_ret = pthread_detach(enc->iterative_work_thread);
				if (detach_ret != 0 && detach_ret != EINVAL)
					error("Unable to detach exited iterative NVENC measurement worker: %s",
					      strerror(detach_ret));
			}
			enc->iterative_work_thread_started = false;
		}
		for (size_t i = 0; i < enc->iterative_work_queue.num; i++) {
			struct nvenc_iterative_work *work = enc->iterative_work_queue.array[i];
			bfree(work->output.data);
				bfree(work);
		}
		for (size_t i = 0; i < enc->iterative_result_queue.num; i++) {
			struct nvenc_iterative_work *work = enc->iterative_result_queue.array[i];
			bfree(work->output.data);
				bfree(work);
		}
		da_free(enc->iterative_work_queue);
		da_free(enc->iterative_result_queue);
	}

	if (!force_session_teardown) {
		for (size_t i = 0; i < enc->bitstreams.num; i++) {
			if (!nv_bitstream_free(enc, &enc->bitstreams.array[i])) {
				error("NVENC bitstream-buffer destruction failed; forcing session teardown.");
				force_session_teardown = true;
				break;
			}
		}
	}

	if (force_session_teardown) {
		if (enc->session) {
			NVENCSTATUS status = nv.nvEncDestroyEncoder(enc->session);
			if (NV_FAILED(status)) {
				nv_failed(enc->encoder, status, __FUNCTION__, "nvEncDestroyEncoder(forced teardown)");
				error("NVENC session destruction failed; retaining encoder and CUDA resources to avoid use-after-free.");
				return;
			}
			enc->session = NULL;
		}

		/* The destroyed session owns any output buffers or registrations that
		 * could not be released through their individual API calls. */
		for (size_t i = 0; i < enc->bitstreams.num; i++) {
			enc->bitstreams.array[i].ptr = NULL;
#ifdef _WIN32
			if (enc->bitstreams.array[i].completion_event)
				CloseHandle(enc->bitstreams.array[i].completion_event);
			enc->bitstreams.array[i].completion_event = NULL;
			enc->bitstreams.array[i].event_registered = false;
#endif
		}
		for (size_t i = 0; i < enc->surfaces.num; i++) {
			enc->surfaces.array[i].mapped_res = NULL;
			enc->surfaces.array[i].res = NULL;
			enc->surfaces.array[i].iterative_busy = false;
		}
		for (size_t i = 0; i < enc->recon_surfaces.num; i++) {
			enc->recon_surfaces.array[i].mapped_res = NULL;
			enc->recon_surfaces.array[i].res = NULL;
		}
	}

#ifdef _WIN32
	if (!d3d11_free_textures(enc)) {
		/*
		 * Some resources may still be registered/mapped by the live NVENC
		 * session. Keep their COM references and retry after DestroyEncoder.
		 */
		warn("D3D11 input texture cleanup is incomplete before NVENC session teardown; retrying after session destruction.");
	}
#endif
	for (size_t i = 0; i < enc->iterative_frames.num; i++) {
		struct nvenc_iterative_frame *frame = enc->iterative_frames.array[i];
		nvenc_iterative_release_frame(enc, frame, false);
		bfree(frame);
	}
	da_free(enc->iterative_frames);
	cuda_free_recon_surfaces(enc);
#ifndef _WIN32
	const bool cuda_surfaces_released = cuda_free_surfaces(enc);
	/* Retry an earlier stop-hook failure only after destination arrays and
	 * staging streams were successfully released. If they remain, retain the
	 * OpenGL source registrations until the post-session retry below. */
	if (cuda_surfaces_released && cuda_opengl_free(enc) && enc->texture_cleanup_failed) {
		obs_encoder_clear_gpu_texture_cleanup_failure(enc->encoder);
		enc->texture_cleanup_failed = false;
	}
#else
	cuda_free_surfaces(enc);
#endif

	if (enc->session) {
		NVENCSTATUS status = nv.nvEncDestroyEncoder(enc->session);
		if (NV_FAILED(status)) {
			/* Registered resources have already been released where possible.
			 * Retain the remaining context if the driver refuses session teardown. */
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncDestroyEncoder");
			error("NVENC session destruction failed; retaining encoder and CUDA resources to avoid use-after-free.");
			return;
		}
		enc->session = NULL;
	}

#ifdef _WIN32
	/*
	 * Retry private D3D11 input and deferred texture cleanup after the session
	 * has released registrations that the pre-session unregister attempt could
	 * not remove. A failed retry must retain the backend context and COM refs.
	 */
	if (!d3d11_free_textures(enc)) {
		error("D3D11 private input textures remain registered or owned after NVENC session teardown; retaining encoder resources.");
		return;
	}
#endif

	/* Retry CUDA surfaces and pinned staging after NVENC has dropped every
	 * remaining registration. This is needed on Windows soft-encoder fallback as
	 * well as the non-Windows OpenGL path; the first pre-session cleanup attempt
	 * may have had registrations rejected while NVENC still owned them. */
	if (!cuda_free_surfaces(enc)) {
		error("CUDA input surfaces or pinned staging could not be fully released after NVENC session teardown; retaining encoder resources.");
		return;
	}

#ifdef _WIN32
	/* Do not release the device/context or texture array while NVENC still
	 * owns a registration or mapped resource. CUDA soft surfaces have already
	 * been retried above; this releases the D3D11 shared-texture path. */
	if (!d3d11_free_textures(enc)) {
		error("D3D11 input textures remain registered after NVENC session teardown; retaining encoder resources.");
		return;
	}
#else
	/* OpenGL source registrations are released only after staging streams and
	 * destination arrays have been destroyed successfully. */
	if (cuda_opengl_free(enc)) {
		if (enc->texture_cleanup_failed) {
			obs_encoder_clear_gpu_texture_cleanup_failure(enc->encoder);
			enc->texture_cleanup_failed = false;
		}
	} else {
		/* Explicit unregister failed, but the staging streams and NVENC
		 * registrations have already been drained. Keep the source pool alive
		 * until cuda_ctx_free() destroys the context and its CUgraphicsResource
		 * objects as a final driver-supported release path. */
		warn("OpenGL source unregister failed; deferring release to CUDA context destruction.");
	}
#endif

	if (!cuda_free_recon_surfaces(enc)) {
		error("CUDA reconstructed-frame resources remain registered or allocated after NVENC session teardown; retaining encoder resources.");
		return;
	}

#ifdef _WIN32
	if (!d3d11_free(enc)) {
		error("D3D11 shared input texture registrations or references could not be released; retaining encoder resources.");
		return;
	}
	if (enc->texture_cleanup_failed) {
		obs_encoder_clear_gpu_texture_cleanup_failure(enc->encoder);
		enc->texture_cleanup_failed = false;
	}
#endif
	if (!cuda_ctx_free(enc)) {
		error("CUDA context or pinned input registrations could not be released; retaining encoder resources.");
		return;
	}
#ifndef _WIN32
	/* A successful context destruction also destroys any GL interop
	 * registrations which could not be explicitly unregistered above. */
	if (enc->texture_cleanup_failed) {
		obs_encoder_clear_gpu_texture_cleanup_failure(enc->encoder);
		enc->texture_cleanup_failed = false;
	}
#endif

	bfree(enc->header);
	bfree(enc->sei);
	bfree(enc->roi_map);
	bfree(enc->iterative_candidate_map);

#ifdef NVENC_13_0_OR_LATER
	if (enc->mdi)
		bfree(enc->mdi);
	if (enc->cll)
		bfree(enc->cll);
#endif

	deque_free(&enc->dts_list);

	if (enc->current_packet_valid)
		bfree(enc->current_packet.data);
	for (size_t i = 0; i < enc->packets.num; i++)
		bfree(enc->packets.array[i].data);
	da_free(enc->packets);

	da_free(enc->recon_surfaces);
	da_free(enc->staging_surfaces);
	da_free(enc->surfaces);
	da_free(enc->input_textures);
	da_free(enc->bitstreams);
#ifdef _WIN32
	da_free(enc->textures);
	da_free(enc->pending_textures);
#endif
	obs_free_options(enc->props.opts);
	obs_data_release(enc->props.data);

#ifdef _WIN32
	if (enc->output_stop_event) {
		CloseHandle(enc->output_stop_event);
		enc->output_stop_event = NULL;
	}
#endif
	bfree(enc->iterative_recon_readback);
	enc->iterative_recon_readback = NULL;
	enc->iterative_recon_readback_size = 0;
	if (enc->iterative_work_sync_initialized) {
		pthread_cond_destroy(&enc->iterative_work_cond);
		pthread_mutex_destroy(&enc->iterative_work_mutex);
		enc->iterative_work_sync_initialized = false;
	}
	if (enc->output_sync_initialized) {
		pthread_cond_destroy(&enc->completion_cond);
		pthread_cond_destroy(&enc->submit_cond);
		pthread_cond_destroy(&enc->output_cond);
		pthread_mutex_destroy(&enc->output_mutex);
		enc->output_sync_initialized = false;
	}

	bfree(enc);
}

static bool nvenc_get_sequence_header(struct nvenc_data *enc)
{
	if (!enc->first_packet)
		return true;

	NV_ENC_SEQUENCE_PARAM_PAYLOAD payload = {0};
	uint8_t buffer[NV_MAX_SEQ_HDR_LEN] = {0};
	uint32_t size = 0;

	payload.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
	payload.spsppsBuffer = buffer;
	payload.inBufferSize = sizeof(buffer);
	payload.outSPSPPSPayloadSize = &size;

	if (NV_FAILED(nv.nvEncGetSequenceParams(enc->session, &payload))) {
		error("Failed to retrieve NVENC sequence parameters.");
		return false;
	}
	if (!size || size > sizeof(buffer)) {
		error("Invalid NVENC sequence header size: %u (maximum %zu)", size, sizeof(buffer));
		return false;
	}

	enc->header = bmemdup(buffer, size);
	if (!enc->header)
		return false;

	enc->header_size = size;
	enc->first_packet = false;
	return true;
}

static bool get_encoded_packet(struct nvenc_data *enc)
{
	const uint64_t output_processing_start_ns = os_gettime_ns();
	uint64_t bitstream_lock_call_ns = 0, bitstream_lock_cpu_ns = 0;
	bool bitstream_lock_cpu_valid = false;
	uint64_t bitstream_copy_ns = 0, bitstream_unlock_ns = 0, input_release_ns = 0;
	void *s = enc->session;

	size_t cur_bs_idx = enc->cur_bitstream;
	struct nv_bitstream *bs = &enc->bitstreams.array[cur_bs_idx];
	const size_t input_surface_index = bs->input_surface_index;
#ifdef _WIN32
	const size_t external_texture_index = bs->external_texture_index;
	struct nv_texture *nvtex = (enc->non_texture || external_texture_index != SIZE_MAX)
				      ? NULL
				      : &enc->textures.array[input_surface_index];
	struct nv_cuda_surface *surf = enc->non_texture ? &enc->surfaces.array[input_surface_index] : NULL;
#else
	struct nv_cuda_surface *surf = &enc->surfaces.array[input_surface_index];
#endif

		/* ---------------- */

		if (!nvenc_get_sequence_header(enc))
			return false;

		NV_ENC_LOCK_BITSTREAM lock = {NV_ENC_LOCK_BITSTREAM_VER};
		lock.outputBitstream = bs->ptr;
		/*
		 * The completion event has already signalled for this output buffer.
		 * Let NVENC perform its normal lock wait on this dedicated worker,
		 * rather than polling LOCK_BUSY and imposing an arbitrary 100 ms limit.
		 */
		lock.doNotWait = false;

		const uint64_t bitstream_lock_start_ns = os_gettime_ns();
		uint64_t bitstream_lock_cpu_start_ns = 0, bitstream_lock_cpu_end_ns = 0;
		const bool bitstream_lock_cpu_start_valid =
			nvenc_get_thread_cpu_time_ns(&bitstream_lock_cpu_start_ns);
		NVENCSTATUS lock_status = nv.nvEncLockBitstream(s, &lock);
		bitstream_lock_call_ns = os_gettime_ns() - bitstream_lock_start_ns;
		const bool bitstream_lock_cpu_end_valid = nvenc_get_thread_cpu_time_ns(&bitstream_lock_cpu_end_ns);
		bitstream_lock_cpu_valid = bitstream_lock_cpu_start_valid && bitstream_lock_cpu_end_valid &&
					   bitstream_lock_cpu_end_ns >= bitstream_lock_cpu_start_ns;
		if (bitstream_lock_cpu_valid)
			bitstream_lock_cpu_ns = bitstream_lock_cpu_end_ns - bitstream_lock_cpu_start_ns;
		if (NV_FAILED(lock_status)) {
			nvenc_stat_increment(enc, &enc->pipeline_stats.bitstream_lock_failures);
			nv_failed(enc->encoder, lock_status, __FUNCTION__, "nvEncLockBitstream");
			return false;
		}
		struct nvenc_packet output = {0};
		if (lock.bitstreamSizeInBytes) {
			const uint64_t bitstream_copy_start_ns = os_gettime_ns();
			output.data = bmemdup(lock.bitstreamBufferPtr, lock.bitstreamSizeInBytes);
			bitstream_copy_ns = os_gettime_ns() - bitstream_copy_start_ns;
			if (!output.data) {
				nv.nvEncUnlockBitstream(s, bs->ptr);
				return false;
			}
			output.size = lock.bitstreamSizeInBytes;
		}
		output.pts = (int64_t)lock.outputTimeStamp;
		output.keyframe = lock.pictureType == NV_ENC_PIC_TYPE_IDR;

		switch (lock.pictureType) {
		case NV_ENC_PIC_TYPE_I:
		case NV_ENC_PIC_TYPE_BI:
		case NV_ENC_PIC_TYPE_IDR:
#ifdef NVENC_12_2_OR_LATER
		case NV_ENC_PIC_TYPE_SWITCH:
#endif
			output.priority = OBS_NAL_PRIORITY_HIGHEST;
			break;
		case NV_ENC_PIC_TYPE_P:
			output.priority = OBS_NAL_PRIORITY_HIGH;
			break;
		case NV_ENC_PIC_TYPE_B:
		case NV_ENC_PIC_TYPE_NONREF_P:
			output.priority = OBS_NAL_PRIORITY_DISPOSABLE;
			break;
		default:
			output.priority = OBS_NAL_PRIORITY_DISPOSABLE;
		}

		const uint64_t bitstream_unlock_start_ns = os_gettime_ns();
		NVENCSTATUS unlock_status = nv.nvEncUnlockBitstream(s, bs->ptr);
		bitstream_unlock_ns = os_gettime_ns() - bitstream_unlock_start_ns;
		if (NV_FAILED(unlock_status)) {
			nvenc_stat_increment(enc, &enc->pipeline_stats.bitstream_unlock_failures);
			nv_failed(enc->encoder, unlock_status, __FUNCTION__, "nvEncUnlockBitstream");
			bfree(output.data);
			return false;
		}

		/*
		 * Do not publish a packet until the input resource has been unmapped.
		 * A failed unmap is a fatal encoder error; exposing the packet first
		 * would allow OBS to consume output from an encoder whose resource
		 * ownership has not been returned successfully.
		 */
		const uint64_t input_release_start_ns = os_gettime_ns();
#ifdef _WIN32
		if (external_texture_index != SIZE_MAX) {
			if (enc->pipeline_stats.bitstream_locks < 4) {
				blog(LOG_INFO,
				     "NVENC bitstream completion reached: bitstream=%zu external_texture=%zu pts=%lld bytes=%u.",
				     cur_bs_idx, external_texture_index, (long long)output.pts, lock.bitstreamSizeInBytes);
			}
			if (!d3d11_complete_external_input(enc, external_texture_index,
					  bs->telemetry.valid ? &bs->telemetry : NULL)) {
				nvenc_stat_increment(enc, &enc->pipeline_stats.input_release_failures);
				bfree(output.data);
				return false;
			}
			bs->external_texture_index = SIZE_MAX;
		} else if (nvtex && nvtex->mapped_res) {
			NVENCSTATUS err = nv.nvEncUnmapInputResource(s, nvtex->mapped_res);
			if (nv_failed(enc->encoder, err, __FUNCTION__, "unmap")) {
				nvenc_stat_increment(enc, &enc->pipeline_stats.input_release_failures);
				bfree(output.data);
				return false;
			}
			nvtex->mapped_res = NULL;
		}
#endif
		/* ---------------- */

		if (surf && surf->mapped_res) {
			NVENCSTATUS err = nv.nvEncUnmapInputResource(s, surf->mapped_res);
			if (nv_failed(enc->encoder, err, __FUNCTION__, "unmap")) {
				nvenc_stat_increment(enc, &enc->pipeline_stats.input_release_failures);
				bfree(output.data);
				return false;
			}
			surf->mapped_res = NULL;
		}
		input_release_ns = os_gettime_ns() - input_release_start_ns;

		/* ---------------- */

		int64_t dts = 0;
		const uint64_t completed_ns = os_gettime_ns();
		const uint64_t output_processing_ns = completed_ns - output_processing_start_ns;
		pthread_mutex_lock(&enc->output_mutex);
		enc->pipeline_stats.bitstream_locks++;
		enc->pipeline_stats.bitstream_lock_call_ns_total += bitstream_lock_call_ns;
		if (bitstream_lock_call_ns > enc->pipeline_stats.bitstream_lock_call_ns_max)
			enc->pipeline_stats.bitstream_lock_call_ns_max = bitstream_lock_call_ns;
		enc->pipeline_stats.bitstream_lock_call_samples++;
		nvenc_record_latency_histogram(enc->pipeline_stats.bitstream_lock_call_histogram,
					       bitstream_lock_call_ns);
		enc->pipeline_stats.bitstream_lock_histogram_samples++;
		if (bitstream_lock_cpu_valid) {
			enc->pipeline_stats.bitstream_lock_cpu_ns_total += bitstream_lock_cpu_ns;
			if (bitstream_lock_cpu_ns > enc->pipeline_stats.bitstream_lock_cpu_ns_max)
				enc->pipeline_stats.bitstream_lock_cpu_ns_max = bitstream_lock_cpu_ns;
			enc->pipeline_stats.bitstream_lock_cpu_ns_samples++;
		}
		enc->pipeline_stats.output_processing_ns_total += output_processing_ns;
		if (output_processing_ns > enc->pipeline_stats.output_processing_ns_max)
			enc->pipeline_stats.output_processing_ns_max = output_processing_ns;
		enc->pipeline_stats.output_processing_samples++;
		nvenc_record_latency_histogram(enc->pipeline_stats.output_processing_histogram,
					       output_processing_ns);
		if (bs->telemetry.valid) {
			bs->telemetry.output_pts = output.pts;
			bs->telemetry.picture_type = (uint32_t)lock.pictureType;
			bs->telemetry.bytes = lock.bitstreamSizeInBytes;
			bs->telemetry.bitstream_lock_ns = bitstream_lock_call_ns;
			bs->telemetry.bitstream_lock_cpu_ns = bitstream_lock_cpu_valid ? bitstream_lock_cpu_ns : 0;
			bs->telemetry.bitstream_lock_cpu_valid = bitstream_lock_cpu_valid;
			bs->telemetry.bitstream_copy_ns = bitstream_copy_ns;
			bs->telemetry.bitstream_unlock_ns = bitstream_unlock_ns;
			bs->telemetry.input_release_ns = input_release_ns;
			if (bs->telemetry.d3d11_input_unmap_ns) {
				nvenc_record_latency_histogram(enc->pipeline_stats.d3d11_input_unmap_histogram,
						       bs->telemetry.d3d11_input_unmap_ns);
				enc->pipeline_stats.d3d11_input_unmap_histogram_samples++;
			}
			if (bs->telemetry.keyed_mutex_release_ns) {
				nvenc_record_latency_histogram(enc->pipeline_stats.keyed_mutex_release_histogram,
						       bs->telemetry.keyed_mutex_release_ns);
				enc->pipeline_stats.keyed_mutex_release_histogram_samples++;
			}
			if (bs->telemetry.gpu_texture_lease_release_ns) {
				nvenc_record_latency_histogram(enc->pipeline_stats.gpu_texture_lease_release_histogram,
						       bs->telemetry.gpu_texture_lease_release_ns);
				enc->pipeline_stats.gpu_texture_lease_release_histogram_samples++;
			}
			bs->telemetry.output_processing_ns = output_processing_ns;
			bs->telemetry.completed_ns = completed_ns;
			const uint64_t start_ns = bs->telemetry.callback_start_ns ? bs->telemetry.callback_start_ns : bs->telemetry.queued_ns;
			bs->telemetry.end_to_end_ns = start_ns && completed_ns >= start_ns ? completed_ns - start_ns : 0;
			nvenc_record_slow_frame_locked(&enc->pipeline_stats, &bs->telemetry);
		}
		if (enc->buffers_queued <= 0 || enc->dts_list.size < sizeof(dts)) {
			pthread_mutex_unlock(&enc->output_mutex);
			bfree(output.data);
			error("NVENC produced output without a matching queued frame and DTS entry.");
			return false;
		}
		deque_pop_front(&enc->dts_list, &dts, sizeof(dts));
		if (output.data) {
			output.dts = dts;
			da_push_back(enc->packets, &output);
			enc->pipeline_stats.packets_produced++;
			enc->pipeline_stats.bytes_produced += output.size;
		} else {
			enc->pipeline_stats.empty_outputs++;
			bfree(output.data);
		}
		if (++enc->cur_bitstream == enc->buf_count)
			enc->cur_bitstream = 0;
		enc->buffers_queued--;
#ifdef _WIN32
		if (nvtex)
			nvtex->busy = false;
		else
#endif
			if (surf)
				surf->busy = false;
		enc->output_processing = false;
		pthread_cond_broadcast(&enc->submit_cond);
		pthread_cond_broadcast(&enc->output_cond);
		pthread_mutex_unlock(&enc->output_mutex);

	return true;
}

static bool nvenc_find_free_input_slot_locked(struct nvenc_data *enc, size_t *input_surface_index)
{
	for (size_t i = 0; i < enc->input_surface_count; i++) {
		if (enc->iterative_enabled) {
			if (enc->surfaces.array[i].iterative_busy)
				continue;
			enc->surfaces.array[i].iterative_busy = true;
		} else {
#ifdef _WIN32
			if (!enc->non_texture) {
				if (enc->textures.array[i].busy)
					continue;
				enc->textures.array[i].busy = true;
			} else
#endif
			{
				if (enc->surfaces.array[i].busy)
					continue;
				enc->surfaces.array[i].busy = true;
			}
		}
		*input_surface_index = i;
		return true;
	}
	return false;
}

bool nvenc_acquire_input_slot(struct nvenc_data *enc, size_t *input_surface_index)
{
	if (!enc || !input_surface_index)
		return false;

	pthread_mutex_lock(&enc->output_mutex);
	enc->pipeline_stats.input_callbacks++;
	if (enc->submit_stop || enc->output_stop || enc->output_failed || enc->iterative_flushing) {
		pthread_mutex_unlock(&enc->output_mutex);
		return false;
	}

	const bool found = nvenc_find_free_input_slot_locked(enc, input_surface_index);
	if (!found)
		enc->pipeline_stats.input_slots_unavailable++;
	pthread_mutex_unlock(&enc->output_mutex);
	return found;
}

/* Only the submission worker waits here; producer and render threads enqueue retained work. */
bool nvenc_wait_acquire_input_slot(struct nvenc_data *enc, size_t *input_surface_index)
{
	if (!enc || !input_surface_index)
		return false;

	pthread_mutex_lock(&enc->output_mutex);
	for (;;) {
		if (enc->submit_stop || enc->output_stop || enc->output_failed || enc->iterative_flushing) {
			pthread_mutex_unlock(&enc->output_mutex);
			return false;
		}
		if (nvenc_find_free_input_slot_locked(enc, input_surface_index)) {
			pthread_mutex_unlock(&enc->output_mutex);
			return true;
		}
		/* A latched retention failure closes the lane to new inputs. Its
		 * accepted requests may continue waiting for a surface during the
		 * drain window, but must not hold encoder teardown past that boundary. */
		if (enc->retention_failed && enc->retention_drain_closed) {
			pthread_mutex_unlock(&enc->output_mutex);
			return false;
		}
		enc->pipeline_stats.input_slots_unavailable++;
		pthread_cond_wait(&enc->submit_cond, &enc->output_mutex);
	}
}

void nvenc_release_input_slot(struct nvenc_data *enc, size_t input_surface_index)
{
	if (!enc || input_surface_index >= enc->input_surface_count)
		return;

	pthread_mutex_lock(&enc->output_mutex);
	if (enc->iterative_enabled) {
		enc->surfaces.array[input_surface_index].iterative_busy = false;
	} else {
#ifdef _WIN32
		if (!enc->non_texture)
			enc->textures.array[input_surface_index].busy = false;
		else
#endif
			enc->surfaces.array[input_surface_index].busy = false;
	}
	pthread_cond_broadcast(&enc->submit_cond);
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
}

#ifdef _WIN32
bool nvenc_acquire_pending_texture_slot(struct nvenc_data *enc, size_t *pending_texture_index)
{
	if (!enc || !pending_texture_index || enc->iterative_enabled)
		return false;

	pthread_mutex_lock(&enc->output_mutex);
	if (enc->submit_stop || enc->output_stop || enc->output_failed || enc->iterative_flushing) {
		pthread_mutex_unlock(&enc->output_mutex);
		return false;
	}

	for (size_t i = 0; i < enc->pending_textures.num; i++) {
		if (enc->pending_textures.array[i].busy)
			continue;
		enc->pending_textures.array[i].busy = true;
		*pending_texture_index = i;
		pthread_mutex_unlock(&enc->output_mutex);
		return true;
	}

	enc->pipeline_stats.deferred_frame_queue_exhausted++;
	pthread_mutex_unlock(&enc->output_mutex);
	return false;
}

void nvenc_release_pending_texture_slot(struct nvenc_data *enc, size_t pending_texture_index)
{
	if (!enc || pending_texture_index >= enc->pending_textures.num)
		return;

	pthread_mutex_lock(&enc->output_mutex);
	enc->pending_textures.array[pending_texture_index].busy = false;
	pthread_cond_broadcast(&enc->submit_cond);
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
}

/*
 * A D3D11 callback runs on its encoder's isolated GPU lane worker, not on the
 * OBS render or UI thread. When both retained-input pools are full, wait here
 * for the submission/completion workers to return a slot instead of turning
 * temporary NVENC backpressure into an immediate recording failure.
 *
 * The source lane texture remains owned by the caller while this waits. The
 * finite timeout keeps a stalled NVENC worker from holding the lane forever;
 * output-worker failure and shutdown broadcast output_cond and terminate the
 * wait immediately.
 */
#define NVENC_TEXTURE_RETENTION_WAIT_TIMEOUT_MS 5000U
#define NVENC_TEXTURE_RETENTION_DRAIN_TIMEOUT_MS 20000U

bool nvenc_wait_acquire_texture_slot(struct nvenc_data *enc, size_t *input_surface_index,
				     size_t *pending_texture_index, bool *retention_failed)
{
	if (!enc || !input_surface_index || !pending_texture_index || !retention_failed ||
	    enc->non_texture || enc->iterative_enabled || !enc->output_sync_initialized)
		return false;

	*input_surface_index = SIZE_MAX;
	*pending_texture_index = SIZE_MAX;
	*retention_failed = false;

	const uint64_t wait_start_ns = os_gettime_ns();
	bool wait_started = false;
	int wait_error = 0;

	pthread_mutex_lock(&enc->output_mutex);
	enc->pipeline_stats.input_callbacks++;

	for (;;) {
		if (enc->submit_stop || enc->output_stop || enc->output_failed || enc->iterative_flushing) {
			if (wait_started) {
				const uint64_t wait_ns = os_gettime_ns() - wait_start_ns;
				enc->pipeline_stats.retention_wait_ns_total += wait_ns;
				if (wait_ns > enc->pipeline_stats.retention_wait_ns_max)
					enc->pipeline_stats.retention_wait_ns_max = wait_ns;
				enc->pipeline_stats.retention_wait_samples++;
			}
			pthread_mutex_unlock(&enc->output_mutex);
			return false;
		}

		/*
		 * Once the first retention failure closes the GPU lane, callbacks that
		 * reach this function are descriptors already accepted by that lane.
		 * Continue retaining those frames while NVENC drains; do not reject the
		 * entire accepted queue merely because new source frames are disabled.
		 */
		if (nvenc_find_free_input_slot_locked(enc, input_surface_index)) {
			if (wait_started) {
				const uint64_t wait_ns = os_gettime_ns() - wait_start_ns;
				enc->pipeline_stats.retention_wait_ns_total += wait_ns;
				if (wait_ns > enc->pipeline_stats.retention_wait_ns_max)
					enc->pipeline_stats.retention_wait_ns_max = wait_ns;
				enc->pipeline_stats.retention_wait_samples++;
			}

			if (!enc->retention_failed) {
				size_t busy_pending_slots = 0;
				for (size_t i = 0; i < enc->pending_textures.num; i++)
					busy_pending_slots += enc->pending_textures.array[i].busy ? 1U : 0U;
				const int recovered_in_flight_limit =
					enc->buf_count / 2U > 0 ? (int)(enc->buf_count / 2U) : 1;
				if (!enc->submit_queue.num && !enc->submit_processing && !busy_pending_slots &&
				    enc->buffers_queued <= recovered_in_flight_limit && enc->output_pending <= 1 &&
				    !enc->output_processing)
					enc->retention_stall_started_ns = 0;
			}

			pthread_mutex_unlock(&enc->output_mutex);
			return true;
		}

		/* Once the accepted-frame drain deadline closes, only an input
		 * surface that is already free can still be submitted. Reserving another
		 * deferred texture would only create work the submission worker cannot
		 * promote before teardown. */
		if (enc->retention_failed && enc->retention_drain_closed) {
			pthread_mutex_unlock(&enc->output_mutex);
			return false;
		}

		for (size_t i = 0; i < enc->pending_textures.num; i++) {
			if (enc->pending_textures.array[i].busy)
				continue;
			enc->pending_textures.array[i].busy = true;
			*pending_texture_index = i;

			if (wait_started) {
				const uint64_t wait_ns = os_gettime_ns() - wait_start_ns;
				enc->pipeline_stats.retention_wait_ns_total += wait_ns;
				if (wait_ns > enc->pipeline_stats.retention_wait_ns_max)
					enc->pipeline_stats.retention_wait_ns_max = wait_ns;
				enc->pipeline_stats.retention_wait_samples++;
			}

			if (!enc->retention_failed) {
				size_t busy_pending_slots = 0;
				for (size_t pending = 0; pending < enc->pending_textures.num; pending++)
					busy_pending_slots += enc->pending_textures.array[pending].busy ? 1U : 0U;
				const int recovered_in_flight_limit =
					enc->buf_count / 2U > 0 ? (int)(enc->buf_count / 2U) : 1;
				if (!enc->submit_queue.num && !enc->submit_processing &&
				    busy_pending_slots <= 1U && enc->buffers_queued <= recovered_in_flight_limit &&
				    enc->output_pending <= 1 && !enc->output_processing)
					enc->retention_stall_started_ns = 0;
			}

			pthread_mutex_unlock(&enc->output_mutex);
			return true;
		}

		if (!wait_started) {
			wait_started = true;
			enc->pipeline_stats.input_slots_unavailable++;
			enc->pipeline_stats.deferred_frame_queue_exhausted++;
			if (!enc->retention_failed && !enc->retention_stall_started_ns)
				enc->retention_stall_started_ns = os_gettime_ns();
			if (enc->retention_failed && !enc->retention_drain_started_ns)
				enc->retention_drain_started_ns = os_gettime_ns();
		}

		const uint64_t now_ns = os_gettime_ns();
		const bool draining_accepted_frames = enc->retention_failed;
		const uint64_t episode_start_ns = draining_accepted_frames ? enc->retention_drain_started_ns
									     : enc->retention_stall_started_ns;
		const uint64_t timeout_ns =
			(uint64_t)(draining_accepted_frames ? NVENC_TEXTURE_RETENTION_DRAIN_TIMEOUT_MS
						    : NVENC_TEXTURE_RETENTION_WAIT_TIMEOUT_MS) *
			1000000ULL;
		const uint64_t elapsed_ns = now_ns - episode_start_ns;
		if (elapsed_ns >= timeout_ns) {
			wait_error = ETIMEDOUT;
			break;
		}

		const uint64_t remaining_ns = timeout_ns - elapsed_ns;
		struct timespec deadline = {0};
		if (timespec_get(&deadline, TIME_UTC) != TIME_UTC) {
			wait_error = EINVAL;
			break;
		}
		deadline.tv_sec += (time_t)(remaining_ns / 1000000000ULL);
		deadline.tv_nsec += (long)(remaining_ns % 1000000000ULL);
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}

		wait_error = pthread_cond_timedwait(&enc->output_cond, &enc->output_mutex, &deadline);
		if (wait_error == ETIMEDOUT)
			wait_error = 0; /* Recheck the monotonic episode deadline, not the wall clock. */
		else if (wait_error != 0)
			break;
	}

	const uint64_t wait_ns = os_gettime_ns() - wait_start_ns;
	const bool first_failure = !enc->retention_failed;
	const uint64_t episode_start_ns =
		first_failure ? enc->retention_stall_started_ns : enc->retention_drain_started_ns;
	const uint64_t episode_ns = episode_start_ns ? os_gettime_ns() - episode_start_ns : wait_ns;
	enc->pipeline_stats.retention_wait_ns_total += wait_ns;
	if (wait_ns > enc->pipeline_stats.retention_wait_ns_max)
		enc->pipeline_stats.retention_wait_ns_max = wait_ns;
	enc->pipeline_stats.retention_wait_samples++;
	if (first_failure) {
		enc->retention_failed = true;
		enc->retention_drain_started_ns = os_gettime_ns();
		enc->pipeline_stats.retention_wait_timeouts++;
		*retention_failed = true;
	} else {
		if (wait_error == ETIMEDOUT)
			enc->pipeline_stats.retention_drain_timeouts++;
		enc->retention_drain_closed = true;
	}
	pthread_cond_broadcast(&enc->submit_cond);
	pthread_cond_broadcast(&enc->output_cond);

	size_t busy_input_slots = 0;
	for (size_t i = 0; i < enc->input_surface_count && i < enc->textures.num; i++)
		busy_input_slots += enc->textures.array[i].busy ? 1U : 0U;
	size_t busy_deferred_slots = 0;
	for (size_t i = 0; i < enc->pending_textures.num; i++)
		busy_deferred_slots += enc->pending_textures.array[i].busy ? 1U : 0U;

	const size_t queued_requests = enc->submit_queue.num;
	const int buffers_queued = enc->buffers_queued;
	const uint32_t output_pending = enc->output_pending;
	const bool output_processing = enc->output_processing;
	const bool submit_processing = enc->submit_processing;
	const bool output_failed = enc->output_failed;
	const uint64_t completion_timeouts = enc->pipeline_stats.completion_timeouts;
	const uint64_t completion_errors = enc->pipeline_stats.completion_errors;
	const uint64_t submission_errors = enc->pipeline_stats.submission_errors;
	pthread_mutex_unlock(&enc->output_mutex);

	if (first_failure) {
		error("NVENC input retention failed: deadline_ms=%u elapsed_ms=%llu callback_wait_ms=%llu wait_error=%d "
		      "input_slots=%zu/%u deferred_slots=%zu/%zu queued_requests=%zu buffers_queued=%d "
		      "output_pending=%u output_processing=%s submit_processing=%s output_failed=%s "
		      "completion_timeouts=%llu completion_errors=%llu submission_errors=%llu. "
		      "Closing the lane to new frames; draining its already accepted frames for up to %u ms.",
		      NVENC_TEXTURE_RETENTION_WAIT_TIMEOUT_MS, (unsigned long long)(episode_ns / 1000000ULL),
		      (unsigned long long)(wait_ns / 1000000ULL), wait_error, busy_input_slots, enc->input_surface_count,
		      busy_deferred_slots, enc->pending_textures.num, queued_requests, buffers_queued, output_pending,
		      output_processing ? "true" : "false", submit_processing ? "true" : "false",
		      output_failed ? "true" : "false", (unsigned long long)completion_timeouts,
		      (unsigned long long)completion_errors, (unsigned long long)submission_errors,
		      NVENC_TEXTURE_RETENTION_DRAIN_TIMEOUT_MS);
		obs_encoder_set_last_error(
			enc->encoder,
			"NVENC input and deferred-frame capacity did not recover within 5 seconds. Recording is stopping; previously accepted lane frames will be drained.");
	} else {
		error("NVENC accepted-frame drain timed out: deadline_ms=%u elapsed_ms=%llu callback_wait_ms=%llu wait_error=%d "
		      "input_slots=%zu/%u deferred_slots=%zu/%zu queued_requests=%zu buffers_queued=%d "
		      "output_pending=%u output_processing=%s submit_processing=%s output_failed=%s "
		      "completion_timeouts=%llu completion_errors=%llu submission_errors=%llu.",
		      NVENC_TEXTURE_RETENTION_DRAIN_TIMEOUT_MS, (unsigned long long)(episode_ns / 1000000ULL),
		      (unsigned long long)(wait_ns / 1000000ULL), wait_error, busy_input_slots, enc->input_surface_count,
		      busy_deferred_slots, enc->pending_textures.num, queued_requests, buffers_queued, output_pending,
		      output_processing ? "true" : "false", submit_processing ? "true" : "false",
		      output_failed ? "true" : "false", (unsigned long long)completion_timeouts,
		      (unsigned long long)completion_errors, (unsigned long long)submission_errors);
		obs_encoder_set_last_error(
			enc->encoder,
			"NVENC could not drain previously accepted frames within the retention drain limit; see the NVENC diagnostics in the log.");
	}
	return false;
}
#endif

bool nvenc_acquire_staging_slot(struct nvenc_data *enc, size_t *staging_surface_index)
{
	if (!enc || !staging_surface_index || !enc->staging_surfaces.num)
		return false;

	pthread_mutex_lock(&enc->output_mutex);
	if (enc->submit_stop || enc->output_stop || enc->output_failed || enc->iterative_flushing) {
		pthread_mutex_unlock(&enc->output_mutex);
		return false;
	}

	bool found = false;
	for (size_t i = 0; i < enc->staging_surfaces.num; i++) {
		if (enc->staging_surfaces.array[i].busy)
			continue;
		enc->staging_surfaces.array[i].busy = true;
		*staging_surface_index = i;
		found = true;
		break;
	}

	if (!found)
		enc->pipeline_stats.deferred_frame_queue_exhausted++;
	pthread_mutex_unlock(&enc->output_mutex);
	return found;
}

void nvenc_release_staging_slot(struct nvenc_data *enc, size_t staging_surface_index)
{
	if (!enc || staging_surface_index >= enc->staging_surfaces.num)
		return;

	pthread_mutex_lock(&enc->output_mutex);
	enc->staging_surfaces.array[staging_surface_index].busy = false;
	pthread_cond_broadcast(&enc->submit_cond);
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
}

static bool nvenc_queue_input_internal(struct nvenc_data *enc, size_t input_surface_index,
				       size_t staging_surface_index, size_t pending_texture_index,
				       size_t external_texture_index, int64_t pts, uint64_t d3d11_copy_call_ns,
				       const struct nvenc_frame_telemetry *telemetry, struct encoder_packet *packet,
				       bool *received_packet)
{
	const bool has_input_surface = input_surface_index != SIZE_MAX;
	const bool has_pending_texture = pending_texture_index != SIZE_MAX;
	const bool has_staging_surface = staging_surface_index != SIZE_MAX;
	const bool has_external_texture = external_texture_index != SIZE_MAX;
	/* A staged request may already own an input surface (immediate path), or
	 * carry only a staging surface while waiting for input capacity (deferred path).
	 * Those two indices describe one logical input route, not two competing kinds. */
	const unsigned int input_kinds = (unsigned int)(has_input_surface || has_staging_surface) +
					 (unsigned int)has_pending_texture + (unsigned int)has_external_texture;
	if (!enc || !packet || !received_packet || input_kinds != 1 ||
	    (has_input_surface && input_surface_index >= enc->input_surface_count) ||
	    (staging_surface_index != SIZE_MAX && staging_surface_index >= enc->staging_surfaces.num)
#ifdef _WIN32
	    || (has_pending_texture && pending_texture_index >= enc->pending_textures.num) ||
	    (has_external_texture && external_texture_index >= enc->input_textures.num)
#else
	    || has_pending_texture || has_external_texture
#endif
	)
		return false;

	struct nvenc_input_request request = {
		.input_surface_index = input_surface_index,
		.staging_surface_index = staging_surface_index,
		.pending_texture_index = pending_texture_index,
		.external_texture_index = external_texture_index,
		.pts = pts,
		.timebase_num = packet->timebase_num,
		.timebase_den = packet->timebase_den,
};
	if (telemetry)
		request.telemetry = *telemetry;
	request.telemetry.valid = true;
	request.telemetry.pts = pts;
	request.telemetry.input_surface_index = input_surface_index;
	request.telemetry.external_texture_index = external_texture_index;
	request.telemetry.d3d11_copy_ns = d3d11_copy_call_ns;

	pthread_mutex_lock(&enc->output_mutex);
	const uint64_t admission_wait_start_ns = os_gettime_ns();
	bool admission_waited = false;
	while (enc->submit_queue.num >= NVENC_SUBMIT_QUEUE_MAX && !enc->submit_stop && !enc->output_stop &&
	       !enc->output_failed && !enc->iterative_flushing) {
		admission_waited = true;
		pthread_cond_wait(&enc->output_cond, &enc->output_mutex);
	}
	const uint64_t admission_wait_ns =
		admission_waited ? os_gettime_ns() - admission_wait_start_ns : 0;
	if (admission_waited) {
		enc->pipeline_stats.submit_queue_admission_waits++;
		enc->pipeline_stats.submit_queue_admission_wait_ns_total += admission_wait_ns;
		if (admission_wait_ns > enc->pipeline_stats.submit_queue_admission_wait_ns_max)
			enc->pipeline_stats.submit_queue_admission_wait_ns_max = admission_wait_ns;
	}
	if (enc->submit_stop || enc->output_stop || enc->output_failed || enc->iterative_flushing) {
		pthread_mutex_unlock(&enc->output_mutex);
		if (has_input_surface)
			nvenc_release_input_slot(enc, input_surface_index);
		if (staging_surface_index != SIZE_MAX)
			nvenc_release_staging_slot(enc, staging_surface_index);
#ifdef _WIN32
		if (has_pending_texture)
			nvenc_release_pending_texture_slot(enc, pending_texture_index);
#endif
		return false;
	}
	request.telemetry.submit_queue_admission_wait_ns = admission_wait_ns;
	request.queued_ns = os_gettime_ns();
	request.telemetry.queued_ns = request.queued_ns;
	if (request.telemetry.callback_start_ns && request.queued_ns >= request.telemetry.callback_start_ns)
		request.telemetry.callback_to_queue_ns = request.queued_ns - request.telemetry.callback_start_ns;
	request.queue_idle_when_enqueued = !enc->submit_processing && !enc->submit_queue.num &&
					   enc->buffers_queued < (int)enc->buf_count &&
					   (!enc->iterative_enabled ||
					    (!enc->iterative_progress_requested && !enc->iterative_ready_outputs));
	da_push_back(enc->submit_queue, &request);
	enc->pipeline_stats.requests_queued++;
	if (request.telemetry.input_route == 1)
		enc->pipeline_stats.direct_input_requests++;
	else if (request.telemetry.input_route == 2)
		enc->pipeline_stats.copy_fallback_requests++;
	else if (request.telemetry.input_route == 3)
		enc->pipeline_stats.opengl_staged_immediate_requests++;
	else if (request.telemetry.input_route == 4)
		enc->pipeline_stats.opengl_staged_deferred_requests++;
	else if (request.telemetry.input_route == 5)
		enc->pipeline_stats.cpu_staged_immediate_requests++;
	else if (request.telemetry.input_route == 6)
		enc->pipeline_stats.cpu_staged_deferred_requests++;
	if (!has_input_surface)
		enc->pipeline_stats.deferred_frames_queued++;
	if (enc->submit_queue.num > enc->pipeline_stats.submit_queue_depth_peak)
		enc->pipeline_stats.submit_queue_depth_peak = enc->submit_queue.num;
	if (d3d11_copy_call_ns) {
		enc->pipeline_stats.d3d11_copy_call_ns_total += d3d11_copy_call_ns;
		if (d3d11_copy_call_ns > enc->pipeline_stats.d3d11_copy_call_ns_max)
			enc->pipeline_stats.d3d11_copy_call_ns_max = d3d11_copy_call_ns;
		enc->pipeline_stats.d3d11_copy_call_samples++;
	}
	pthread_cond_signal(&enc->submit_cond);
	pthread_mutex_unlock(&enc->output_mutex);

	nvenc_take_packet(enc, packet, received_packet);
	return true;
}

bool nvenc_queue_input(struct nvenc_data *enc, size_t input_surface_index, int64_t pts,
		       uint64_t d3d11_copy_call_ns, const struct nvenc_frame_telemetry *telemetry,
		       struct encoder_packet *packet, bool *received_packet)
{
	return nvenc_queue_input_internal(enc, input_surface_index, SIZE_MAX, SIZE_MAX, SIZE_MAX, pts,
				  d3d11_copy_call_ns, telemetry, packet, received_packet);
}

bool nvenc_queue_input_staged(struct nvenc_data *enc, size_t input_surface_index, size_t staging_surface_index,
			      int64_t pts, const struct nvenc_frame_telemetry *telemetry,
			      struct encoder_packet *packet, bool *received_packet)
{
	return nvenc_queue_input_internal(enc, input_surface_index, staging_surface_index, SIZE_MAX, SIZE_MAX,
				  pts, 0, telemetry, packet, received_packet);
}

bool nvenc_queue_input_staged_deferred(struct nvenc_data *enc, size_t staging_surface_index, int64_t pts,
				       const struct nvenc_frame_telemetry *telemetry, struct encoder_packet *packet,
				       bool *received_packet)
{
	return nvenc_queue_input_internal(enc, SIZE_MAX, staging_surface_index, SIZE_MAX, SIZE_MAX, pts,
				  0, telemetry, packet, received_packet);
}

#ifdef _WIN32
bool nvenc_queue_input_deferred(struct nvenc_data *enc, size_t pending_texture_index, int64_t pts,
				const struct nvenc_frame_telemetry *telemetry, struct encoder_packet *packet,
				bool *received_packet)
{
	return nvenc_queue_input_internal(enc, SIZE_MAX, SIZE_MAX, pending_texture_index, SIZE_MAX, pts, 0,
				  telemetry, packet, received_packet);
}

bool nvenc_queue_input_external(struct nvenc_data *enc, size_t external_texture_index, int64_t pts,
				const struct nvenc_frame_telemetry *telemetry, struct encoder_packet *packet,
				bool *received_packet)
{
	return nvenc_queue_input_internal(enc, SIZE_MAX, SIZE_MAX, SIZE_MAX, external_texture_index, pts, 0,
				  telemetry, packet, received_packet);
}
#endif

static bool nvenc_map_input_surface(struct nvenc_data *enc, size_t input_surface_index)
{
	if (!enc || input_surface_index >= enc->input_surface_count)
		return false;

	NV_ENC_MAP_INPUT_RESOURCE map = {NV_ENC_MAP_INPUT_RESOURCE_VER};
#ifdef _WIN32
	if (!enc->non_texture) {
		struct nv_texture *texture = &enc->textures.array[input_surface_index];
		if (texture->mapped_res || !texture->res)
			return false;
		map.registeredResource = texture->res;
		if (NV_FAILED(nv.nvEncMapInputResource(enc->session, &map))) {
			nv_failed(enc->encoder, NV_ENC_ERR_MAP_FAILED, __FUNCTION__, "nvEncMapInputResource(D3D11)");
			return false;
		}
		texture->mapped_res = map.mappedResource;
		return true;
	}
#endif
	struct nv_cuda_surface *surface = &enc->surfaces.array[input_surface_index];
	if (surface->mapped_res || !surface->res)
		return false;
	map.registeredResource = surface->res;
	map.mappedBufferFmt = enc->surface_format;
	if (NV_FAILED(nv.nvEncMapInputResource(enc->session, &map))) {
		nv_failed(enc->encoder, NV_ENC_ERR_MAP_FAILED, __FUNCTION__, "nvEncMapInputResource(CUDA)");
		return false;
	}
	surface->mapped_res = map.mappedResource;
	return true;
}

static bool nvenc_unmap_input_surface(struct nvenc_data *enc, size_t input_surface_index)
{
	if (!enc || input_surface_index >= enc->input_surface_count)
		return false;

	void **mapped = NULL;
#ifdef _WIN32
	if (!enc->non_texture)
		mapped = &enc->textures.array[input_surface_index].mapped_res;
	else
#endif
		mapped = (void **)&enc->surfaces.array[input_surface_index].mapped_res;

	if (!*mapped)
		return true;

	NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, *mapped);
	if (NV_FAILED(status)) {
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnmapInputResource(submission)");
		return false;
	}
	*mapped = NULL;
	return true;
}

static void nvenc_submission_release_staging(struct nvenc_data *enc, struct nvenc_input_request *request)
{
	if (!enc || !request || request->staging_surface_index == SIZE_MAX)
		return;

	const size_t staging_index = request->staging_surface_index;
	pthread_mutex_lock(&enc->output_mutex);
	if (enc->submit_queue.num &&
	    enc->submit_queue.array[0].input_surface_index == request->input_surface_index &&
	    enc->submit_queue.array[0].staging_surface_index == staging_index)
		enc->submit_queue.array[0].staging_surface_index = SIZE_MAX;
	pthread_mutex_unlock(&enc->output_mutex);

	request->staging_surface_index = SIZE_MAX;
	nvenc_release_staging_slot(enc, staging_index);
}

static void *nvenc_submission_thread(void *data)
{
	struct nvenc_data *enc = data;
	uint64_t busy_since_ns = 0;
	uint64_t eos_busy_since_ns = 0;
	bool busy_timer_started = false;
	bool eos_busy_timer_started = false;

	for (;;) {
		pthread_mutex_lock(&enc->output_mutex);
		bool iterative_progress = false;
		bool send_eos = false;
		struct nvenc_input_request request = {0};
		size_t output_index = 0;

		for (;;) {
			if (enc->submit_stop || enc->output_failed)
				break;

			if (enc->iterative_enabled) {
				/* Flush owns the iterative state machine after it has waited
				 * for queued requests and this worker's active request to finish. */
				if (enc->iterative_flushing) {
					pthread_cond_wait(&enc->submit_cond, &enc->output_mutex);
					continue;
				}

				/* Progress completed measurements and output before taking another
				 * retained input. This is also what releases iterative input surfaces
				 * when the bounded surface pool is full. */
				if (enc->iterative_progress_requested || enc->iterative_ready_outputs) {
					iterative_progress = true;
					enc->iterative_progress_requested = false;
					enc->submit_processing = true;
					break;
				}

				if (enc->submit_queue.num) {
					request = enc->submit_queue.array[0];
					if (!request.worker_start_ns) {
						request.worker_start_ns = os_gettime_ns();
						enc->submit_queue.array[0].worker_start_ns = request.worker_start_ns;
						enc->pipeline_stats.submission_requests_started++;
					}
					request.telemetry.queue_wait_ns = request.worker_start_ns >= request.queued_ns
								 ? request.worker_start_ns - request.queued_ns : 0;
					request.telemetry.submit_queue_depth = enc->submit_queue.num;
					request.telemetry.encoder_in_flight = enc->buffers_queued;

					/* CPU-input frames can be retained in staging while every
					 * iterative surface is still owned by a prior frame. Do not
					 * block this worker: sleep on the condition and service
					 * iterative progress as soon as measurements become ready. */
					if (request.input_surface_index == SIZE_MAX &&
					    request.staging_surface_index != SIZE_MAX) {
						size_t input_surface_index = SIZE_MAX;
						if (!nvenc_find_free_input_slot_locked(enc, &input_surface_index)) {
							enc->pipeline_stats.input_slots_unavailable++;
							const uint64_t surface_wait_start_ns = os_gettime_ns();
							pthread_cond_wait(&enc->submit_cond, &enc->output_mutex);
							const uint64_t surface_wait_ns = os_gettime_ns() - surface_wait_start_ns;
							enc->pipeline_stats.input_surface_wait_ns_total += surface_wait_ns;
							if (surface_wait_ns > enc->pipeline_stats.input_surface_wait_ns_max)
								enc->pipeline_stats.input_surface_wait_ns_max = surface_wait_ns;
							enc->pipeline_stats.input_surface_wait_samples++;
							continue;
						}
						enc->submit_queue.array[0].input_surface_index = input_surface_index;
						request.input_surface_index = input_surface_index;
						enc->pipeline_stats.deferred_frames_promoted++;
					}

					output_index = enc->next_bitstream;
					enc->submit_processing = true;
					break;
				}

				pthread_cond_wait(&enc->submit_cond, &enc->output_mutex);
				continue;
			}

			uint64_t capacity_wait_start_ns = 0;
			while (((!enc->submit_queue.num && !enc->submit_eos_requested) ||
				(enc->submit_queue.num && enc->buffers_queued >= (int)enc->buf_count) ||
				(!enc->submit_queue.num && enc->submit_eos_requested && enc->async_enabled &&
				 enc->buffers_queued >= (int)enc->buf_count)) &&
			       !enc->submit_stop && !enc->output_failed) {
				if (enc->submit_queue.num && enc->buffers_queued >= (int)enc->buf_count &&
				    !capacity_wait_start_ns)
					capacity_wait_start_ns = os_gettime_ns();
				pthread_cond_wait(&enc->submit_cond, &enc->output_mutex);
			}

			if (capacity_wait_start_ns) {
				const uint64_t capacity_wait_ns = os_gettime_ns() - capacity_wait_start_ns;
				enc->pipeline_stats.submit_capacity_wait_ns_total += capacity_wait_ns;
				if (capacity_wait_ns > enc->pipeline_stats.submit_capacity_wait_ns_max)
					enc->pipeline_stats.submit_capacity_wait_ns_max = capacity_wait_ns;
				enc->pipeline_stats.submit_capacity_wait_samples++;
			}

			if (enc->submit_stop || enc->output_failed)
				break;

			send_eos = !enc->submit_queue.num && enc->submit_eos_requested;
			output_index = enc->next_bitstream;
			enc->submit_processing = true;
			if (!send_eos) {
				request = enc->submit_queue.array[0];
				if (!request.worker_start_ns) {
					request.worker_start_ns = os_gettime_ns();
					enc->submit_queue.array[0].worker_start_ns = request.worker_start_ns;
					enc->pipeline_stats.submission_requests_started++;
				}
			}
			break;
		}

		if (enc->output_failed || enc->submit_stop) {
			pthread_mutex_unlock(&enc->output_mutex);
			break;
		}
		pthread_mutex_unlock(&enc->output_mutex);

		if (iterative_progress) {
			const uint32_t ready_before = enc->iterative_ready_outputs;
			const uint64_t progress_start_ns = os_gettime_ns();
			const bool success = nvenc_iterative_worker_progress(enc);
			const uint64_t progress_ns = os_gettime_ns() - progress_start_ns;
			const bool output_still_pending = enc->iterative_ready_outputs != 0 &&
						  enc->iterative_ready_outputs == ready_before;

			pthread_mutex_lock(&enc->output_mutex);
			enc->pipeline_stats.iterative_progress_ns_total += progress_ns;
			if (progress_ns > enc->pipeline_stats.iterative_progress_ns_max)
				enc->pipeline_stats.iterative_progress_ns_max = progress_ns;
			enc->pipeline_stats.iterative_progress_samples++;
			enc->submit_processing = false;
			if (!success)
				enc->output_failed = true;
			if (!success)
				pthread_cond_broadcast(&enc->completion_cond);
			pthread_cond_broadcast(&enc->output_cond);
			pthread_mutex_unlock(&enc->output_mutex);

			if (!success) {
				error("Iterative NVENC worker failed while advancing completed output or measurements.");
				obs_encoder_signal_failure(enc->encoder);
				break;
			}

			/* Iterative mode disables NVENC asynchronous completion events.
			 * A LOCK_BUSY result therefore needs a small worker-side poll interval;
			 * this never sleeps the OBS video or UI thread. */
			if (output_still_pending)
				os_sleep_ms(1);
			continue;
		}

		if (send_eos) {
			NV_ENC_PIC_PARAMS params = {NV_ENC_PIC_PARAMS_VER};
			params.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
#ifdef _WIN32
			if (enc->async_enabled) {
				if (output_index >= enc->bitstreams.num ||
				    !enc->bitstreams.array[output_index].completion_event) {
					pthread_mutex_lock(&enc->output_mutex);
					enc->submit_processing = false;
					enc->output_failed = true;
					pthread_cond_broadcast(&enc->completion_cond);
					pthread_cond_broadcast(&enc->output_cond);
					pthread_mutex_unlock(&enc->output_mutex);
					error("NVENC asynchronous EOS has no free registered completion event.");
					break;
				}
				params.completionEvent = enc->bitstreams.array[output_index].completion_event;
			}
#endif
			/*
			 * NEED_MORE_INPUT is not a completed EOS notification. Normal frame
			 * submissions may return it while NVENC buffers reordered pictures,
			 * but the SDK sample treats EOS as successful only when the EOS call
			 * itself returns NV_ENC_SUCCESS. The SDK permits repeated EOS
			 * notifications, so retry on this worker with a bounded count while
			 * the separate completion worker continues draining prior outputs.
			 */
			NVENCSTATUS status = NV_ENC_ERR_NEED_MORE_INPUT;
			uint32_t eos_attempts = 0;
			const uint32_t max_eos_attempts = enc->buf_count ? enc->buf_count : 1;
			do {
				status = nvenc_encode_picture_once(enc, &params);
				eos_attempts++;
				if (nvenc_eos_should_retry(status, NV_ENC_ERR_NEED_MORE_INPUT, eos_attempts,
						   max_eos_attempts))
					os_sleep_ms(1);
			} while (nvenc_eos_should_retry(status, NV_ENC_ERR_NEED_MORE_INPUT, eos_attempts,
						       max_eos_attempts));

			pthread_mutex_lock(&enc->output_mutex);
			enc->submit_processing = false;
			if (status == NV_ENC_SUCCESS) {
				eos_busy_timer_started = false;
				eos_busy_since_ns = 0;
				enc->eos_sent = true;
				enc->submit_eos_requested = false;
				pthread_cond_broadcast(&enc->output_cond);
				pthread_mutex_unlock(&enc->output_mutex);
				if (eos_attempts > 1)
					info("NVENC EOS required %u notifications before the encoder accepted the drain request.",
					     eos_attempts);
				nvenc_mark_sync_outputs_ready(enc);
				continue;
			}

			if (status != NV_ENC_ERR_ENCODER_BUSY) {
				enc->output_failed = true;
				enc->output_stop = true;
				pthread_cond_broadcast(&enc->completion_cond);
				pthread_cond_broadcast(&enc->output_cond);
				pthread_mutex_unlock(&enc->output_mutex);
#ifdef _WIN32
				if (enc->output_stop_event)
					SetEvent(enc->output_stop_event);
#endif
				if (status == NV_ENC_ERR_NEED_MORE_INPUT)
					error("NVENC still required more input after %u EOS notifications; the encoder drain was not marked complete.",
					      eos_attempts);
				else
					nv_failed(enc->encoder, status, __FUNCTION__, "nvEncEncodePicture(EOS)");
				obs_encoder_signal_failure(enc->encoder);
				break;
			}

			const int queued_before = enc->buffers_queued;
			const uint64_t busy_now_ns = os_gettime_ns();
			if (!eos_busy_timer_started) {
				eos_busy_timer_started = true;
				eos_busy_since_ns = busy_now_ns;
			}
			if (nvenc_busy_no_progress_timed_out(eos_busy_timer_started, eos_busy_since_ns, busy_now_ns)) {
				enc->output_failed = true;
				enc->output_stop = true;
				pthread_cond_broadcast(&enc->completion_cond);
				pthread_cond_broadcast(&enc->output_cond);
				pthread_mutex_unlock(&enc->output_mutex);
#ifdef _WIN32
				if (enc->output_stop_event)
					SetEvent(enc->output_stop_event);
#endif
				error("NVENC made no output progress for 20 seconds while submitting EOS.");
				obs_encoder_signal_failure(enc->encoder);
				break;
			}
			if (queued_before > 0) {
				while (enc->buffers_queued >= queued_before && !enc->output_failed &&
				       !enc->submit_stop)
					pthread_cond_wait(&enc->submit_cond, &enc->output_mutex);
				if (enc->buffers_queued < queued_before) {
					eos_busy_timer_started = false;
					eos_busy_since_ns = 0;
				}
				pthread_mutex_unlock(&enc->output_mutex);
			} else {
				pthread_mutex_unlock(&enc->output_mutex);
				os_sleep_ms(1);
			}
			continue;
		}

		uint64_t submission_worker_cycles_start = 0;
		bool submission_worker_cycles_valid = false;
		bool success = true;
#ifdef _WIN32
		ULONG64 worker_cycles = 0;
		if (QueryThreadCycleTime(GetCurrentThread(), &worker_cycles)) {
			submission_worker_cycles_start = (uint64_t)worker_cycles;
			submission_worker_cycles_valid = true;
		}
		if (request.pending_texture_index != SIZE_MAX) {
			size_t input_surface_index = SIZE_MAX;
			const uint64_t input_slot_wait_start_ns = os_gettime_ns();
			success = nvenc_wait_acquire_input_slot(enc, &input_surface_index);
			request.telemetry.input_slot_wait_ns += os_gettime_ns() - input_slot_wait_start_ns;
			if (success) {
				struct nv_pending_texture *pending =
					&enc->pending_textures.array[request.pending_texture_index];
				struct nv_texture *destination = &enc->textures.array[input_surface_index];
				const uint64_t copy_start_ns = os_gettime_ns();
				enc->context->lpVtbl->CopyResource(enc->context, (ID3D11Resource *)destination->tex,
								  (ID3D11Resource *)pending->tex);
				const uint64_t copy_ns = os_gettime_ns() - copy_start_ns;
				request.telemetry.d3d11_copy_ns += copy_ns;

				pthread_mutex_lock(&enc->output_mutex);
				const bool queue_head_matches =
					enc->submit_queue.num &&
					enc->submit_queue.array[0].queued_ns == request.queued_ns &&
					enc->submit_queue.array[0].pending_texture_index == request.pending_texture_index;
				if (queue_head_matches) {
					enc->submit_queue.array[0].input_surface_index = input_surface_index;
					enc->submit_queue.array[0].pending_texture_index = SIZE_MAX;
					enc->pipeline_stats.d3d11_copy_call_ns_total += copy_ns;
					if (copy_ns > enc->pipeline_stats.d3d11_copy_call_ns_max)
						enc->pipeline_stats.d3d11_copy_call_ns_max = copy_ns;
					enc->pipeline_stats.d3d11_copy_call_samples++;
					enc->pipeline_stats.deferred_frames_promoted++;
				}
				pthread_mutex_unlock(&enc->output_mutex);

				nvenc_release_pending_texture_slot(enc, request.pending_texture_index);
				if (queue_head_matches) {
					request.input_surface_index = input_surface_index;
					request.pending_texture_index = SIZE_MAX;
				} else {
					nvenc_release_input_slot(enc, input_surface_index);
					success = false;
					error("Deferred NVENC frame no longer matches the submission queue head.");
				}
			}
		}
#endif
		bool staging_ready = false;
		if (success && request.staging_surface_index != SIZE_MAX &&
		    request.input_surface_index == SIZE_MAX) {
			size_t input_surface_index = SIZE_MAX;
			const uint64_t input_slot_wait_start_ns = os_gettime_ns();
			success = nvenc_wait_acquire_input_slot(enc, &input_surface_index);
			request.telemetry.input_slot_wait_ns += os_gettime_ns() - input_slot_wait_start_ns;
			if (success) {
				pthread_mutex_lock(&enc->output_mutex);
				const bool queue_head_matches =
					enc->submit_queue.num &&
					enc->submit_queue.array[0].queued_ns == request.queued_ns &&
					enc->submit_queue.array[0].staging_surface_index == request.staging_surface_index &&
					enc->submit_queue.array[0].input_surface_index == SIZE_MAX;
				if (queue_head_matches) {
					enc->submit_queue.array[0].input_surface_index = input_surface_index;
					enc->pipeline_stats.deferred_frames_promoted++;
				}
				pthread_mutex_unlock(&enc->output_mutex);

				if (queue_head_matches) {
					request.input_surface_index = input_surface_index;
				} else {
					nvenc_release_input_slot(enc, input_surface_index);
					success = false;
					error("Deferred CUDA staging frame no longer matches the submission queue head.");
				}
			}
		}
		if (success && request.staging_surface_index != SIZE_MAX) {
			const uint64_t staging_copy_start_ns = os_gettime_ns();
			success = cuda_copy_staged_frame(enc, request.input_surface_index,
						 request.staging_surface_index);
			request.telemetry.staging_copy_ns = os_gettime_ns() - staging_copy_start_ns;
			if (success) {
				const uint64_t staging_sync_start_ns = os_gettime_ns();
				success = cuda_wait_for_staging(enc, request.staging_surface_index);
				request.telemetry.staging_sync_ns = os_gettime_ns() - staging_sync_start_ns;
			}
			staging_ready = success;
		}

		struct encoder_packet request_packet = {0};
		request_packet.timebase_num = request.timebase_num;
		request_packet.timebase_den = request.timebase_den;
		bool received_packet = false;

		if (success && !enc->iterative_enabled && staging_ready) {
			/* The CUDA copy is complete. Release the short-lived pinned staging
			 * slot before NVENC mapping/submit; the GPU input surface has its own
			 * ownership until encoder completion. */
			nvenc_submission_release_staging(enc, &request);
			staging_ready = false;
		}

		uint64_t surface_wait_call_ns = 0;
		uint64_t input_map_call_ns = 0;
		uint64_t external_input_map_call_ns = 0;
		const bool external_input = request.external_texture_index != SIZE_MAX;
		if (success && external_input) {
			const uint64_t external_map_start_ns = os_gettime_ns();
			success = d3d11_map_external_input(enc, request.external_texture_index);
			external_input_map_call_ns = os_gettime_ns() - external_map_start_ns;
			request.telemetry.external_input_map_ns = external_input_map_call_ns;
			if (!success)
				nvenc_stat_increment(enc, &enc->pipeline_stats.external_input_map_failures);
			if (success) {
				/* The output ring slot is owned by this request until its
				 * completion event releases the shared texture lease. */
				enc->bitstreams.array[output_index].input_surface_index = SIZE_MAX;
				enc->bitstreams.array[output_index].external_texture_index =
					request.external_texture_index;
			}
		} else if (success) {
			const uint64_t wait_start_ns = os_gettime_ns();
			success = cuda_wait_for_surface(enc, request.input_surface_index);
			surface_wait_call_ns = os_gettime_ns() - wait_start_ns;
			request.telemetry.surface_wait_ns = surface_wait_call_ns;
		}
		if (success && !external_input) {
			const uint64_t map_start_ns = os_gettime_ns();
			success = nvenc_map_input_surface(enc, request.input_surface_index);
			input_map_call_ns = os_gettime_ns() - map_start_ns;
			request.telemetry.input_map_ns = input_map_call_ns;
		}

		bool submitted = false;
		if (success && enc->iterative_enabled) {
			if (!staging_ready || request.staging_surface_index == SIZE_MAX) {
				error("Iterative NVENC input request lost its retained source staging buffer.");
				success = false;
			} else {
				struct nvenc_staging_surface *staging =
					&enc->staging_surfaces.array[request.staging_surface_index];
				struct encoder_frame staged_frame = {0};
				staged_frame.pts = request.pts;
				for (uint32_t plane = 0; plane < staging->plane_count; plane++) {
					if (staging->plane_pitch[plane] > UINT32_MAX) {
						success = false;
						break;
					}
					staged_frame.data[plane] = staging->host_buffer + staging->plane_offset[plane];
					staged_frame.linesize[plane] = (uint32_t)staging->plane_pitch[plane];
				}
				if (success)
					success = nvenc_encode_iterative(enc, &staged_frame,
									&enc->surfaces.array[request.input_surface_index],
									&request_packet, &received_packet);
			}
			/* nvenc_encode_iterative has copied the retained source luma before
			 * returning, so the pinned staging slot can now be reused. */
			if (staging_ready) {
				nvenc_submission_release_staging(enc, &request);
				staging_ready = false;
			}
		} else if (success) {
			void *mapped = NULL;
#ifdef _WIN32
			if (external_input)
				mapped = enc->input_textures.array[request.external_texture_index].mapped_res;
			else if (!enc->non_texture)
				mapped = enc->textures.array[request.input_surface_index].mapped_res;
			else
#endif
				mapped = enc->surfaces.array[request.input_surface_index].mapped_res;

			request.telemetry.input_surface_index = request.input_surface_index;
			request.telemetry.external_texture_index = request.external_texture_index;
			request.telemetry.output_slot = output_index;
			success = nvenc_encode_base(enc, &enc->bitstreams.array[output_index], mapped, request.pts,
						    NULL, external_input ? SIZE_MAX : request.input_surface_index,
						    &request_packet, &received_packet, &submitted, false, &request.telemetry);
		}

		if (!success) {
			/* A deferred request can fail before it has been promoted from
			 * its retained D3D11 copy to a registered NVENC input surface. */
			if (!enc->iterative_enabled && request.input_surface_index != SIZE_MAX)
				nvenc_unmap_input_surface(enc, request.input_surface_index);
#ifdef _WIN32
			if (request.external_texture_index != SIZE_MAX)
				(void)d3d11_cancel_external_input(enc, request.external_texture_index, false, NULL);
#endif
			pthread_mutex_lock(&enc->output_mutex);
			enc->pipeline_stats.input_pipeline_errors++;
			enc->submit_processing = false;
			enc->output_failed = true;
			pthread_cond_broadcast(&enc->completion_cond);
			pthread_cond_broadcast(&enc->output_cond);
			pthread_mutex_unlock(&enc->output_mutex);
			obs_encoder_signal_failure(enc->encoder);
			break;
		}

		const uint64_t worker_submit_complete_ns = os_gettime_ns();
		uint64_t submission_worker_cycles = 0;
#ifdef _WIN32
		if (submission_worker_cycles_valid) {
			if (QueryThreadCycleTime(GetCurrentThread(), &worker_cycles) &&
			    (uint64_t)worker_cycles >= submission_worker_cycles_start) {
				submission_worker_cycles = (uint64_t)worker_cycles - submission_worker_cycles_start;
			} else {
				submission_worker_cycles_valid = false;
			}
		}
#endif
		pthread_mutex_lock(&enc->output_mutex);
		if (submitted || enc->iterative_enabled) {
			busy_timer_started = false;
			busy_since_ns = 0;
			if (submitted && request.queued_ns) {
				const uint64_t queue_to_submit_ns = worker_submit_complete_ns - request.queued_ns;
				enc->pipeline_stats.queue_to_submit_ns_total += queue_to_submit_ns;
				if (queue_to_submit_ns > enc->pipeline_stats.queue_to_submit_ns_max)
					enc->pipeline_stats.queue_to_submit_ns_max = queue_to_submit_ns;
				enc->pipeline_stats.queue_to_submit_samples++;

				const uint64_t queue_dispatch_ns = request.worker_start_ns - request.queued_ns;
				enc->pipeline_stats.queue_dispatch_ns_total += queue_dispatch_ns;
				if (queue_dispatch_ns > enc->pipeline_stats.queue_dispatch_ns_max)
					enc->pipeline_stats.queue_dispatch_ns_max = queue_dispatch_ns;
				enc->pipeline_stats.queue_dispatch_samples++;
				nvenc_record_latency_histogram(enc->pipeline_stats.queue_wait_histogram,
						       queue_dispatch_ns);
				if (request.queue_idle_when_enqueued) {
					enc->pipeline_stats.queue_wait_idle_ns_total += queue_dispatch_ns;
					if (queue_dispatch_ns > enc->pipeline_stats.queue_wait_idle_ns_max)
						enc->pipeline_stats.queue_wait_idle_ns_max = queue_dispatch_ns;
					enc->pipeline_stats.queue_wait_idle_samples++;
				} else {
					enc->pipeline_stats.queue_wait_busy_ns_total += queue_dispatch_ns;
					if (queue_dispatch_ns > enc->pipeline_stats.queue_wait_busy_ns_max)
						enc->pipeline_stats.queue_wait_busy_ns_max = queue_dispatch_ns;
					enc->pipeline_stats.queue_wait_busy_samples++;
				}

				const uint64_t worker_to_submit_ns = worker_submit_complete_ns - request.worker_start_ns;
				if (submitted && !enc->iterative_enabled && request.telemetry.valid) {
					struct nv_bitstream *submitted_bs = &enc->bitstreams.array[output_index];
					submitted_bs->telemetry.worker_wall_ns = worker_to_submit_ns;
					submitted_bs->telemetry.worker_cpu_cycles = submission_worker_cycles_valid ? submission_worker_cycles : 0;
					/*
					 * Publish completion work only after this slot's correlated
					 * telemetry is complete. The output worker may already be
					 * awake for an older frame and observe output_pending without
					 * receiving another signal, so the count itself is deferred too.
					 */
					if (enc->async_enabled) {
						enc->output_pending++;
					} else if (submitted_bs->telemetry.nvenc_status == NV_ENC_SUCCESS) {
						const uint32_t processing = enc->output_processing ? 1U : 0U;
						enc->output_pending = (uint32_t)enc->buffers_queued - processing;
					}
					if (enc->output_pending)
						pthread_cond_signal(&enc->completion_cond);
				}
				enc->pipeline_stats.worker_to_submit_ns_total += worker_to_submit_ns;
				if (worker_to_submit_ns > enc->pipeline_stats.worker_to_submit_ns_max) {
					enc->pipeline_stats.worker_to_submit_ns_max = worker_to_submit_ns;
					enc->pipeline_stats.worker_to_submit_cycles_at_max_wall =
						submission_worker_cycles_valid ? submission_worker_cycles : 0;
					enc->pipeline_stats.worker_to_submit_pts_at_max = request.pts;
					enc->pipeline_stats.worker_to_submit_external_texture_at_max = request.external_texture_index;
					enc->pipeline_stats.worker_to_submit_output_slot_at_max = output_index;
					enc->pipeline_stats.worker_to_submit_queue_depth_at_max = enc->submit_queue.num;
					enc->pipeline_stats.worker_to_submit_buffers_queued_at_max = enc->buffers_queued;
				}
				enc->pipeline_stats.worker_to_submit_samples++;
				nvenc_record_latency_histogram(enc->pipeline_stats.worker_to_submit_histogram,
							       worker_to_submit_ns);
				if (submission_worker_cycles_valid) {
					enc->pipeline_stats.submission_worker_cycles_total += submission_worker_cycles;
					if (submission_worker_cycles > enc->pipeline_stats.submission_worker_cycles_max)
						enc->pipeline_stats.submission_worker_cycles_max = submission_worker_cycles;
					enc->pipeline_stats.submission_worker_cycles_samples++;
				}

				enc->pipeline_stats.surface_wait_call_ns_total += surface_wait_call_ns;
				if (surface_wait_call_ns > enc->pipeline_stats.surface_wait_call_ns_max)
					enc->pipeline_stats.surface_wait_call_ns_max = surface_wait_call_ns;
				enc->pipeline_stats.surface_wait_call_samples++;

				enc->pipeline_stats.input_map_call_ns_total += input_map_call_ns;
				if (input_map_call_ns > enc->pipeline_stats.input_map_call_ns_max)
					enc->pipeline_stats.input_map_call_ns_max = input_map_call_ns;
				enc->pipeline_stats.input_map_call_samples++;
				enc->pipeline_stats.external_input_map_call_ns_total += external_input_map_call_ns;
				if (external_input_map_call_ns > enc->pipeline_stats.external_input_map_call_ns_max)
					enc->pipeline_stats.external_input_map_call_ns_max = external_input_map_call_ns;
				if (external_input) {
					enc->pipeline_stats.external_input_map_call_samples++;
					nvenc_record_latency_histogram(enc->pipeline_stats.external_input_map_histogram,
								       external_input_map_call_ns);
				}
				if (request.telemetry.input_slot_wait_ns) {
					nvenc_record_latency_histogram(enc->pipeline_stats.input_slot_wait_histogram,
								       request.telemetry.input_slot_wait_ns);
					enc->pipeline_stats.input_slot_wait_histogram_samples++;
				}
				if (request.telemetry.input_route >= 3 && request.telemetry.input_route <= 6) {
					nvenc_record_latency_histogram(enc->pipeline_stats.staging_copy_histogram,
								       request.telemetry.staging_copy_ns);
					enc->pipeline_stats.staging_copy_histogram_samples++;
					nvenc_record_latency_histogram(enc->pipeline_stats.staging_sync_histogram,
								       request.telemetry.staging_sync_ns);
					enc->pipeline_stats.staging_sync_histogram_samples++;
					nvenc_record_latency_histogram(enc->pipeline_stats.source_copy_call_histogram,
								       request.telemetry.source_copy_call_ns);
					enc->pipeline_stats.source_copy_call_histogram_samples++;
				}
				if (request.telemetry.input_route == 2) {
					nvenc_record_latency_histogram(enc->pipeline_stats.d3d11_copy_histogram,
								       request.telemetry.d3d11_copy_ns);
					enc->pipeline_stats.d3d11_copy_histogram_samples++;
				}
				if (!external_input && surface_wait_call_ns) {
					nvenc_record_latency_histogram(enc->pipeline_stats.surface_wait_histogram,
								       surface_wait_call_ns);
					enc->pipeline_stats.surface_wait_histogram_samples++;
				}
				if (!external_input && input_map_call_ns) {
					nvenc_record_latency_histogram(enc->pipeline_stats.input_map_histogram,
								       input_map_call_ns);
					enc->pipeline_stats.input_map_histogram_samples++;
				}
			}
			da_erase(enc->submit_queue, 0);
			enc->submit_processing = false;
			pthread_cond_broadcast(&enc->output_cond);
			pthread_mutex_unlock(&enc->output_mutex);
			continue;
		}

		const int queued_before = enc->buffers_queued;
		enc->submit_processing = false;
		const uint64_t busy_now_ns = os_gettime_ns();
		if (!busy_timer_started) {
			busy_timer_started = true;
			busy_since_ns = busy_now_ns;
		}
		if (nvenc_busy_no_progress_timed_out(busy_timer_started, busy_since_ns, busy_now_ns)) {
			enc->output_failed = true;
			enc->output_stop = true;
			pthread_cond_broadcast(&enc->completion_cond);
			pthread_cond_broadcast(&enc->output_cond);
			pthread_mutex_unlock(&enc->output_mutex);
#ifdef _WIN32
			if (enc->output_stop_event)
				SetEvent(enc->output_stop_event);
#endif
			error("NVENC made no output progress for 20 seconds while submitting an input frame.");
			obs_encoder_signal_failure(enc->encoder);
			break;
		}
		if (queued_before > 0) {
			while (enc->buffers_queued >= queued_before && !enc->output_failed &&
			       !enc->submit_stop)
				pthread_cond_wait(&enc->submit_cond, &enc->output_mutex);
			if (enc->buffers_queued < queued_before) {
				busy_timer_started = false;
				busy_since_ns = 0;
			}
			pthread_mutex_unlock(&enc->output_mutex);
		} else {
			pthread_mutex_unlock(&enc->output_mutex);
			os_sleep_ms(1);
		}
	}

	pthread_mutex_lock(&enc->output_mutex);
	enc->submit_thread_exited = true;
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
	return NULL;
}

static bool nvenc_stop_submission_thread(struct nvenc_data *enc)
{
	if (!enc || !enc->submit_thread_started)
		return true;

	if (pthread_equal(pthread_self(), enc->submit_thread)) {
		error("NVENC submission worker cannot stop itself.");
		return false;
	}

	pthread_mutex_lock(&enc->output_mutex);
	while ((enc->submit_queue.num || enc->submit_processing) && !enc->output_failed)
		pthread_cond_wait(&enc->output_cond, &enc->output_mutex);
	enc->submit_stop = true;
	pthread_cond_broadcast(&enc->submit_cond);
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);

	int ret = pthread_join(enc->submit_thread, NULL);
	if (ret != 0) {
		error("NVENC submission worker join returned %s; waiting for its explicit exit boundary.",
		      strerror(ret));
		pthread_mutex_lock(&enc->output_mutex);
		while (!enc->submit_thread_exited)
			pthread_cond_wait(&enc->output_cond, &enc->output_mutex);
		pthread_mutex_unlock(&enc->output_mutex);

		const int detach_ret = pthread_detach(enc->submit_thread);
		if (detach_ret != 0 && detach_ret != EINVAL)
			error("Unable to detach exited NVENC submission worker: %s", strerror(detach_ret));
	}
	enc->submit_thread_started = false;

	/*
	 * Requests remaining here were accepted into the bounded backend queue but
	 * never crossed the NVENC submission boundary. Count them separately from
	 * driver-accepted buffers before releasing their producer-owned slots.
	 */
	pthread_mutex_lock(&enc->output_mutex);
	const size_t abandoned_requests = enc->submit_queue.num;
	enc->pipeline_stats.submission_requests_abandoned += abandoned_requests;
	pthread_mutex_unlock(&enc->output_mutex);
	if (abandoned_requests) {
		warn("NVENC stopped with %zu queued input request(s) not submitted to the driver; counted as abandoned.",
		     abandoned_requests);
	}

	/* Failed submissions may leave requests staged but never accepted by NVENC.
	 * Release producer-owned pinned staging and input surfaces only after the
	 * worker has stopped, so no queued copy can still be reading either slot. */
	for (size_t i = 0; i < enc->submit_queue.num; i++) {
		struct nvenc_input_request *request = &enc->submit_queue.array[i];
		if (request->staging_surface_index != SIZE_MAX)
			nvenc_release_staging_slot(enc, request->staging_surface_index);
		if (request->input_surface_index != SIZE_MAX)
			nvenc_release_input_slot(enc, request->input_surface_index);
#ifdef _WIN32
		if (request->pending_texture_index != SIZE_MAX)
			nvenc_release_pending_texture_slot(enc, request->pending_texture_index);
#endif
	}
	da_free(enc->submit_queue);
	return true;
}



/*
 * The submission worker owns NVENC picture/EOS submission and the completion
 * worker owns completion events, bitstream locks, packet publication and
 * input-surface release. Backend callbacks enqueue into a bounded request
 * queue; when full, the isolated encoder-lane callback applies backpressure
 * instead of allowing an unbounded request backlog.
 */
static void *nvenc_output_thread(void *data)
{
	struct nvenc_data *enc = data;

	for (;;) {
		pthread_mutex_lock(&enc->output_mutex);
		while (!enc->output_pending && !enc->output_stop && !enc->output_failed)
			pthread_cond_wait(&enc->completion_cond, &enc->output_mutex);

		if (enc->output_stop || enc->output_failed) {
			enc->output_processing = false;
			pthread_mutex_unlock(&enc->output_mutex);
			break;
		}

		enc->output_pending--;
		enc->output_processing = true;
		if (enc->async_enabled)
			enc->pipeline_stats.completion_event_waits++;
		pthread_mutex_unlock(&enc->output_mutex);

		bool completion_signalled = false;
		bool completion_latency_valid = false;
		bool submit_to_event_wait_start_valid = false;
		bool completion_event_wait_valid = false;
		uint64_t completion_latency_ns = 0;
		uint64_t submit_to_event_wait_start_ns = 0;
		uint64_t completion_event_wait_ns = 0, completion_event_wait_cpu_ns = 0;
		bool completion_event_wait_cpu_valid = false;
#ifdef _WIN32
		if (enc->async_enabled) {
			const size_t waited_bitstream_index = enc->cur_bitstream;
			struct nv_bitstream *bs = &enc->bitstreams.array[waited_bitstream_index];
			const size_t waited_input_surface_index = bs->input_surface_index;
			/* Give shutdown priority if completion and stop become signalled together. */
			HANDLE wait_handles[2] = {enc->output_stop_event, bs->completion_event};
			const uint64_t completion_wait_start_ns = os_gettime_ns();
			uint64_t completion_wait_cpu_start_ns = 0, completion_wait_cpu_end_ns = 0;
			const bool completion_wait_cpu_start_valid =
				nvenc_get_thread_cpu_time_ns(&completion_wait_cpu_start_ns);
			const uint64_t submitted_ns = bs->submitted_ns;
			DWORD wait_result = WaitForMultipleObjects(2, wait_handles, FALSE, 20000);
			const uint64_t completion_wait_end_ns = os_gettime_ns();
			const bool completion_wait_cpu_end_valid =
				nvenc_get_thread_cpu_time_ns(&completion_wait_cpu_end_ns);
			completion_event_wait_cpu_valid = completion_wait_cpu_start_valid &&
				completion_wait_cpu_end_valid && completion_wait_cpu_end_ns >= completion_wait_cpu_start_ns;
			if (completion_event_wait_cpu_valid)
				completion_event_wait_cpu_ns = completion_wait_cpu_end_ns - completion_wait_cpu_start_ns;
			if (wait_result == WAIT_OBJECT_0) {
				pthread_mutex_lock(&enc->output_mutex);
				enc->output_processing = false;
				pthread_cond_broadcast(&enc->output_cond);
				pthread_mutex_unlock(&enc->output_mutex);
				break;
			}
			if (wait_result != WAIT_OBJECT_0 + 1) {
				if (wait_result == WAIT_TIMEOUT) {
					int buffers_queued;
					uint32_t output_pending;
					size_t queued_requests;
					bool submit_processing;
					uint64_t submissions_accepted;
					uint64_t completion_events_signalled;
					uint64_t packets_produced;
					uint64_t empty_outputs;
					bool output_failed;
					bool eos_sent;
					bool submit_eos_requested;

					pthread_mutex_lock(&enc->output_mutex);
					buffers_queued = enc->buffers_queued;
					output_pending = enc->output_pending;
					queued_requests = enc->submit_queue.num;
					submit_processing = enc->submit_processing;
					submissions_accepted = enc->pipeline_stats.submissions_accepted;
					completion_events_signalled = enc->pipeline_stats.completion_events_signalled;
					packets_produced = enc->pipeline_stats.packets_produced;
					empty_outputs = enc->pipeline_stats.empty_outputs;
					output_failed = enc->output_failed;
					eos_sent = enc->eos_sent;
					submit_eos_requested = enc->submit_eos_requested;
					enc->pipeline_stats.completion_timeouts++;
					pthread_mutex_unlock(&enc->output_mutex);

					error("NVENC completion event timed out after 20 seconds: bitstream=%zu input_surface=%zu "
					      "buffers_queued=%d output_pending=%u queued_requests=%zu submit_processing=%s "
					      "eos_sent=%s submit_eos_requested=%s "
					      "submissions_accepted=%llu completion_signalled=%llu packets_produced=%llu "
					      "empty_outputs=%llu output_failed=%s.",
					      waited_bitstream_index, waited_input_surface_index, buffers_queued, output_pending,
					      queued_requests, submit_processing ? "true" : "false",
					      eos_sent ? "true" : "false", submit_eos_requested ? "true" : "false",
					      (unsigned long long)submissions_accepted,
					      (unsigned long long)completion_events_signalled,
					      (unsigned long long)packets_produced, (unsigned long long)empty_outputs,
					      output_failed ? "true" : "false");
				} else {
					error("Waiting for NVENC completion event failed (Windows error %lu).", GetLastError());
					pthread_mutex_lock(&enc->output_mutex);
					enc->pipeline_stats.completion_errors++;
					pthread_mutex_unlock(&enc->output_mutex);
				}
				pthread_mutex_lock(&enc->output_mutex);
				enc->output_processing = false;
				enc->output_failed = true;
				enc->output_stop = true;
				pthread_cond_broadcast(&enc->submit_cond);
				pthread_cond_broadcast(&enc->output_cond);
				pthread_mutex_unlock(&enc->output_mutex);
				obs_encoder_signal_failure(enc->encoder);
				break;
			}
			completion_signalled = true;
			completion_event_wait_ns = completion_wait_end_ns - completion_wait_start_ns;
			completion_event_wait_valid = true;
			if (submitted_ns && completion_wait_start_ns >= submitted_ns) {
				submit_to_event_wait_start_ns = completion_wait_start_ns - submitted_ns;
				submit_to_event_wait_start_valid = true;
				completion_latency_ns = completion_wait_end_ns - submitted_ns;
				completion_latency_valid = true;
			}
			if (bs->telemetry.valid) {
				bs->telemetry.submit_to_event_wait_start_ns = submit_to_event_wait_start_valid ? submit_to_event_wait_start_ns : 0;
				bs->telemetry.completion_event_wait_ns = completion_event_wait_ns;
				bs->telemetry.completion_event_wait_cpu_ns =
					completion_event_wait_cpu_valid ? completion_event_wait_cpu_ns : 0;
				bs->telemetry.completion_event_wait_cpu_valid = completion_event_wait_cpu_valid;
				bs->telemetry.submit_to_completion_ns = completion_latency_valid ? completion_latency_ns : 0;
			}
		}
#endif

		pthread_mutex_lock(&enc->output_mutex);
		if (completion_signalled) {
			enc->pipeline_stats.completion_events_signalled++;
			if (completion_latency_valid) {
				enc->pipeline_stats.submit_to_completion_ns_total += completion_latency_ns;
				if (completion_latency_ns > enc->pipeline_stats.submit_to_completion_ns_max)
					enc->pipeline_stats.submit_to_completion_ns_max = completion_latency_ns;
				enc->pipeline_stats.submit_to_completion_samples++;
				nvenc_record_latency_histogram(enc->pipeline_stats.submit_to_completion_histogram,
							       completion_latency_ns);
			}
			if (submit_to_event_wait_start_valid) {
				enc->pipeline_stats.submit_to_event_wait_start_ns_total += submit_to_event_wait_start_ns;
				if (submit_to_event_wait_start_ns > enc->pipeline_stats.submit_to_event_wait_start_ns_max)
					enc->pipeline_stats.submit_to_event_wait_start_ns_max = submit_to_event_wait_start_ns;
				enc->pipeline_stats.submit_to_event_wait_start_ns_samples++;
				nvenc_record_latency_histogram(enc->pipeline_stats.submit_to_event_wait_start_histogram,
							       submit_to_event_wait_start_ns);
			}
			if (completion_event_wait_valid) {
				enc->pipeline_stats.completion_event_wait_ns_total += completion_event_wait_ns;
				if (completion_event_wait_ns > enc->pipeline_stats.completion_event_wait_ns_max)
					enc->pipeline_stats.completion_event_wait_ns_max = completion_event_wait_ns;
				enc->pipeline_stats.completion_event_wait_ns_samples++;
				nvenc_record_latency_histogram(enc->pipeline_stats.completion_event_wait_histogram,
							       completion_event_wait_ns);
			}
			if (completion_event_wait_cpu_valid) {
				enc->pipeline_stats.completion_event_wait_cpu_ns_total += completion_event_wait_cpu_ns;
				if (completion_event_wait_cpu_ns > enc->pipeline_stats.completion_event_wait_cpu_ns_max)
					enc->pipeline_stats.completion_event_wait_cpu_ns_max = completion_event_wait_cpu_ns;
				enc->pipeline_stats.completion_event_wait_cpu_ns_samples++;
			}
		}
		const bool stopping = enc->output_stop || enc->output_failed;
		if (stopping)
			enc->output_processing = false;
		pthread_mutex_unlock(&enc->output_mutex);
		if (stopping)
			break;

		/* Completion has been signalled (or synchronous mode is active). */
		if (!get_encoded_packet(enc)) {
			pthread_mutex_lock(&enc->output_mutex);
			enc->pipeline_stats.completion_errors++;
			enc->output_processing = false;
			enc->output_failed = true;
			enc->output_stop = true;
			pthread_cond_broadcast(&enc->submit_cond);
			pthread_cond_broadcast(&enc->output_cond);
			pthread_mutex_unlock(&enc->output_mutex);
			obs_encoder_signal_failure(enc->encoder);
			break;
		}

		pthread_mutex_lock(&enc->output_mutex);
		pthread_cond_broadcast(&enc->output_cond);
		pthread_mutex_unlock(&enc->output_mutex);
	}

	pthread_mutex_lock(&enc->output_mutex);
	enc->output_thread_exited = true;
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
	return NULL;
}

static bool nvenc_stop_output_thread(struct nvenc_data *enc)
{
	if (!enc || !enc->output_thread_started)
		return true;

	pthread_mutex_lock(&enc->output_mutex);
	enc->output_stop = true;
	pthread_cond_broadcast(&enc->completion_cond);
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
#ifdef _WIN32
	if (enc->output_stop_event)
		SetEvent(enc->output_stop_event);
#endif

	if (pthread_equal(pthread_self(), enc->output_thread)) {
		error("NVENC completion worker cannot join itself.");
		return false;
	}

	int ret = pthread_join(enc->output_thread, NULL);
	if (ret != 0) {
		error("NVENC completion worker join returned %s; waiting for its explicit exit boundary.",
		      strerror(ret));
		pthread_mutex_lock(&enc->output_mutex);
		while (!enc->output_thread_exited)
			pthread_cond_wait(&enc->output_cond, &enc->output_mutex);
		pthread_mutex_unlock(&enc->output_mutex);

		const int detach_ret = pthread_detach(enc->output_thread);
		if (detach_ret != 0 && detach_ret != EINVAL)
			error("Unable to detach exited NVENC completion worker: %s", strerror(detach_ret));
	}

	enc->output_thread_started = false;
	return true;
}

/*
 * A failed texture pipeline must release libobs texture leases without racing
 * either NVENC worker. Stop/join submission first, then completion, and only
 * then mark any remaining external inputs non-reusable.
 */
static bool nvenc_abort_texture_pipeline(struct nvenc_data *enc)
{
	if (!enc)
		return false;

	pthread_mutex_lock(&enc->output_mutex);
	enc->output_failed = true;
	enc->output_stop = true;
	enc->submit_stop = true;
	pthread_cond_broadcast(&enc->submit_cond);
	pthread_cond_broadcast(&enc->completion_cond);
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
#ifdef _WIN32
	if (enc->output_stop_event)
		SetEvent(enc->output_stop_event);
#endif

	if (!nvenc_stop_submission_thread(enc)) {
		error("Unable to join NVENC submission worker while aborting a failed texture pipeline.");
		return false;
	}
	if (!nvenc_stop_output_thread(enc)) {
		error("Unable to join NVENC completion worker while aborting a failed texture pipeline.");
		return false;
	}
#ifdef _WIN32
	d3d11_retire_external_inputs(enc);
#endif
	return true;
}

/*
 * A retained libobs lane owns a strong encoder reference. Cleanup must not
 * depend on nvenc_destroy(), because that destructor is unreachable until the
 * lane is released. This detached worker retries cleanup after both NVENC
 * workers have stopped, then asks libobs to release the retained lane. It must
 * not access enc after that call, which may synchronously destroy the context.
 */
static bool nvenc_retry_texture_resources(struct nvenc_data *enc)
{
#ifdef _WIN32
	return d3d11_release_input_textures(enc);
#else
	return enc->non_texture || cuda_opengl_free(enc);
#endif
}

struct nvenc_texture_cleanup_retry_context {
	struct nvenc_data *enc;
	obs_encoder_t *encoder_ref;
};

static void *nvenc_texture_cleanup_retry_thread(void *data)
{
	struct nvenc_texture_cleanup_retry_context *retry = data;
	struct nvenc_data *enc = retry->enc;
	obs_encoder_t *encoder_ref = retry->encoder_ref;
	uint32_t retry_delay_ms = 250;
	os_set_thread_name("NVENC texture cleanup retry");

	for (;;) {
		if (nvenc_abort_texture_pipeline(enc) && nvenc_retry_texture_resources(enc))
			break;
		os_sleep_ms(retry_delay_ms);
		if (retry_delay_ms < 5000)
			retry_delay_ms = retry_delay_ms > 2500 ? 5000 : retry_delay_ms * 2;
	}

	enc->texture_cleanup_failed = false;

	/*
	 * Hold an explicit encoder reference independently of the retained lane.
	 * stop_gpu_encode() can consume an earlier clear request concurrently;
	 * without this reference it could release the lane just before this worker
	 * enters the core API, destroying enc->encoder and this backend context.
	 */
	for (;;) {
		if (obs_encoder_clear_gpu_texture_cleanup_failure(encoder_ref)) {
			pthread_mutex_lock(&enc->output_mutex);
			enc->texture_cleanup_retry_started = false;
			pthread_cond_broadcast(&enc->output_cond);
			pthread_mutex_unlock(&enc->output_mutex);
			bfree(retry);
			/* This may run nvenc_destroy(); do not access enc or retry afterwards. */
			obs_encoder_release(encoder_ref);
			return NULL;
		}
		os_sleep_ms(retry_delay_ms);
		if (retry_delay_ms < 5000)
			retry_delay_ms = retry_delay_ms > 2500 ? 5000 : retry_delay_ms * 2;
	}
}

static bool nvenc_start_texture_cleanup_retry(struct nvenc_data *enc)
{
	if (!enc || !enc->output_sync_initialized)
		return false;

	pthread_mutex_lock(&enc->output_mutex);
	if (enc->texture_cleanup_retry_started) {
		pthread_mutex_unlock(&enc->output_mutex);
		return true;
	}

	obs_encoder_t *encoder_ref = obs_encoder_get_ref(enc->encoder);
	if (!encoder_ref) {
		pthread_mutex_unlock(&enc->output_mutex);
		error("Unable to retain the OBS encoder for NVENC texture-cleanup recovery.");
		return false;
	}

	struct nvenc_texture_cleanup_retry_context *retry = bzalloc(sizeof(*retry));
	if (!retry) {
		pthread_mutex_unlock(&enc->output_mutex);
		obs_encoder_release(encoder_ref);
		error("Unable to allocate the NVENC texture-cleanup retry context.");
		return false;
	}
	retry->enc = enc;
	retry->encoder_ref = encoder_ref;

	pthread_attr_t attr;
	int ret = pthread_attr_init(&attr);
	if (ret != 0) {
		pthread_mutex_unlock(&enc->output_mutex);
		bfree(retry);
		obs_encoder_release(encoder_ref);
		error("Unable to initialize the NVENC texture-cleanup retry worker attributes: %s", strerror(ret));
		return false;
	}

	ret = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (ret != 0) {
		pthread_attr_destroy(&attr);
		pthread_mutex_unlock(&enc->output_mutex);
		bfree(retry);
		obs_encoder_release(encoder_ref);
		error("Unable to configure the NVENC texture-cleanup retry worker: %s", strerror(ret));
		return false;
	}

	pthread_t thread;
	ret = pthread_create(&thread, &attr, nvenc_texture_cleanup_retry_thread, retry);
	pthread_attr_destroy(&attr);
	if (ret != 0) {
		pthread_mutex_unlock(&enc->output_mutex);
		bfree(retry);
		obs_encoder_release(encoder_ref);
		error("Unable to create the NVENC texture-cleanup retry worker: %s", strerror(ret));
		return false;
	}

	/* The new thread blocks on output_mutex until this state is published. */
	enc->texture_cleanup_retry_started = true;
	pthread_mutex_unlock(&enc->output_mutex);
	return true;
}

static void nvenc_mark_sync_outputs_ready(struct nvenc_data *enc)
{
	if (enc->async_enabled)
		return;

	pthread_mutex_lock(&enc->output_mutex);
	const uint32_t processing = enc->output_processing ? 1U : 0U;
	enc->output_pending = (uint32_t)enc->buffers_queued - processing;
	if (enc->output_pending)
		pthread_cond_signal(&enc->completion_cond);
	pthread_mutex_unlock(&enc->output_mutex);
}

static bool nvenc_send_eos(struct nvenc_data *enc)
{
	if (!enc || enc->iterative_enabled)
		return true;

	/* Encoder initialisation can fail after creating the completion worker
	 * but before the submission worker exists. No input can have been accepted
	 * before create returns, so there is nothing to drain or send EOS for. */
	if (!enc->submit_thread_started) {
		if (!enc->encode_started && !enc->submit_queue.num)
			return true;
		error("NVENC cannot drain accepted frames because its submission worker was not created.");
		return false;
	}

	/*
	 * EOS is submitted by the same worker that owns normal NVENC submissions.
	 * This keeps driver-busy retries, completion-event selection and EOS
	 * ordering away from the OBS GPU and caller/UI threads.
	 */
	pthread_mutex_lock(&enc->output_mutex);
	while ((enc->submit_queue.num || enc->submit_processing) && !enc->output_failed)
		pthread_cond_wait(&enc->output_cond, &enc->output_mutex);

	if (enc->output_failed) {
		pthread_mutex_unlock(&enc->output_mutex);
		return false;
	}
	if (enc->eos_sent || !enc->encode_started) {
		pthread_mutex_unlock(&enc->output_mutex);
		return true;
	}

	enc->submit_eos_requested = true;
	pthread_cond_signal(&enc->submit_cond);
	pthread_cond_broadcast(&enc->output_cond);
	while (!enc->eos_sent && !enc->output_failed)
		pthread_cond_wait(&enc->output_cond, &enc->output_mutex);

	const bool success = enc->eos_sent && !enc->output_failed;
	pthread_mutex_unlock(&enc->output_mutex);
	return success;
}

static bool nvenc_drain_texture_encode(void *data)
{
	struct nvenc_data *enc = data;
	if (!enc)
		return false;

	/* Iterative mode copies each source into private retained storage and does
	 * not hold libobs lane surfaces after the callback returns. */
	if (enc->iterative_enabled)
		return true;

	if (!nvenc_send_eos(enc)) {
		enc->texture_cleanup_failed = true;
		if (!nvenc_start_texture_cleanup_retry(enc))
			error("NVENC texture cleanup failed and its retry worker could not be started; retaining backend resources.");
		return false;
	}

	pthread_mutex_lock(&enc->output_mutex);
	while ((enc->buffers_queued || enc->submit_queue.num || enc->submit_processing ||
		enc->output_processing) && !enc->output_failed)
		pthread_cond_wait(&enc->output_cond, &enc->output_mutex);
	const bool drained = !enc->output_failed && !enc->buffers_queued && !enc->submit_queue.num &&
			     !enc->submit_processing && !enc->output_processing;
	pthread_mutex_unlock(&enc->output_mutex);

	if (!drained) {
		enc->texture_cleanup_failed = true;
		if (!nvenc_start_texture_cleanup_retry(enc))
			error("NVENC texture drain failed and its cleanup retry worker could not be started; retaining backend resources.");
		return false;
	}
	return true;
}

static void nvenc_release_current_packet(struct nvenc_data *enc)
{
	if (!enc->current_packet_valid)
		return;
	bfree(enc->current_packet.data);
	memset(&enc->current_packet, 0, sizeof(enc->current_packet));
	enc->current_packet_valid = false;
}

static void nvenc_take_packet(struct nvenc_data *enc, struct encoder_packet *packet, bool *received_packet)
{
	nvenc_release_current_packet(enc);
	*received_packet = false;
	pthread_mutex_lock(&enc->output_mutex);
	if (!enc->packets.num) {
		pthread_mutex_unlock(&enc->output_mutex);
		return;
	}

	enc->current_packet = enc->packets.array[0];
	da_erase(enc->packets, 0);
	enc->current_packet_valid = true;
	enc->pipeline_stats.packets_delivered++;
	enc->pipeline_stats.bytes_delivered += enc->current_packet.size;
	pthread_mutex_unlock(&enc->output_mutex);

	packet->data = enc->current_packet.data;
	packet->size = enc->current_packet.size;
	packet->type = OBS_ENCODER_VIDEO;
	packet->pts = enc->current_packet.pts;
	packet->dts = enc->current_packet.dts;
	packet->keyframe = enc->current_packet.keyframe;
	packet->priority = enc->current_packet.priority;
	*received_packet = true;
}

/* Cross-file backend callback wrapper. The packet owner remains enc->current_packet
 * until the next poll, preserving the existing OBS callback lifetime contract. */
void nvenc_poll_packet(struct nvenc_data *enc, struct encoder_packet *packet, bool *received_packet)
{
	nvenc_take_packet(enc, packet, received_packet);
}

static bool nvenc_flush(void *data, struct encoder_packet *packet, bool *received_packet)
{
	struct nvenc_data *enc = data;
	enc->packet_timebase_num = packet->timebase_num;

	if (enc->iterative_enabled)
		return nvenc_iterative_flush_frames(enc, packet, received_packet);

	if (!nvenc_send_eos(enc))
		return false;

	pthread_mutex_lock(&enc->output_mutex);
	while (!enc->packets.num && enc->buffers_queued && !enc->output_failed)
		pthread_cond_wait(&enc->output_cond, &enc->output_mutex);
	const bool output_failed = enc->output_failed;
	pthread_mutex_unlock(&enc->output_mutex);
	if (output_failed)
		return false;

	nvenc_take_packet(enc, packet, received_packet);
	return true;
}

struct roi_params {
	uint32_t mb_width;
	uint32_t mb_height;
	uint32_t mb_size;
	bool av1;
	int8_t *map;
};

static void roi_cb(void *param, struct obs_encoder_roi *roi)
{
	const struct roi_params *rp = param;
	if (!rp || !roi || !rp->map || !rp->mb_size || roi->right <= roi->left ||
	    roi->bottom <= roi->top || !isfinite(roi->priority))
		return;

	const int8_t qp_val = nvenc_iterative_roi_qp_delta(rp->av1, roi->priority);

	const uint32_t roi_left = roi->left / rp->mb_size;
	const uint32_t roi_top = roi->top / rp->mb_size;
	const uint32_t roi_right = (roi->right - 1) / rp->mb_size;
	const uint32_t roi_bottom = (roi->bottom - 1) / rp->mb_size;

	if (roi_left >= rp->mb_width || roi_top >= rp->mb_height)
		return;

	const uint32_t right = roi_right < rp->mb_width ? roi_right : rp->mb_width - 1;
	const uint32_t bottom = roi_bottom < rp->mb_height ? roi_bottom : rp->mb_height - 1;
	for (uint32_t mb_y = roi_top; mb_y <= bottom; mb_y++) {
		for (uint32_t mb_x = roi_left; mb_x <= right; mb_x++) {
			const size_t index = (size_t)mb_y * rp->mb_width + mb_x;
			rp->map[index] = qp_val;
		}
	}
}

static bool add_roi(struct nvenc_data *enc, NV_ENC_PIC_PARAMS *params)
{
	if (!enc || !params || !enc->cx || !enc->cy)
		return false;

	const uint32_t increment = obs_encoder_get_roi_increment(enc->encoder);
	if (enc->roi_map && enc->roi_increment == increment) {
		if (!enc->roi_map_size || enc->roi_map_size > UINT32_MAX)
			return false;
		params->qpDeltaMap = enc->roi_map;
		params->qpDeltaMapSize = (uint32_t)enc->roi_map_size;
		return true;
	}

	uint32_t mb_size = 0;
	switch (enc->codec) {
	case CODEC_H264:
		mb_size = 16;
		break;
	case CODEC_HEVC:
		mb_size = 32;
		break;
	case CODEC_AV1:
		mb_size = 64;
		break;
	default:
		return false;
	}

	const size_t mb_width = (size_t)(enc->cx / mb_size) + (enc->cx % mb_size != 0);
	const size_t mb_height = (size_t)(enc->cy / mb_size) + (enc->cy % mb_size != 0);
	if (!mb_width || !mb_height || mb_width > SIZE_MAX / mb_height)
		return false;

	const size_t map_size = mb_width * mb_height;
	if (!map_size || map_size > UINT32_MAX)
		return false;

	if (!enc->roi_map || map_size != enc->roi_map_size) {
		int8_t *new_map = brealloc(enc->roi_map, map_size);
		if (!new_map)
			return false;
		enc->roi_map = new_map;
		enc->roi_map_size = map_size;
	}

	memset(enc->roi_map, 0, map_size);
	struct roi_params par = {
		.mb_width = (uint32_t)mb_width,
		.mb_height = (uint32_t)mb_height,
		.mb_size = mb_size,
		.av1 = enc->codec == CODEC_AV1,
		.map = enc->roi_map,
	};
	obs_encoder_enum_roi(enc->encoder, roi_cb, &par);

	enc->roi_increment = increment;
	params->qpDeltaMap = enc->roi_map;
	params->qpDeltaMapSize = (uint32_t)map_size;
	return true;
}
static double nvenc_measure_luma_psnr(const struct encoder_frame *frame, const uint8_t *reconstructed,
				    size_t reconstructed_pitch, uint32_t width, uint32_t height, bool ten_bit)
{
	if (!frame || !frame->data[0] || !reconstructed || !width || !height || !frame->linesize[0])
		return -1.0;

	const size_t bytes_per_sample = ten_bit ? sizeof(uint16_t) : sizeof(uint8_t);
	if ((size_t)width > SIZE_MAX / bytes_per_sample)
		return -1.0;

	const size_t row_bytes = (size_t)width * bytes_per_sample;
	if ((size_t)frame->linesize[0] < row_bytes || reconstructed_pitch < row_bytes)
		return -1.0;
	if ((size_t)height > SIZE_MAX / frame->linesize[0] ||
	    (size_t)height > SIZE_MAX / reconstructed_pitch)
		return -1.0;

	const uint64_t sample_count = (uint64_t)width * (uint64_t)height;
	const uint64_t peak_sample = ten_bit ? 1023U : 255U;
	const uint64_t max_squared_error = peak_sample * peak_sample;
	if (!sample_count || sample_count > UINT64_MAX / max_squared_error)
		return -1.0;

	uint64_t squared_error = 0;
	for (uint32_t y = 0; y < height; y++) {
		const uint8_t *source_row = frame->data[0] + (size_t)y * frame->linesize[0];
		const uint8_t *recon_row = reconstructed + (size_t)y * reconstructed_pitch;
		uint32_t x = 0;

#ifdef NVENC_HAVE_SSE2
		uint32_t lanes[4];
		const __m128i zero = _mm_setzero_si128();
		if (ten_bit) {
			const uint16_t *source = (const uint16_t *)source_row;
			const uint16_t *recon = (const uint16_t *)recon_row;
			for (; width - x >= 8; x += 8) {
				const __m128i source_samples =
					_mm_srli_epi16(_mm_loadu_si128((const __m128i *)(source + x)), 6);
				const __m128i recon_samples =
					_mm_srli_epi16(_mm_loadu_si128((const __m128i *)(recon + x)), 6);
				const __m128i difference = _mm_sub_epi16(source_samples, recon_samples);
				const __m128i pair_error = _mm_madd_epi16(difference, difference);
				_mm_storeu_si128((__m128i *)lanes, pair_error);
				squared_error += (uint64_t)lanes[0] + lanes[1] + lanes[2] + lanes[3];
			}
		} else {
			for (; width - x >= 16; x += 16) {
				const __m128i source_samples = _mm_loadu_si128((const __m128i *)(source_row + x));
				const __m128i recon_samples = _mm_loadu_si128((const __m128i *)(recon_row + x));
				const __m128i source_lo = _mm_unpacklo_epi8(source_samples, zero);
				const __m128i source_hi = _mm_unpackhi_epi8(source_samples, zero);
				const __m128i recon_lo = _mm_unpacklo_epi8(recon_samples, zero);
				const __m128i recon_hi = _mm_unpackhi_epi8(recon_samples, zero);
				const __m128i diff_lo = _mm_sub_epi16(source_lo, recon_lo);
				const __m128i diff_hi = _mm_sub_epi16(source_hi, recon_hi);
				const __m128i error_lo = _mm_madd_epi16(diff_lo, diff_lo);
				const __m128i error_hi = _mm_madd_epi16(diff_hi, diff_hi);
				_mm_storeu_si128((__m128i *)lanes, error_lo);
				squared_error += (uint64_t)lanes[0] + lanes[1] + lanes[2] + lanes[3];
				_mm_storeu_si128((__m128i *)lanes, error_hi);
				squared_error += (uint64_t)lanes[0] + lanes[1] + lanes[2] + lanes[3];
			}
		}
#endif

		if (ten_bit) {
			const uint16_t *source = (const uint16_t *)source_row;
			const uint16_t *recon = (const uint16_t *)recon_row;
			for (; x < width; x++) {
				const int32_t difference = (int32_t)(source[x] >> 6) - (int32_t)(recon[x] >> 6);
				squared_error += (uint64_t)(difference * difference);
			}
		} else {
			for (; x < width; x++) {
				const int32_t difference = (int32_t)source_row[x] - (int32_t)recon_row[x];
				squared_error += (uint64_t)(difference * difference);
			}
		}
	}

	if (!squared_error)
		return 99.0;

	const double peak = ten_bit ? 1023.0 : 255.0;
	const double mse = (double)squared_error / (double)sample_count;
	return 10.0 * log10((peak * peak) / mse);
}

static void *nvenc_iterative_measure_thread(void *data)
{
	struct nvenc_data *enc = data;

	for (;;) {
		pthread_mutex_lock(&enc->iterative_work_mutex);
		while (!enc->iterative_work_queue.num && !enc->iterative_encode_requested &&
		       !enc->iterative_work_stop)
			pthread_cond_wait(&enc->iterative_work_cond, &enc->iterative_work_mutex);

		if (!enc->iterative_work_queue.num && !enc->iterative_encode_requested &&
		    enc->iterative_work_stop) {
			pthread_mutex_unlock(&enc->iterative_work_mutex);
			break;
		}

		if (enc->iterative_encode_requested) {
			NV_ENC_PIC_PARAMS *params = enc->iterative_encode_params;
			enc->iterative_encode_requested = false;
			enc->iterative_encode_in_progress = true;
			pthread_mutex_unlock(&enc->iterative_work_mutex);

			NVENCSTATUS status = NV_ENC_ERR_ENCODER_BUSY;
			for (uint32_t retries = 0; retries <= 50; retries++) {
				nvenc_stat_increment(enc, &enc->pipeline_stats.encode_picture_attempts);
				status = nv.nvEncEncodePicture(enc->session, params);
				if (status != NV_ENC_ERR_ENCODER_BUSY || retries == 50)
					break;

				/* Retry delay is isolated to the iterative worker. */
				os_sleep_ms(2);
				pthread_mutex_lock(&enc->iterative_work_mutex);
				const bool stopping = enc->iterative_work_stop;
				pthread_mutex_unlock(&enc->iterative_work_mutex);
				if (stopping)
					break;
			}

			pthread_mutex_lock(&enc->iterative_work_mutex);
			enc->iterative_encode_status = status;
			enc->iterative_encode_in_progress = false;
			enc->iterative_encode_complete = true;
			pthread_cond_broadcast(&enc->iterative_work_cond);
			pthread_mutex_unlock(&enc->iterative_work_mutex);
			continue;
		}

		struct nvenc_iterative_work *work = enc->iterative_work_queue.array[0];
		da_erase(enc->iterative_work_queue, 0);
		pthread_mutex_unlock(&enc->iterative_work_mutex);

		bool success = work->recon_index < enc->recon_surfaces.num;
		if (success && !work->skipped_output) {
			struct nv_cuda_recon_surface *recon = &enc->recon_surfaces.array[work->recon_index];
			const size_t bytes_per_sample = enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT ? 2U : 1U;
			const size_t destination_pitch = (size_t)enc->cx * bytes_per_sample;
			success = cuda_copy_recon_luma(enc, recon, enc->iterative_recon_readback, destination_pitch);
			if (success) {
				struct encoder_frame source = {0};
				source.data[0] = work->source_luma;
				source.linesize[0] = work->source_luma_pitch;
				source.pts = work->output.pts;
				work->psnr = nvenc_measure_luma_psnr(&source, enc->iterative_recon_readback,
								     destination_pitch, enc->cx, enc->cy,
								     enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT);
				success = work->psnr >= 0.0;
			}
		}

		pthread_mutex_lock(&enc->iterative_work_mutex);
		if (work->recon_index < enc->recon_surfaces.num)
			enc->recon_surfaces.array[work->recon_index].readback_pending = false;
		work->success = success;
		da_push_back(enc->iterative_result_queue, &work);
		pthread_cond_broadcast(&enc->iterative_work_cond);
		pthread_mutex_unlock(&enc->iterative_work_mutex);

		/* PSNR work has completed. Wake the submit worker to apply the result
		 * and advance the next candidate; never run state-machine work on this
		 * measurement thread or on the video callback. */
		pthread_mutex_lock(&enc->output_mutex);
		if (!enc->iterative_flushing && !enc->submit_stop && !enc->output_failed) {
			enc->iterative_progress_requested = true;
			pthread_cond_signal(&enc->submit_cond);
		}
		pthread_mutex_unlock(&enc->output_mutex);
	}

	pthread_mutex_lock(&enc->iterative_work_mutex);
	enc->iterative_work_thread_exited = true;
	pthread_cond_broadcast(&enc->iterative_work_cond);
	pthread_mutex_unlock(&enc->iterative_work_mutex);
	return NULL;
}

static bool nvenc_iterative_queue_measurement(struct nvenc_data *enc, struct nvenc_iterative_frame *frame,
					      struct nvenc_packet *output, uint32_t candidate_index,
					      size_t recon_index, bool skipped_output)
{
	if (!enc || !frame || !output || recon_index >= enc->recon_surfaces.num)
		return false;

	const bool ten_bit = enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
	const size_t bytes_per_sample = ten_bit ? sizeof(uint16_t) : sizeof(uint8_t);
	if ((size_t)enc->cx > SIZE_MAX / bytes_per_sample)
		return false;

	const size_t reconstructed_pitch = (size_t)enc->cx * bytes_per_sample;
	if ((size_t)enc->cy > SIZE_MAX / reconstructed_pitch ||
	    reconstructed_pitch * (size_t)enc->cy > enc->iterative_recon_readback_size ||
	    !enc->iterative_recon_readback)
		return false;

	struct nvenc_iterative_work *work = bzalloc(sizeof(*work));
	if (!work)
		return false;

	struct nv_cuda_recon_surface *recon = &enc->recon_surfaces.array[recon_index];
	pthread_mutex_lock(&enc->iterative_work_mutex);
	if (recon->readback_pending) {
		pthread_mutex_unlock(&enc->iterative_work_mutex);
		bfree(work);
		return false;
	}
	recon->readback_pending = true;
	pthread_mutex_unlock(&enc->iterative_work_mutex);

	if (!cuda_unmap_recon_surface(enc, recon)) {
		pthread_mutex_lock(&enc->iterative_work_mutex);
		recon->readback_pending = false;
		pthread_mutex_unlock(&enc->iterative_work_mutex);
		bfree(work);
		return false;
	}

	work->frame_idx = frame->frame_idx;
	work->candidate_index = candidate_index;
	work->recon_index = recon_index;
	work->source_luma = frame->source_luma;
	work->source_luma_pitch = frame->source_luma_pitch;
	work->qp_delta = frame->candidate_qp_delta[candidate_index];
	work->state_buffer_idx = frame->candidate_state_idx[candidate_index];
	work->output = *output;
	work->skipped_output = skipped_output;

	pthread_mutex_lock(&enc->iterative_work_mutex);
	frame->candidate_processing++;
	da_push_back(enc->iterative_work_queue, &work);
	enc->iterative_work_inflight++;
	pthread_cond_signal(&enc->iterative_work_cond);
	pthread_mutex_unlock(&enc->iterative_work_mutex);

	memset(output, 0, sizeof(*output));
	return true;
}

static bool nvenc_iterative_apply_completed_measurements(struct nvenc_data *enc)
{
	for (;;) {
		pthread_mutex_lock(&enc->iterative_work_mutex);
		if (!enc->iterative_result_queue.num) {
			pthread_mutex_unlock(&enc->iterative_work_mutex);
			return true;
		}
		struct nvenc_iterative_work *work = enc->iterative_result_queue.array[0];
		da_erase(enc->iterative_result_queue, 0);
		pthread_mutex_unlock(&enc->iterative_work_mutex);

		struct nvenc_iterative_frame *frame = nvenc_iterative_find_frame(enc, work->frame_idx);
		if (!work->success || !frame || !frame->candidate_processing ||
		    work->candidate_index != frame->candidate_completed) {
			error("Iterative measurement worker returned an invalid result for frame %u candidate %u.",
			      work->frame_idx, work->candidate_index);
			bfree(work->output.data);
				bfree(work);
			return false;
		}

		frame->candidate_processing--;
		struct nvenc_iterative_measurement measurement = {
			.luma_psnr = work->psnr,
			.bitstream_size = work->output.size,
			.qp_delta = work->qp_delta,
			.state_buffer_idx = work->state_buffer_idx,
			.valid = !work->skipped_output,
			.attempted = true,
		};
		frame->measurements[work->candidate_index] = measurement;
		frame->candidate_completed++;

		if (nvenc_iterative_candidate_better(&measurement, &frame->best_measurement,
						     enc->props.iterative_target_psnr)) {
			bfree(frame->best_packet.data);
			frame->best_packet = work->output;
			memset(&work->output, 0, sizeof(work->output));
			frame->best_measurement = measurement;
		}

		bfree(work->output.data);
		bfree(work);

		pthread_mutex_lock(&enc->iterative_work_mutex);
		if (!enc->iterative_work_inflight) {
			pthread_mutex_unlock(&enc->iterative_work_mutex);
			error("Iterative measurement work accounting underflow.");
			return false;
		}
		enc->iterative_work_inflight--;
		pthread_cond_broadcast(&enc->iterative_work_cond);
		pthread_mutex_unlock(&enc->iterative_work_mutex);

		if (frame->candidate_completed < frame->candidate_submitted)
			continue;

		if (frame->candidate_submitted < enc->iterative_max_iterations) {
			bool submitted = false;
			if (!nvenc_iterative_submit_candidate(enc, frame, &submitted))
				return false;
		} else if (!nvenc_iterative_restore_frame(enc, frame)) {
			return false;
		}
	}
}

static bool nvenc_iterative_wait_for_measurements(struct nvenc_data *enc)
{
	for (;;) {
		if (!nvenc_iterative_apply_completed_measurements(enc))
			return false;

		pthread_mutex_lock(&enc->iterative_work_mutex);
		if (!enc->iterative_work_inflight) {
			pthread_mutex_unlock(&enc->iterative_work_mutex);
			return true;
		}
		while (enc->iterative_work_inflight && !enc->iterative_result_queue.num)
			pthread_cond_wait(&enc->iterative_work_cond, &enc->iterative_work_mutex);
		pthread_mutex_unlock(&enc->iterative_work_mutex);
	}
}

static bool nvenc_unmap_iterative_input(struct nvenc_data *enc, struct nv_cuda_surface *surface,
					const char *operation)
{
	if (!surface)
		return false;

	if (!surface->mapped_res) {
		pthread_mutex_lock(&enc->output_mutex);
		surface->iterative_busy = false;
		pthread_cond_broadcast(&enc->output_cond);
		pthread_mutex_unlock(&enc->output_mutex);
		return true;
	}

	NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, surface->mapped_res);
	if (NV_FAILED(status)) {
		nv_failed(enc->encoder, status, __FUNCTION__, operation);
		return false;
	}

	surface->mapped_res = NULL;
	pthread_mutex_lock(&enc->output_mutex);
	surface->iterative_busy = false;
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
	return true;
}

static struct nvenc_iterative_frame *nvenc_iterative_find_frame(struct nvenc_data *enc, uint32_t frame_idx)
{
	for (size_t i = 0; i < enc->iterative_frames.num; i++) {
		struct nvenc_iterative_frame *frame = enc->iterative_frames.array[i];
		if (frame && nvenc_iterative_frame_idx_matches(frame->frame_idx, frame_idx))
			return frame;
	}

	return NULL;
}

static struct nvenc_iterative_frame *nvenc_iterative_find_unsubmitted(struct nvenc_data *enc)
{
	for (size_t i = 0; i < enc->iterative_frames.num; i++) {
		struct nvenc_iterative_frame *frame = enc->iterative_frames.array[i];
		if (frame && !frame->encode_submitted && !frame->state_restored)
			return frame;
	}

	return NULL;
}

static bool nvenc_iterative_has_overlay_pending(const struct nvenc_data *enc)
{
	for (size_t i = 0; i < enc->iterative_frames.num; i++) {
		const struct nvenc_iterative_frame *frame = enc->iterative_frames.array[i];
		if (frame && frame->state_restored && frame->overlay_pending)
			return true;
	}

	return false;
}

static bool nvenc_iterative_release_frame(struct nvenc_data *enc, struct nvenc_iterative_frame *frame,
					  bool preserve_packet)
{
	if (!frame)
		return true;

	bool success = true;
	if (frame->input_surface_idx >= enc->surfaces.num) {
		error("Iterative frame %u references invalid input surface %zu during release.",
		      frame->frame_idx, frame->input_surface_idx);
		success = false;
	} else {
		struct nv_cuda_surface *surface = &enc->surfaces.array[frame->input_surface_idx];
		if (!nvenc_unmap_iterative_input(enc, surface,
						 "nvEncUnmapInputResource(iterative frame release)"))
			success = false;
	}

	bfree(frame->source_luma);
	frame->source_luma = NULL;
	if (!preserve_packet) {
		bfree(frame->best_packet.data);
		frame->best_packet.data = NULL;
		frame->best_packet.size = 0;
	}
	return success;
}

static bool nvenc_iterative_remove_frame(struct nvenc_data *enc, struct nvenc_iterative_frame *frame)
{
	if (!enc || !frame)
		return false;

	for (size_t i = 0; i < enc->iterative_frames.num; i++) {
		if (enc->iterative_frames.array[i] != frame)
			continue;

		if (!nvenc_iterative_release_frame(enc, frame, false))
			return false;
		da_erase(enc->iterative_frames, i);
		bfree(frame);
		return true;
	}

	return false;
}

static bool nvenc_iterative_release_candidate_states(struct nvenc_data *enc,
						     struct nvenc_iterative_frame *frame)
{
	bool success = true;

	for (uint32_t i = 0; i < frame->candidate_submitted; i++) {
		if (!nvenc_iterative_state_slot_release(enc->iterative_state_slots,
							enc->iterative_state_buffer_count,
							frame->candidate_state_idx[i])) {
			error("Iterative frame %u attempted to release unavailable state slot %u.",
			      frame->frame_idx, frame->candidate_state_idx[i]);
			success = false;
		}
	}

	return success;
}


/* Queues one completed display packet for OBS. */
static void nvenc_iterative_queue_packet(struct nvenc_data *enc, struct nvenc_packet *packet)
{
	if (!packet || !packet->data || !packet->size) {
		if (packet) {
			bfree(packet->data);
			memset(packet, 0, sizeof(*packet));
		}
		return;
	}

	pthread_mutex_lock(&enc->output_mutex);
	da_push_back(enc->packets, packet);
	memset(packet, 0, sizeof(*packet));
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);
}

static bool nvenc_iterative_bframes_may_be_references(const struct nvenc_data *enc)
{
	if (!enc)
		return false;

	NV_ENC_BFRAME_REF_MODE mode = NV_ENC_BFRAME_REF_MODE_DISABLED;
	switch (enc->codec) {
	case CODEC_H264:
		mode = enc->config.encodeCodecConfig.h264Config.useBFramesAsRef;
		break;
	case CODEC_HEVC:
		mode = enc->config.encodeCodecConfig.hevcConfig.useBFramesAsRef;
		break;
	case CODEC_AV1:
		mode = enc->config.encodeCodecConfig.av1Config.useBFramesAsRef;
		break;
	}

	/*
	 * NV_ENC_LOCK_BITSTREAM reports the picture type but does not identify
	 * whether an individual B picture is a reference. MIDDLE and HIERARCHICAL
	 * modes still use some B pictures as references. Conservatively protect
	 * every B picture whenever references are enabled; this may over-promote
	 * leaf B pictures, but never marks an unknown reference picture disposable.
	 */
	return nvenc_iterative_bframe_mode_may_reference((uint32_t)mode);
}

static int nvenc_iterative_packet_priority(const struct nvenc_data *enc, NV_ENC_PIC_TYPE picture_type)
{
	switch (picture_type) {
	case NV_ENC_PIC_TYPE_I:
	case NV_ENC_PIC_TYPE_BI:
	case NV_ENC_PIC_TYPE_IDR:
#ifdef NVENC_12_2_OR_LATER
	case NV_ENC_PIC_TYPE_SWITCH:
#endif
		return OBS_NAL_PRIORITY_HIGHEST;
	case NV_ENC_PIC_TYPE_P:
		return OBS_NAL_PRIORITY_HIGH;
	case NV_ENC_PIC_TYPE_B:
		return nvenc_iterative_bframes_may_be_references(enc)
			       ? OBS_NAL_PRIORITY_HIGH
			       : OBS_NAL_PRIORITY_DISPOSABLE;
	default:
		return OBS_NAL_PRIORITY_DISPOSABLE;
	}
}


static bool nvenc_iterative_apply_pending_reconfigure(struct nvenc_data *enc)
{
	if (!enc->iterative_reconfigure_pending)
		return true;

	uint32_t pending_encode_frames = 0;
	uint32_t pending_display_outputs = 0;
	for (size_t i = 0; i < enc->iterative_frames.num; i++) {
		const struct nvenc_iterative_frame *frame = enc->iterative_frames.array[i];
		if (!frame)
			continue;
		/*
		 * Frames retained only by the external-lookahead queue have not yet
		 * entered PTD encoding. A bitrate reconfigure can be applied before
		 * those frames are submitted. Submitted frames and AV1 overlays must
		 * remain drained so a candidate set can never span two RC configs.
		 */
		if (frame->encode_submitted)
			pending_encode_frames++;
		if (frame->state_restored && frame->overlay_pending)
			pending_display_outputs++;
	}

	if (!nvenc_iterative_reconfigure_safe(enc->iterative_state_slots, enc->iterative_state_buffer_count,
					      pending_encode_frames, (uint32_t)enc->buffers_queued,
					      enc->iterative_ready_outputs, enc->iterative_deferred_count,
					      pending_display_outputs))
		return true;

	return nvenc_apply_reconfigure(enc, true);
}

static bool nvenc_iterative_submit_candidate(struct nvenc_data *enc, struct nvenc_iterative_frame *frame,
					     bool *submitted)
{
	if (!submitted)
		return false;
	*submitted = false;

	if (!enc || !frame || frame->state_restored || !frame->source_luma ||
	    frame->input_surface_idx >= enc->surfaces.num)
		return false;

	if (!nvenc_get_sequence_header(enc))
		return false;

	if (frame->candidate_submitted >= enc->iterative_max_iterations ||
	    frame->candidate_submitted >= NVENC_ITERATIVE_MAX_CANDIDATES) {
		error("Iterative frame %u has reached its candidate budget.", frame->frame_idx);
		return false;
	}
	/* Multiple candidates may be outstanding. Completion is tracked
	 * separately via candidate_completed and frameIdxDisplay. */

	/* Ring pressure is transient; retain the frame and retry after completion. */
	if (!nvenc_iterative_ring_can_claim((uint32_t)enc->buffers_queued, enc->buf_count))
		return true;

	const int qp_min = enc->codec == CODEC_AV1 ? -128 : -51;
	const int qp_max = enc->codec == CODEC_AV1 ? 127 : 51;
	const double target_psnr = enc->props.iterative_target_psnr > 0.0
					   ? enc->props.iterative_target_psnr
					   : 40.0;

	int32_t qp_delta = 0;
	if (!nvenc_iterative_next_qp_delta(frame->measurements, frame->candidate_completed,
					   target_psnr, qp_min, qp_max, &qp_delta))
		return false;

	uint32_t state_slot = UINT32_MAX;
	if (!nvenc_iterative_state_slot_acquire(enc->iterative_state_slots,
						enc->iterative_state_buffer_count, &state_slot))
		return true;

	struct nv_cuda_surface *input = &enc->surfaces.array[frame->input_surface_idx];
	if (!input->mapped_res) {
		nvenc_iterative_state_slot_release(enc->iterative_state_slots, enc->iterative_state_buffer_count,
						   state_slot);
		error("Iterative frame %u input surface is no longer mapped.", frame->frame_idx);
		return false;
	}

	const size_t output_index = enc->next_bitstream;
	if (output_index >= enc->bitstreams.num || output_index >= enc->recon_surfaces.num) {
		nvenc_iterative_state_slot_release(enc->iterative_state_slots, enc->iterative_state_buffer_count,
						   state_slot);
		error("Iterative output index %zu is outside the allocated output ring.", output_index);
		return false;
	}
	if (!nvenc_iterative_ring_claim(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index)) {
		nvenc_iterative_state_slot_release(enc->iterative_state_slots, enc->iterative_state_buffer_count,
						   state_slot);
		return true;
	}

	struct nv_cuda_recon_surface *recon = &enc->recon_surfaces.array[output_index];
	pthread_mutex_lock(&enc->iterative_work_mutex);
	const bool recon_readback_pending = recon->readback_pending;
	pthread_mutex_unlock(&enc->iterative_work_mutex);
	if (recon_readback_pending) {
		nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index);
		nvenc_iterative_state_slot_release(enc->iterative_state_slots, enc->iterative_state_buffer_count,
						   state_slot);
		return true;
	}
	if (!cuda_map_recon_surface(enc, recon)) {
		nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index);
		nvenc_iterative_state_slot_release(enc->iterative_state_slots, enc->iterative_state_buffer_count,
						   state_slot);
		error("Failed to map reconstructed-frame surface %zu for frame %u.", output_index, frame->frame_idx);
		return false;
	}

	NV_ENC_PIC_PARAMS params = {NV_ENC_PIC_PARAMS_VER};
	params.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
	params.inputBuffer = input->mapped_res;
	params.inputTimeStamp = (uint64_t)frame->pts;
	params.inputDuration = frame->duration ? frame->duration : 1;
	params.inputWidth = enc->cx;
	params.inputHeight = enc->cy;
	params.inputPitch = nvenc_input_pitch(enc);
	params.bufferFmt = enc->surface_format;
	params.outputBitstream = enc->bitstreams.array[output_index].ptr;
	params.frameIdx = frame->frame_idx;
	params.stateBufferIdx = state_slot;
	params.outputReconBuffer = recon->mapped_res;
	params.encodePicFlags = NV_ENC_PIC_FLAG_DISABLE_ENC_STATE_ADVANCE |
				NV_ENC_PIC_FLAG_OUTPUT_RECON_FRAME;

#ifdef NVENC_13_0_OR_LATER
	if (enc->cll) {
		if (enc->codec == CODEC_AV1)
			params.codecPicParams.av1PicParams.pMaxCll = enc->cll;
		else if (enc->codec == CODEC_HEVC)
			params.codecPicParams.hevcPicParams.pMaxCll = enc->cll;
	}
	if (enc->mdi) {
		if (enc->codec == CODEC_AV1)
			params.codecPicParams.av1PicParams.pMasteringDisplay = enc->mdi;
		else if (enc->codec == CODEC_HEVC)
			params.codecPicParams.hevcPicParams.pMasteringDisplay = enc->mdi;
	}
#endif

	if (!add_roi(enc, &params) || !params.qpDeltaMap || !params.qpDeltaMapSize) {
		cuda_unmap_recon_surface(enc, recon);
		nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index);
		nvenc_iterative_state_slot_release(enc->iterative_state_slots, enc->iterative_state_buffer_count,
						   state_slot);
		error("Failed to allocate the iterative NVENC QP delta map.");
		return false;
	}

	if (params.qpDeltaMapSize > enc->iterative_candidate_map_size) {
		int8_t *candidate_map = brealloc(enc->iterative_candidate_map, params.qpDeltaMapSize);
		if (!candidate_map) {
			cuda_unmap_recon_surface(enc, recon);
			nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index);
			nvenc_iterative_state_slot_release(enc->iterative_state_slots, enc->iterative_state_buffer_count,
							   state_slot);
			error("Failed to grow the reusable QP delta map for iterative frame %u.", frame->frame_idx);
			return false;
		}
		enc->iterative_candidate_map = candidate_map;
		enc->iterative_candidate_map_size = params.qpDeltaMapSize;
	}
	int8_t *candidate_map = enc->iterative_candidate_map;

	for (uint32_t i = 0; i < params.qpDeltaMapSize; i++) {
		int value = (int)params.qpDeltaMap[i] + qp_delta;
		if (value < qp_min)
			value = qp_min;
		else if (value > qp_max)
			value = qp_max;
		candidate_map[i] = (int8_t)value;
	}
	params.qpDeltaMap = candidate_map;

	/* Keep active callbacks nonblocking: a busy candidate retains its mapped
	 * input, but gives back temporary output, reconstruction and state slots. */
	NVENCSTATUS status = enc->iterative_flushing ? nvenc_encode_picture_retry(enc, &params)
						 : nvenc_encode_picture_once(enc, &params);
	if (status == NV_ENC_ERR_ENCODER_BUSY) {
		if (!cuda_unmap_recon_surface(enc, recon)) {
			error("Failed to release reconstruction surface after deferred iterative submission.");
			return false;
		}
		if (!nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count,
						  (uint32_t)output_index) ||
		    !nvenc_iterative_state_slot_release(enc->iterative_state_slots,
							enc->iterative_state_buffer_count, state_slot)) {
			error("Failed to release iterative reservations after deferred submission.");
			return false;
		}
		return true;
	}

	const uint32_t candidate_index = frame->candidate_submitted;
	if (status != NV_ENC_SUCCESS && status != NV_ENC_ERR_NEED_MORE_INPUT) {
		cuda_unmap_recon_surface(enc, recon);
		nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index);
		nvenc_iterative_state_slot_release(enc->iterative_state_slots, enc->iterative_state_buffer_count,
						   state_slot);
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncEncodePicture(iterative candidate)");
		return false;
	}

	frame->candidate_state_idx[candidate_index] = state_slot;
	frame->candidate_recon_index[candidate_index] = output_index;
	frame->candidate_qp_delta[candidate_index] = qp_delta;
	frame->candidate_submitted++;

	enc->buffers_queued++;
	if (++enc->next_bitstream == enc->buf_count)
		enc->next_bitstream = 0;
	enc->encode_started = true;
	enc->eos_sent = false;

	if (!nvenc_iterative_mark_deferred_submission(status == NV_ENC_ERR_NEED_MORE_INPUT,
						      &frame->deferred, &enc->iterative_deferred_count)) {
		error("Iterative frame %u entered an invalid deferred-candidate state.", frame->frame_idx);
		return false;
	}
	if (status == NV_ENC_SUCCESS)
		enc->iterative_ready_outputs += nvenc_iterative_outputs_ready_after_encode(true);

	*submitted = true;
	return true;
}

static bool nvenc_iterative_restore_frame(struct nvenc_data *enc, struct nvenc_iterative_frame *frame)
{
	if (!enc || !frame || frame->state_restored || !frame->candidate_submitted ||
	    frame->candidate_completed != frame->candidate_submitted)
		return false;

	/*
	 * A rate-control SKIPPED result has no packet and no selectable quality
	 * measurement. If every candidate was skipped, restore the final candidate
	 * state and emit no packet rather than treating an empty output as a valid
	 * zero-byte quality winner.
	 */
	const bool have_selected_packet = frame->best_measurement.valid && frame->best_packet.data &&
					  frame->best_packet.size;
	const uint32_t selected_state_idx = have_selected_packet
						? frame->best_measurement.state_buffer_idx
						: frame->candidate_state_idx[frame->candidate_submitted - 1];

	NV_ENC_RESTORE_ENCODER_STATE_PARAMS restore = {NV_ENC_RESTORE_ENCODER_STATE_PARAMS_VER};
	restore.bufferIdx = selected_state_idx;
	restore.state = NV_ENC_STATE_RESTORE_FULL;

	NVENCSTATUS status = nv.nvEncRestoreEncoderState(enc->session, &restore);
	uint32_t restore_outputs_supplied = 0;
	const uint32_t max_restore_outputs = nvenc_iterative_max_restore_outputs(enc->buf_count);
	while (status == NV_ENC_ERR_NEED_MORE_OUTPUT) {
#ifdef NVENC_13_1_OR_LATER
		if (restore_outputs_supplied >= max_restore_outputs ||
		    !nvenc_iterative_ring_can_claim((uint32_t)enc->buffers_queued, enc->buf_count)) {
			error("NVENC requested an AV1 overlay output buffer but the bitstream ring is full.");
			return false;
		}
		restore_outputs_supplied++;

		const size_t output_index = enc->next_bitstream;
		if (!nvenc_iterative_ring_claim(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index)) {
			error("NVENC requested an AV1 overlay output buffer but the slot is already owned.");
			return false;
		}
		restore.outputBitstream = enc->bitstreams.array[output_index].ptr;
		status = nv.nvEncRestoreEncoderState(enc->session, &restore);
		if (status != NV_ENC_SUCCESS && status != NV_ENC_ERR_NEED_MORE_OUTPUT) {
			nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index);
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncRestoreEncoderState(AV1 additional output)");
			return false;
		}

		/* A restore-supplied bitstream joins the same submission-order ring. */
		enc->buffers_queued++;
		if (++enc->next_bitstream == enc->buf_count)
			enc->next_bitstream = 0;
		restore.outputBitstream = NULL;
#else
		error("NVENC restore requested an AV1 overlay output buffer, but SDK 13.1 support is unavailable.");
		return false;
#endif
	}

	if (status != NV_ENC_SUCCESS) {
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncRestoreEncoderState");
		return false;
	}

	if (!nvenc_iterative_release_candidate_states(enc, frame))
		return false;

	if (!nvenc_iterative_release_frame(enc, frame, true))
		return false;

	frame->state_restored = true;
	frame->overlay_pending = frame->needs_overlay;

	/*
	 * Every encoded frame fragment is emitted in NVENC decode order. AV1's
	 * non-displayable reference precedes the deferred B-frame outputs; its
	 * OVERLAY is emitted later, after those B frames. They must remain
	 * separate packets rather than being concatenated around intervening
	 * decode-order output.
	 */
	int64_t dts = 0;
	const uint64_t duration = frame->duration ? frame->duration : 1;
	if (!enc->iterative_has_last_dts ||
	    !nvenc_iterative_next_decode_dts(enc->iterative_last_dts, duration, &dts)) {
		error("Cannot assign decode timestamp for iterative frame %u.", frame->frame_idx);
		return false;
	}

	/* A skipped frame still occupies its position in decode order. */
	enc->iterative_last_dts = dts;
	enc->iterative_has_last_dts = true;
	if (have_selected_packet) {
		frame->best_packet.dts = dts;
		nvenc_iterative_queue_packet(enc, &frame->best_packet);
	}
	if (!frame->needs_overlay && !nvenc_iterative_remove_frame(enc, frame))
		return false;

	/* PTD releases one previously deferred frame per state restore. If no
	 * deferred frame remains, an AV1 overlay may be the next output instead. */
	enc->iterative_ready_outputs += nvenc_iterative_outputs_ready_after_restore(
		enc->iterative_deferred_count != 0, nvenc_iterative_has_overlay_pending(enc));

	return true;
}

static bool nvenc_iterative_drain_ready_outputs(struct nvenc_data *enc)
{
	if (!nvenc_iterative_apply_completed_measurements(enc))
		return false;

	while (enc->iterative_ready_outputs) {
		if (enc->buffers_queued <= 0 || enc->cur_bitstream >= enc->bitstreams.num) {
			error("Iterative NVENC output accounting is inconsistent (ready=%u, queued=%d).",
			      enc->iterative_ready_outputs, enc->buffers_queued);
			return false;
		}

		const size_t output_index = enc->cur_bitstream;
		struct nv_bitstream *bitstream = &enc->bitstreams.array[output_index];

		NV_ENC_LOCK_BITSTREAM lock = {NV_ENC_LOCK_BITSTREAM_VER};
		lock.outputBitstream = bitstream->ptr;
		/* Active encode callbacks must never wait for output. During the
		 * synchronous stop/flush path, however, draining the accepted stream
		 * is mandatory and no new capture work is being submitted. */
		lock.doNotWait = !enc->iterative_flushing;
		NVENCSTATUS lock_status = nv.nvEncLockBitstream(enc->session, &lock);
		if (lock_status == NV_ENC_ERR_LOCK_BUSY)
			return true;
		if (NV_FAILED(lock_status)) {
			nv_failed(enc->encoder, lock_status, __FUNCTION__, "nvEncLockBitstream(iterative)");
			return false;
		}

		struct nvenc_packet output = {0};
		if (lock.bitstreamSizeInBytes) {
			output.data = bmemdup(lock.bitstreamBufferPtr, lock.bitstreamSizeInBytes);
			if (!output.data) {
				NVENCSTATUS unlock_status = nv.nvEncUnlockBitstream(enc->session, bitstream->ptr);
				if (NV_FAILED(unlock_status))
					nv_failed(enc->encoder, unlock_status, __FUNCTION__,
						  "nvEncUnlockBitstream(iterative allocation failure)");
				error("Failed to copy iterative NVENC bitstream buffer %zu.", output_index);
				return false;
			}
			output.size = lock.bitstreamSizeInBytes;
		}
		output.pts = (int64_t)lock.outputTimeStamp;
		output.keyframe = lock.pictureType == NV_ENC_PIC_TYPE_IDR;
		output.priority = nvenc_iterative_packet_priority(enc, lock.pictureType);

		NVENCSTATUS unlock_status = nv.nvEncUnlockBitstream(enc->session, bitstream->ptr);
		if (NV_FAILED(unlock_status)) {
			bfree(output.data);
			nv_failed(enc->encoder, unlock_status, __FUNCTION__, "nvEncUnlockBitstream(iterative output)");
			return false;
		}

		enc->iterative_ready_outputs--;
		enc->buffers_queued--;
		nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)output_index);
		if (++enc->cur_bitstream == enc->buf_count)
			enc->cur_bitstream = 0;

		struct nvenc_iterative_frame *frame = nvenc_iterative_find_frame(enc, lock.frameIdxDisplay);
		if (!frame) {
			bfree(output.data);
			error("NVENC returned iterative display frame %u without a retained source frame.",
			      lock.frameIdxDisplay);
			return false;
		}

		if (frame->state_restored && frame->overlay_pending) {
			if (lock.outputTimeStamp != (uint64_t)frame->pts || !output.data || !output.size ||
			    !enc->iterative_has_last_dts) {
				bfree(output.data);
				error("NVENC returned invalid AV1 overlay metadata for display frame %u.", frame->frame_idx);
				return false;
			}

			/*
			 * Overlay output follows the deferred B-frame outputs in bitstream
			 * order. Give it the next decode timestamp while retaining the
			 * display timestamp of the frame it makes visible.
			 */
			output.pts = frame->pts;
			if (!enc->iterative_has_last_dts ||
			    !nvenc_iterative_next_decode_dts(enc->iterative_last_dts,
						 frame->duration ? frame->duration : 1, &output.dts)) {
				bfree(output.data);
				error("AV1 overlay DTS overflow for display frame %u.", frame->frame_idx);
				return false;
			}
			/* The OVERLAY is a later decode-order output than the hidden
			 * reference and any intervening B frames; emit it separately. */
			enc->iterative_last_dts = output.dts;
			nvenc_iterative_queue_packet(enc, &output);
			frame->overlay_pending = false;
			if (!nvenc_iterative_remove_frame(enc, frame))
				return false;
			continue;
		}

		if (frame->seed) {
			const bool skipped_seed = lock.pictureType == NV_ENC_PIC_TYPE_SKIPPED &&
						  (!output.data || !output.size);
			if (lock.outputTimeStamp != (uint64_t)frame->pts ||
			    ((!output.data || !output.size) && !skipped_seed)) {
				bfree(output.data);
				error("NVENC returned invalid iterative seed output for display frame %u.", frame->frame_idx);
				return false;
			}
			if (!nvenc_iterative_resolve_deferred_submission(&frame->deferred,
									 &enc->iterative_deferred_count)) {
				bfree(output.data);
				error("Iterative seed deferred-output accounting underflow for frame %u.", frame->frame_idx);
				return false;
			}

			int64_t seed_dts = 0;
			if (!nvenc_iterative_initial_decode_dts(frame->pts, enc->codec == CODEC_AV1,
								(uint32_t)enc->props.bf,
								frame->duration ? frame->duration : 1,
								&seed_dts)) {
				bfree(output.data);
				error("Cannot calculate initial decode timestamp for iterative seed frame %u.",
				      frame->frame_idx);
				return false;
			}
			enc->iterative_last_dts = seed_dts;
			enc->iterative_has_last_dts = true;
			if (output.data && output.size) {
				output.dts = seed_dts;
				nvenc_iterative_queue_packet(enc, &output);
			}
			if (!nvenc_iterative_remove_frame(enc, frame))
				return false;
			continue;
		}

		if (frame->state_restored ||
		    frame->candidate_completed + frame->candidate_processing >= frame->candidate_submitted ||
		    !frame->source_luma) {
			bfree(output.data);
			error("NVENC returned an unexpected candidate output for display frame %u.", frame->frame_idx);
			return false;
		}

		const bool skipped_output = lock.pictureType == NV_ENC_PIC_TYPE_SKIPPED &&
					     (!output.data || !output.size);
		if (lock.outputTimeStamp != (uint64_t)frame->pts ||
		    ((!output.data || !output.size) && !skipped_output)) {
			bfree(output.data);
			error("NVENC returned invalid iterative output metadata for display frame %u.", frame->frame_idx);
			return false;
		}

		const uint32_t candidate_index = frame->candidate_completed + frame->candidate_processing;
		if (enc->codec == CODEC_AV1 && !skipped_output) {
			/* SDK: non-displayable when this frame was submitted with
			 * DISABLE_ENC_STATE_ADVANCE and an earlier frame was deferred.
			 * Use the shared helper so production and tests share the decision. */
			for (size_t i = 0; i < enc->iterative_frames.num; i++) {
				const struct nvenc_iterative_frame *older = enc->iterative_frames.array[i];
				if (older && older != frame &&
				    nvenc_iterative_is_av1_non_displayable(frame->frame_idx, older->frame_idx,
									   older->deferred)) {
					frame->needs_overlay = true;
					break;
				}
			}
		}
		if (!nvenc_iterative_resolve_deferred_submission(&frame->deferred, &enc->iterative_deferred_count)) {
			bfree(output.data);
			error("Iterative deferred-candidate accounting underflow for frame %u candidate %u.",
			      frame->frame_idx, candidate_index);
			return false;
		}

		size_t recon_index = SIZE_MAX;
		if (!nvenc_iterative_recon_index(enc->codec == CODEC_AV1, frame->candidate_recon_index,
					       frame->candidate_submitted, candidate_index, output_index, &recon_index) ||
		    recon_index >= enc->recon_surfaces.num) {
			bfree(output.data);
			error("Iterative display frame %u candidate %u references an invalid reconstruction surface.",
			      frame->frame_idx, candidate_index);
			return false;
		}

		if (!nvenc_iterative_queue_measurement(enc, frame, &output, candidate_index, recon_index,
						       skipped_output)) {
			bfree(output.data);
			error("Failed to queue iterative reconstruction measurement for frame %u candidate %u.",
			      frame->frame_idx, candidate_index);
			return false;
		}
	}

	return true;
}

static bool nvenc_iterative_submit_pending_candidates(struct nvenc_data *enc)
{
	for (size_t i = 0; i < enc->iterative_frames.num; i++) {
		struct nvenc_iterative_frame *frame = enc->iterative_frames.array[i];
		if (!frame || frame->seed || !frame->encode_submitted || frame->state_restored ||
		    !frame->candidate_submitted ||
		    frame->candidate_completed + frame->candidate_processing != frame->candidate_submitted ||
		    frame->candidate_submitted >= enc->iterative_max_iterations)
			continue;

		bool submitted = false;
		if (!nvenc_iterative_submit_candidate(enc, frame, &submitted))
			return false;
		if (!submitted)
			return true;
	}

	return true;
}

static bool nvenc_iterative_worker_progress(struct nvenc_data *enc)
{
	if (!enc || !enc->iterative_enabled || enc->iterative_flushing)
		return false;

	if (!nvenc_iterative_apply_completed_measurements(enc))
		return false;
	if (enc->iterative_ready_outputs && !nvenc_iterative_drain_ready_outputs(enc))
		return false;
	if (!nvenc_iterative_submit_pending_candidates(enc))
		return false;
	if (enc->iterative_ready_outputs && !nvenc_iterative_drain_ready_outputs(enc))
		return false;

	return true;
}

static bool nvenc_iterative_process_ready_inputs(struct nvenc_data *enc, struct encoder_packet *packet,
						 bool *received_packet)
{
	*received_packet = false;

	while (enc->iterative_lookahead_ready_count) {
		struct nvenc_iterative_frame *frame = nvenc_iterative_find_unsubmitted(enc);
		if (!frame) {
			error("NVENC lookahead reported a ready frame without a retained input.");
			return false;
		}

		if (frame->seed) {
			/* SDK table: the first picture is submitted without
			 * DISABLE_ENC_STATE_ADVANCE (F1=0). It establishes
			 * the initial state; subsequent pictures use the
			 * candidate path. The seed still claims its ring slot
			 * so ownership matches later candidates. */
			frame->frame_idx = enc->iterative_frame_idx;
			struct nv_cuda_surface *surface = &enc->surfaces.array[frame->input_surface_idx];
			struct nv_bitstream *bitstream = &enc->bitstreams.array[enc->next_bitstream];
			if (!nvenc_get_sequence_header(enc))
				return false;
			bool submitted = false;
			if (!nvenc_encode_base(enc, bitstream, surface->mapped_res, frame->pts, frame,
					       frame->input_surface_idx, packet, received_packet, &submitted, true, NULL))
				return false;
			if (!submitted)
				return true;
			frame->encode_submitted = true;
			enc->iterative_lookahead_ready_count--;
			if (enc->iterative_ready_outputs && !nvenc_iterative_drain_ready_outputs(enc))
				return false;
			if (enc->iterative_flushing && enc->packets.num) {
				nvenc_take_packet(enc, packet, received_packet);
				return true;
			}
			continue;
		}

		if (!frame->frame_idx_assigned) {
			if (!nvenc_iterative_take_frame_index(&enc->iterative_frame_idx, &frame->frame_idx)) {
				error("NVENC iterative frame index exhausted; refusing to wrap the monotonic frame index.");
				return false;
			}
			frame->frame_idx_assigned = true;
		}

		bool submitted = false;
		if (!nvenc_iterative_submit_candidate(enc, frame, &submitted))
			return false;
		if (!submitted)
			return true;

		frame->encode_submitted = true;
		enc->iterative_lookahead_ready_count--;
		if (enc->iterative_ready_outputs && !nvenc_iterative_drain_ready_outputs(enc))
			return false;
		if (enc->iterative_flushing && enc->packets.num) {
			nvenc_take_packet(enc, packet, received_packet);
			return true;
		}
	}

	return true;
}

static bool nvenc_iterative_surfaces_released(const struct nvenc_data *enc)
{
	for (size_t i = 0; i < enc->surfaces.num; i++) {
		const struct nv_cuda_surface *surface = &enc->surfaces.array[i];
		if (surface->mapped_res || surface->iterative_busy)
			return false;
	}

	for (size_t i = 0; i < enc->recon_surfaces.num; i++) {
		if (enc->recon_surfaces.array[i].mapped_res || enc->recon_surfaces.array[i].readback_pending)
			return false;
	}

	return true;
}

static bool nvenc_iterative_flush_frames(struct nvenc_data *enc, struct encoder_packet *packet,
					 bool *received_packet)
{
	/* Input has been disconnected by libobs before flush. First let the
	 * submission worker finish every frame already accepted by the bounded
	 * queue, then close that queue atomically so no producer can race the
	 * transfer of iterative-state ownership to this synchronous drain path. */
	pthread_mutex_lock(&enc->output_mutex);
	while ((enc->submit_queue.num || enc->submit_processing) && !enc->output_failed)
		pthread_cond_wait(&enc->output_cond, &enc->output_mutex);
	if (enc->output_failed) {
		pthread_mutex_unlock(&enc->output_mutex);
		return false;
	}
	enc->iterative_flushing = true;
	enc->iterative_progress_requested = false;
	pthread_cond_broadcast(&enc->submit_cond);
	pthread_cond_broadcast(&enc->output_cond);
	pthread_mutex_unlock(&enc->output_mutex);

	/* Flush is synchronous in libobs. Finish queued quality measurements
	 * before entering the final drain so no worker retains frame resources. */
	if (!nvenc_iterative_wait_for_measurements(enc))
		return false;

restart_flush:
	*received_packet = false;

	if (enc->packets.num) {
		nvenc_take_packet(enc, packet, received_packet);
		return true;
	}

	if (enc->iterative_external_lookahead && enc->iterative_lookahead_started &&
	    !enc->iterative_lookahead_eos_sent) {
#ifdef NVENC_12_1_OR_LATER
		NV_ENC_LOOKAHEAD_PIC_PARAMS lookahead = {NV_ENC_LOOKAHEAD_PIC_PARAMS_VER};
		lookahead.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
		NVENCSTATUS status = nv.nvEncLookaheadPicture(enc->session, &lookahead);
		if (!nvenc_iterative_lookahead_eos_status_supported(status, NV_ENC_SUCCESS,
							    NV_ENC_ERR_NEED_MORE_INPUT)) {
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncLookaheadPicture(EOS)");
			return false;
		}
		enc->iterative_lookahead_eos_sent = true;
		uint32_t ready_frames = 0;
		for (size_t i = 0; i < enc->iterative_frames.num; i++) {
			struct nvenc_iterative_frame *frame = enc->iterative_frames.array[i];
			if (frame && !frame->encode_submitted && !frame->state_restored)
				ready_frames++;
		}
		/* EOS drains the lookahead queue. Replace (do not add to) the
		 * pre-EOS ready count so repeated flush callbacks cannot double count. */
		enc->iterative_lookahead_ready_count =
			nvenc_iterative_ready_frames_after_lookahead_eos(ready_frames);
#else
		NV_FAIL("External lookahead requires NVENC SDK 12.1 or later.");
		return false;
#endif
	}

	if (enc->iterative_lookahead_ready_count) {
		if (!nvenc_iterative_process_ready_inputs(enc, packet, received_packet))
			return false;
		if (*received_packet)
			return true;
	}

	/* A candidate deferred by ring pressure or ENCODER_BUSY while frames
	 * were arriving must still be submitted before the EOS drain begins. */
	if (!nvenc_iterative_submit_pending_candidates(enc))
		return false;

	if (nvenc_iterative_eos_should_submit(enc->eos_sent, enc->encode_started,
					       nvenc_iterative_find_unsubmitted(enc) != NULL)) {
		NV_ENC_PIC_PARAMS params = {NV_ENC_PIC_PARAMS_VER};
		params.encodePicFlags = NV_ENC_PIC_FLAG_EOS;

		/*
		 * SDK 13.1 §5.1 explicitly permits multiple EOS notifications in one
		 * session. Each retry is bounded by the bitstream/input ring size.
		 * After PTD state restoration submits a deferred source frame,
		 * candidate submission clears eos_sent and this drain notification
		 * is issued again for that newly submitted work.
		 */
		NVENCSTATUS status = NV_ENC_ERR_NEED_MORE_INPUT;
		uint32_t eos_attempts = 0;
		const uint32_t max_eos_attempts = enc->buf_count ? enc->buf_count : 1;
		do {
			status = nvenc_encode_picture_retry(enc, &params);
			eos_attempts++;
		} while (nvenc_eos_should_retry(status, NV_ENC_ERR_NEED_MORE_INPUT, eos_attempts,
							  max_eos_attempts));

		if (status == NV_ENC_ERR_NEED_MORE_INPUT) {
			error("NVENC still requires output progress after %u iterative EOS notifications.", eos_attempts);
			return false;
		}
		if (!nvenc_iterative_encode_eos_succeeded(status, NV_ENC_SUCCESS)) {
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncEncodePicture(iterative EOS)");
			return false;
		}

		enc->eos_sent = true;
		const bool overlay_pending = nvenc_iterative_has_overlay_pending(enc);
		enc->iterative_ready_outputs +=
			nvenc_iterative_outputs_ready_after_eos(enc->iterative_deferred_count, overlay_pending);
	}

	if (enc->iterative_ready_outputs && !nvenc_iterative_drain_ready_outputs(enc))
		return false;

	/* All reconstruction and quality analysis stays on the measurement worker,
	 * including stop-time outputs. Waiting here is required by libobs's
	 * synchronous flush contract, but does not execute CUDA copies/PSNR inline. */
	if (!nvenc_iterative_wait_for_measurements(enc))
		return false;

	if (enc->packets.num) {
		nvenc_take_packet(enc, packet, received_packet);
		return true;
	}

	/* Applying a result can submit another candidate and reopen the EOS drain. */
	if (enc->iterative_ready_outputs || enc->iterative_lookahead_ready_count ||
	    (enc->encode_started && !enc->eos_sent))
		goto restart_flush;

	/* Deliver all already-ready output before reporting a terminal EOS failure. */
	if (enc->eos_sent &&
	    (!nvenc_iterative_flush_is_drained((uint32_t)enc->buffers_queued, enc->iterative_ready_outputs,
					       enc->iterative_deferred_count, enc->iterative_lookahead_ready_count,
					       enc->iterative_frames.num, enc->packets.num, enc->iterative_state_slots,
					       enc->iterative_state_buffer_count, enc->iterative_ring_in_use,
					       enc->buf_count, nvenc_iterative_has_overlay_pending(enc)) ||
	     !nvenc_iterative_surfaces_released(enc))) {
		error("NVENC iterative EOS was submitted but the encoder still owns queued output, retained frames, mapped surfaces, ring slots, overlays or state slots.");
		return false;
	}

	return true;
}

bool nvenc_encode_iterative(struct nvenc_data *enc, struct encoder_frame *frame, struct nv_cuda_surface *surface,
			    struct encoder_packet *packet, bool *received_packet)
{
	if (!enc || !frame || !surface || !surface->mapped_res || !packet || !received_packet) {
		if (enc && surface)
			nvenc_unmap_iterative_input(enc, surface, "NVENC iterative invalid input");
		return false;
	}

	enc->packet_timebase_num = packet->timebase_num;
	*received_packet = false;

	uint64_t frame_duration = 0;
	if (!nvenc_frame_duration_ticks(packet->timebase_num,
					obs_encoder_get_frame_rate_divisor(enc->encoder), &frame_duration)) {
		error("Invalid NVENC iterative frame duration or OBS frame-rate divisor.");
		nvenc_unmap_iterative_input(enc, surface, "NVENC iterative invalid frame duration");
		return false;
	}

	const size_t bytes_per_sample = enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT
						? sizeof(uint16_t)
						: sizeof(uint8_t);
	if (!frame->data[0] || !frame->linesize[0] || !enc->cx || !enc->cy ||
	    (size_t)enc->cx > SIZE_MAX / bytes_per_sample) {
		error("Invalid iterative source luma plane.");
		nvenc_unmap_iterative_input(enc, surface, "NVENC iterative invalid luma plane");
		return false;
	}

	const size_t row_bytes = (size_t)enc->cx * bytes_per_sample;
	if (row_bytes > UINT32_MAX || (size_t)frame->linesize[0] < row_bytes ||
	    (size_t)enc->cy > SIZE_MAX / row_bytes ||
	    (size_t)enc->cy > SIZE_MAX / (size_t)frame->linesize[0]) {
		error("Iterative source luma pitch or dimensions are invalid.");
		nvenc_unmap_iterative_input(enc, surface, "NVENC iterative invalid source pitch");
		return false;
	}

	const ptrdiff_t surface_offset = surface - enc->surfaces.array;
	if (surface_offset < 0 || (size_t)surface_offset >= enc->surfaces.num) {
		error("Iterative input surface is not owned by this encoder.");
		nvenc_unmap_iterative_input(enc, surface, "NVENC iterative foreign input surface");
		return false;
	}

	/* Apply bitrate changes before this frame enters external lookahead. */
	if (!nvenc_iterative_apply_pending_reconfigure(enc)) {
		nvenc_unmap_iterative_input(enc, surface, "NVENC iterative reconfigure failure");
		return false;
	}

	/* Retry a previously deferred candidate once, then poll output without
	 * blocking the shared OBS GPU encoder worker. */
	if (!nvenc_iterative_submit_pending_candidates(enc)) {
		nvenc_unmap_iterative_input(enc, surface, "NVENC iterative pending-candidate failure");
		return false;
	}
	if (enc->iterative_ready_outputs && !nvenc_iterative_drain_ready_outputs(enc)) {
		nvenc_unmap_iterative_input(enc, surface, "NVENC iterative ready-output drain failure");
		return false;
	}

	struct nvenc_iterative_frame *queued = bzalloc(sizeof(*queued));
	if (!queued) {
		nvenc_unmap_iterative_input(enc, surface, "NVENC iterative frame allocation failure");
		return false;
	}

	queued->input_surface_idx = (size_t)surface_offset;
	queued->pts = frame->pts;
	queued->duration = frame_duration;
	queued->source_luma_pitch = (uint32_t)row_bytes;
	queued->seed = !enc->encode_started && enc->iterative_frames.num == 0 &&
		       enc->iterative_frame_idx == 0;
	if (!queued->seed) {
		queued->source_luma = bmalloc(row_bytes * (size_t)enc->cy);
		if (!queued->source_luma) {
			bfree(queued);
			nvenc_unmap_iterative_input(enc, surface, "NVENC iterative source-luma allocation failure");
			return false;
		}

		for (uint32_t y = 0; y < enc->cy; y++) {
			memcpy(queued->source_luma + (size_t)y * row_bytes,
			       frame->data[0] + (size_t)y * frame->linesize[0], row_bytes);
		}
	}

	da_push_back(enc->iterative_frames, &queued);

	if (enc->iterative_external_lookahead) {
#ifdef NVENC_12_1_OR_LATER
		NV_ENC_LOOKAHEAD_PIC_PARAMS lookahead = {NV_ENC_LOOKAHEAD_PIC_PARAMS_VER};
		lookahead.inputBuffer = surface->mapped_res;
		lookahead.bufferFmt = enc->surface_format;
		lookahead.encodePicFlags = queued->seed
						   ? 0
						   : NV_ENC_PIC_FLAG_DISABLE_ENC_STATE_ADVANCE |
							     NV_ENC_PIC_FLAG_OUTPUT_RECON_FRAME;

		NVENCSTATUS status = nv.nvEncLookaheadPicture(enc->session, &lookahead);
		if (status != NV_ENC_SUCCESS && status != NV_ENC_ERR_NEED_MORE_INPUT) {
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncLookaheadPicture");
			nvenc_iterative_remove_frame(enc, queued);
			return false;
		}

		enc->iterative_lookahead_started = true;
		if (status == NV_ENC_SUCCESS)
			enc->iterative_lookahead_ready_count++;
#else
		error("External lookahead requires NVENC SDK 12.1 or later.");
		nvenc_iterative_remove_frame(enc, queued);
		return false;
#endif
	} else {
		enc->iterative_lookahead_ready_count++;
	}

	if (!nvenc_iterative_process_ready_inputs(enc, packet, received_packet))
		return false;
	if (*received_packet)
		return true;

	if (enc->iterative_flushing && enc->packets.num)
		nvenc_take_packet(enc, packet, received_packet);

	return true;
}


bool nvenc_encode_base(struct nvenc_data *enc, struct nv_bitstream *bs, void *pic, int64_t pts,
		       struct nvenc_iterative_frame *iterative_seed, size_t input_surface_index,
		       struct encoder_packet *packet, bool *received_packet, bool *submitted, bool take_packet,
		       struct nvenc_frame_telemetry *telemetry)
{
	if (submitted)
		*submitted = false;
	const uint64_t encode_base_start_ns = os_gettime_ns();
	bool encode_base_pre_api_cycles_valid = false;
#ifdef _WIN32
	uint64_t encode_base_pre_api_cycles_start = 0;
	ULONG64 encode_base_cycles = 0;
	if (QueryThreadCycleTime(GetCurrentThread(), &encode_base_cycles)) {
		encode_base_pre_api_cycles_start = (uint64_t)encode_base_cycles;
		encode_base_pre_api_cycles_valid = true;
	}
#endif
	const bool external_input = bs && bs->external_texture_index != SIZE_MAX;
	if (!enc || !bs || !pic || !packet || !received_packet ||
	    (input_surface_index >= enc->input_surface_count && !(external_input && input_surface_index == SIZE_MAX)) ||
	    (external_input && (enc->iterative_enabled || input_surface_index != SIZE_MAX)) ||
	    (enc->iterative_enabled && (!iterative_seed || !iterative_seed->seed)) ||
	    (!enc->iterative_enabled && iterative_seed))
		return false;

	enc->packet_timebase_num = packet->timebase_num;
	*received_packet = false;

	uint64_t frame_duration = 0;
	if (!nvenc_frame_duration_ticks(packet->timebase_num,
					obs_encoder_get_frame_rate_divisor(enc->encoder), &frame_duration)) {
		error("Invalid NVENC frame duration or OBS frame-rate divisor.");
		return false;
	}

	int64_t initial_dts = pts;
	if (!enc->iterative_enabled &&
	    !nvenc_iterative_initial_decode_dts(pts, enc->codec == CODEC_AV1, (uint32_t)enc->props.bf,
						frame_duration, &initial_dts)) {
		error("NVENC initial decode timestamp overflows for the configured frame-rate divisor.");
		return false;
	}

	NV_ENC_PIC_PARAMS params = {0};
	params.version = NV_ENC_PIC_PARAMS_VER;
	params.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
	params.inputBuffer = pic;
	params.inputTimeStamp = (uint64_t)pts;
	/* NVENC carries input duration with its input timestamp. Keep both in the
	 * same OBS source-tick units for normal and iterative encoding. */
	params.inputDuration = frame_duration;
	params.inputWidth = enc->cx;
	params.inputHeight = enc->cy;
	params.inputPitch = nvenc_input_pitch(enc);
	params.outputBitstream = bs->ptr;
#ifdef _WIN32
	if (enc->async_enabled) {
		if (!bs->completion_event)
			return false;
		params.completionEvent = bs->completion_event;
	}
#endif
	params.frameIdx = enc->iterative_enabled ? enc->iterative_frame_idx : (uint32_t)pts;

	if (enc->non_texture) {
		params.bufferFmt = enc->surface_format;
	} else {
		params.bufferFmt = obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010)
					   ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT
					   : NV_ENC_BUFFER_FORMAT_NV12;
	}

#ifdef NVENC_13_0_OR_LATER
	if (enc->cll) {
		if (enc->codec == CODEC_AV1)
			params.codecPicParams.av1PicParams.pMaxCll = enc->cll;
		else if (enc->codec == CODEC_HEVC)
			params.codecPicParams.hevcPicParams.pMaxCll = enc->cll;
	}
	if (enc->mdi) {
		if (enc->codec == CODEC_AV1)
			params.codecPicParams.av1PicParams.pMasteringDisplay = enc->mdi;
		else if (enc->codec == CODEC_HEVC)
			params.codecPicParams.hevcPicParams.pMasteringDisplay = enc->mdi;
	}
#endif

	/* Add ROI map if enabled. */
	if (obs_encoder_has_roi(enc->encoder) && !add_roi(enc, &params)) {
		error("Failed to allocate the NVENC region-of-interest QP map.");
		return false;
	}

	/*
	 * Claim the output ring slot before handing its bitstream buffer to NVENC.
	 * Once nvEncEncodePicture accepts the picture, the SDK owns that buffer
	 * until its output is locked and unlocked.
	 */
	size_t seed_index = SIZE_MAX;
	if (enc->iterative_enabled) {
		if (!iterative_seed || iterative_seed->deferred ||
		    enc->iterative_deferred_count == UINT32_MAX || enc->next_bitstream >= enc->bitstreams.num ||
		    bs != &enc->bitstreams.array[enc->next_bitstream]) {
			error("Iterative seed output-ring state is invalid before submission.");
			return false;
		}

		seed_index = enc->next_bitstream;
		if (!nvenc_iterative_ring_claim(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)seed_index))
			return true;
	}

	/*
	 * NvEncEncodePicture is the non-blocking submission half of NVENC's
	 * asynchronous pipeline. Normal-mode submissions run on the dedicated
	 * submission worker; iterative submissions remain serialized with the
	 * iterative state machine. nvenc_output_thread owns completion waits and
	 * bitstream locks. All input backends share this common entry point.
	 */
	const uint64_t encode_picture_start_ns = os_gettime_ns();
	const uint64_t encode_base_pre_api_ns = encode_picture_start_ns - encode_base_start_ns;
	uint64_t encode_base_pre_api_cycles = 0;
#ifdef _WIN32
	if (encode_base_pre_api_cycles_valid) {
		if (QueryThreadCycleTime(GetCurrentThread(), &encode_base_cycles) &&
		    (uint64_t)encode_base_cycles >= encode_base_pre_api_cycles_start) {
			encode_base_pre_api_cycles = (uint64_t)encode_base_cycles - encode_base_pre_api_cycles_start;
		} else {
			encode_base_pre_api_cycles_valid = false;
		}
	}
#endif
	uint64_t encode_picture_call_cycles = 0;
	bool encode_picture_call_cycles_valid = false;
#ifdef _WIN32
	ULONG64 encode_picture_cycles_start = 0;
	if (QueryThreadCycleTime(GetCurrentThread(), &encode_picture_cycles_start))
		encode_picture_call_cycles_valid = true;
#endif
	NVENCSTATUS err = enc->iterative_enabled && enc->iterative_flushing
				 ? nvenc_encode_picture_retry(enc, &params)
				 : nvenc_encode_picture_once(enc, &params);
	const uint64_t encode_picture_end_ns = os_gettime_ns();
	const uint64_t encode_picture_call_ns = encode_picture_end_ns - encode_picture_start_ns;
#ifdef _WIN32
	if (encode_picture_call_cycles_valid) {
		ULONG64 encode_picture_cycles_end = 0;
		if (QueryThreadCycleTime(GetCurrentThread(), &encode_picture_cycles_end) &&
		    encode_picture_cycles_end >= encode_picture_cycles_start)
			encode_picture_call_cycles = (uint64_t)(encode_picture_cycles_end - encode_picture_cycles_start);
		else
			encode_picture_call_cycles_valid = false;
	}
#endif

	if (err == NV_ENC_ERR_ENCODER_BUSY)
		nvenc_stat_increment(enc, &enc->pipeline_stats.submissions_busy);

	if (err == NV_ENC_ERR_ENCODER_BUSY && enc->iterative_enabled) {
		if (!nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count,
						  (uint32_t)seed_index)) {
			error("Iterative seed could not release its output ring slot after deferred submission.");
			return false;
		}
		return true;
	}

	if (err == NV_ENC_ERR_ENCODER_BUSY && !enc->iterative_enabled) {
		/* The submission worker keeps this staged frame queued. NVENC did
		 * not accept the picture, so release only a private input map and let
		 * the worker retry after output progress. A shared external input stays
		 * mapped and keyed-locked until a later submission/completion boundary. */
		if (!external_input && !nvenc_unmap_input_surface(enc, input_surface_index))
			return false;
		nvenc_mark_sync_outputs_ready(enc);
		return true;
	}

	if (err != NV_ENC_SUCCESS && err != NV_ENC_ERR_NEED_MORE_INPUT) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.submission_errors);
		if (enc->iterative_enabled)
			nvenc_iterative_ring_release(enc->iterative_ring_in_use, enc->buf_count, (uint32_t)seed_index);
		nv_failed(enc->encoder, err, __FUNCTION__, "nvEncEncodePicture");
		return false;
	}

	/* Track only frames accepted by NVENC; input setup can fail before this point. */
	enc->encode_started = true;
	if (submitted)
		*submitted = true;
	if (enc->iterative_enabled) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.submissions_accepted);
		if (err == NV_ENC_ERR_NEED_MORE_INPUT)
			nvenc_stat_increment(enc, &enc->pipeline_stats.submissions_need_more_input);
		enc->buffers_queued++;
		enc->iterative_frame_idx++;
		if (!nvenc_iterative_mark_deferred_submission(err == NV_ENC_ERR_NEED_MORE_INPUT,
							       &iterative_seed->deferred,
							       &enc->iterative_deferred_count)) {
			/*
			 * The API already accepted the bitstream buffer. Keep its ring
			 * ownership/accounting intact so teardown can drain or destroy
			 * the session without reusing memory still owned by NVENC.
			 */
			error("NVENC iterative seed entered an invalid deferred-output state after submission.");
			return false;
		}
		if (err == NV_ENC_SUCCESS)
			enc->iterative_ready_outputs++;
	} else {
		bs->input_surface_index = input_surface_index;
		const int64_t dts = initial_dts;
		const uint64_t encode_base_post_api_ns = os_gettime_ns() - encode_picture_end_ns;
		const uint64_t output_mutex_lock_start_ns = os_gettime_ns();
		pthread_mutex_lock(&enc->output_mutex);
		const uint64_t output_mutex_lock_wait_ns = os_gettime_ns() - output_mutex_lock_start_ns;
		bs->submitted_ns = os_gettime_ns();
		if (telemetry) {
			bs->telemetry = *telemetry;
			bs->telemetry.valid = true;
			bs->telemetry.pts = pts;
			bs->telemetry.output_slot = (size_t)(bs - enc->bitstreams.array);
			bs->telemetry.input_surface_index = input_surface_index;
			bs->telemetry.external_texture_index = external_input ? bs->external_texture_index : SIZE_MAX;
			bs->telemetry.encode_pre_api_ns = encode_base_pre_api_ns;
			bs->telemetry.encode_pre_api_cycles = encode_base_pre_api_cycles_valid ? encode_base_pre_api_cycles : 0;
			bs->telemetry.encode_api_ns = encode_picture_call_ns;
			bs->telemetry.encode_api_cycles = encode_picture_call_cycles_valid ? encode_picture_call_cycles : 0;
			bs->telemetry.encode_post_api_ns = encode_base_post_api_ns;
			bs->telemetry.output_mutex_wait_ns = output_mutex_lock_wait_ns;
			bs->telemetry.submitted_ns = bs->submitted_ns;
			bs->telemetry.nvenc_status = (int32_t)err;
		}
		enc->pipeline_stats.encode_base_pre_api_ns_total += encode_base_pre_api_ns;
		if (encode_base_pre_api_ns > enc->pipeline_stats.encode_base_pre_api_ns_max)
			enc->pipeline_stats.encode_base_pre_api_ns_max = encode_base_pre_api_ns;
		enc->pipeline_stats.encode_base_pre_api_ns_samples++;
		nvenc_record_latency_histogram(enc->pipeline_stats.encode_base_pre_api_histogram,
					       encode_base_pre_api_ns);
		if (encode_base_pre_api_cycles_valid) {
			enc->pipeline_stats.encode_base_pre_api_cycles_total += encode_base_pre_api_cycles;
			if (encode_base_pre_api_cycles > enc->pipeline_stats.encode_base_pre_api_cycles_max)
				enc->pipeline_stats.encode_base_pre_api_cycles_max = encode_base_pre_api_cycles;
			enc->pipeline_stats.encode_base_pre_api_cycles_samples++;
			if (encode_base_pre_api_ns >= enc->pipeline_stats.encode_base_pre_api_ns_max)
				enc->pipeline_stats.encode_base_pre_api_cycles_at_max_wall = encode_base_pre_api_cycles;
		}
		enc->pipeline_stats.encode_base_post_api_ns_total += encode_base_post_api_ns;
		if (encode_base_post_api_ns > enc->pipeline_stats.encode_base_post_api_ns_max)
			enc->pipeline_stats.encode_base_post_api_ns_max = encode_base_post_api_ns;
		enc->pipeline_stats.encode_base_post_api_ns_samples++;
		enc->pipeline_stats.encode_base_output_mutex_wait_ns_total += output_mutex_lock_wait_ns;
		if (output_mutex_lock_wait_ns > enc->pipeline_stats.encode_base_output_mutex_wait_ns_max)
			enc->pipeline_stats.encode_base_output_mutex_wait_ns_max = output_mutex_lock_wait_ns;
		enc->pipeline_stats.encode_base_output_mutex_wait_ns_samples++;
		enc->pipeline_stats.encode_picture_call_ns_total += encode_picture_call_ns;
		if (encode_picture_call_ns > enc->pipeline_stats.encode_picture_call_ns_max)
			enc->pipeline_stats.encode_picture_call_ns_max = encode_picture_call_ns;
		enc->pipeline_stats.encode_picture_call_samples++;
		nvenc_record_latency_histogram(enc->pipeline_stats.encode_picture_call_histogram,
					       encode_picture_call_ns);
		enc->pipeline_stats.submissions_accepted++;
		if (err == NV_ENC_ERR_NEED_MORE_INPUT)
			enc->pipeline_stats.submissions_need_more_input++;
		deque_push_back(&enc->dts_list, &dts, sizeof(dts));
		enc->buffers_queued++;
		if ((uint64_t)enc->buffers_queued > enc->pipeline_stats.buffers_queued_peak)
			enc->pipeline_stats.buffers_queued_peak = (uint64_t)enc->buffers_queued;
		if (!telemetry) {
			if (enc->async_enabled) {
				enc->output_pending++;
				pthread_cond_signal(&enc->completion_cond);
			} else if (err == NV_ENC_SUCCESS) {
				const uint32_t processing = enc->output_processing ? 1U : 0U;
				enc->output_pending = (uint32_t)enc->buffers_queued - processing;
				if (enc->output_pending)
					pthread_cond_signal(&enc->completion_cond);
			}
		}
		pthread_mutex_unlock(&enc->output_mutex);
	}
	if (++enc->next_bitstream == enc->buf_count)
		enc->next_bitstream = 0;

	if (enc->iterative_enabled)
		return true;

	/* The submission worker never transfers packets to libobs. The callback
	 * polls and returns completed packets after queuing its input request. */
	if (take_packet)
		nvenc_take_packet(enc, packet, received_packet);
	return true;
}

static bool nvenc_stop_texture_encode(void *data)
{
	struct nvenc_data *enc = data;
	if (!enc)
		return false;
#ifdef _WIN32
	if (d3d11_release_input_textures(enc))
		return true;
	enc->texture_cleanup_failed = true;
	if (!nvenc_start_texture_cleanup_retry(enc))
		error("D3D11 input cleanup failed and its retry worker could not be started; retaining backend resources.");
	return false;
#else
	if (enc->non_texture)
		return true;
	if (cuda_opengl_free(enc))
		return true;
	enc->texture_cleanup_failed = true;
	if (!nvenc_start_texture_cleanup_retry(enc))
		error("CUDA/OpenGL input cleanup failed and its retry worker could not be started; retaining backend resources.");
	return false;
#endif
}

static void nvenc_soft_video_info(void *data, struct video_scale_info *info)
{
	struct nvenc_data *enc = data;
	info->format = enc->in_format;
}

static bool nvenc_extra_data(void *data, uint8_t **header, size_t *size)
{
	struct nvenc_data *enc = data;

	if (!enc->header) {
		return false;
	}

	*header = enc->header;
	*size = enc->header_size;
	return true;
}

static bool nvenc_sei_data(void *data, uint8_t **sei, size_t *size)
{
	struct nvenc_data *enc = data;

	if (!enc->sei) {
		return false;
	}

	*sei = enc->sei;
	*size = enc->sei_size;
	return true;
}

struct obs_encoder_info h264_nvenc_info = {
	.id = "obs_nvenc_h264_tex",
	.codec = "h264",
	.type = OBS_ENCODER_VIDEO,
	.caps = OBS_ENCODER_CAP_PASS_TEXTURE | OBS_ENCODER_CAP_DYN_BITRATE | OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE |
		OBS_ENCODER_CAP_ROI,
	.get_name = h264_nvenc_get_name,
	.create = h264_nvenc_create,
	.destroy = nvenc_destroy,
	.flush = nvenc_flush,
	.update = nvenc_update,
#ifdef _WIN32
	.encode_texture3 = d3d11_encode,
	.texture_handle_only = true,
	.async_texture_release = true,
	.drain_texture_encode = nvenc_drain_texture_encode,
#else
	.encode_texture3 = cuda_opengl_encode,
#endif
	.stop_texture_encode = nvenc_stop_texture_encode,
	.get_defaults = h264_nvenc_defaults,
	.get_properties = h264_nvenc_properties,
	.get_extra_data = nvenc_extra_data,
	.get_sei_data = nvenc_sei_data,
};

#ifdef ENABLE_HEVC
struct obs_encoder_info hevc_nvenc_info = {
	.id = "obs_nvenc_hevc_tex",
	.codec = "hevc",
	.type = OBS_ENCODER_VIDEO,
	.caps = OBS_ENCODER_CAP_PASS_TEXTURE | OBS_ENCODER_CAP_DYN_BITRATE | OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE |
		OBS_ENCODER_CAP_ROI,
	.get_name = hevc_nvenc_get_name,
	.create = hevc_nvenc_create,
	.destroy = nvenc_destroy,
	.flush = nvenc_flush,
	.update = nvenc_update,
#ifdef _WIN32
	.encode_texture3 = d3d11_encode,
	.texture_handle_only = true,
	.async_texture_release = true,
	.drain_texture_encode = nvenc_drain_texture_encode,
#else
	.encode_texture3 = cuda_opengl_encode,
#endif
	.stop_texture_encode = nvenc_stop_texture_encode,
	.get_defaults = hevc_nvenc_defaults,
	.get_properties = hevc_nvenc_properties,
	.get_extra_data = nvenc_extra_data,
	.get_sei_data = nvenc_sei_data,
};
#endif

struct obs_encoder_info av1_nvenc_info = {
	.id = "obs_nvenc_av1_tex",
	.codec = "av1",
	.type = OBS_ENCODER_VIDEO,
	.caps = OBS_ENCODER_CAP_PASS_TEXTURE | OBS_ENCODER_CAP_DYN_BITRATE | OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE |
		OBS_ENCODER_CAP_ROI,
	.get_name = av1_nvenc_get_name,
	.create = av1_nvenc_create,
	.destroy = nvenc_destroy,
	.flush = nvenc_flush,
	.update = nvenc_update,
#ifdef _WIN32
	.encode_texture3 = d3d11_encode,
	.texture_handle_only = true,
	.async_texture_release = true,
	.drain_texture_encode = nvenc_drain_texture_encode,
#else
	.encode_texture3 = cuda_opengl_encode,
#endif
	.stop_texture_encode = nvenc_stop_texture_encode,
	.get_defaults = av1_nvenc_defaults,
	.get_properties = av1_nvenc_properties,
	.get_extra_data = nvenc_extra_data,
};

struct obs_encoder_info h264_nvenc_soft_info = {
	.id = "obs_nvenc_h264_soft",
	.codec = "h264",
	.type = OBS_ENCODER_VIDEO,
	.caps = OBS_ENCODER_CAP_DYN_BITRATE | OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE | OBS_ENCODER_CAP_ROI |
		OBS_ENCODER_CAP_INTERNAL,
	.get_name = h264_nvenc_soft_get_name,
	.create = h264_nvenc_soft_create,
	.destroy = nvenc_destroy,
	.flush = nvenc_flush,
	.update = nvenc_update,
	.encode = cuda_encode,
	.get_defaults = h264_nvenc_defaults,
	.get_properties = h264_nvenc_properties,
	.get_extra_data = nvenc_extra_data,
	.get_sei_data = nvenc_sei_data,
	.get_video_info = nvenc_soft_video_info,
};

#ifdef ENABLE_HEVC
struct obs_encoder_info hevc_nvenc_soft_info = {
	.id = "obs_nvenc_hevc_soft",
	.codec = "hevc",
	.type = OBS_ENCODER_VIDEO,
	.caps = OBS_ENCODER_CAP_DYN_BITRATE | OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE | OBS_ENCODER_CAP_ROI |
		OBS_ENCODER_CAP_INTERNAL,
	.get_name = hevc_nvenc_soft_get_name,
	.create = hevc_nvenc_soft_create,
	.destroy = nvenc_destroy,
	.flush = nvenc_flush,
	.update = nvenc_update,
	.encode = cuda_encode,
	.get_defaults = hevc_nvenc_defaults,
	.get_properties = hevc_nvenc_properties,
	.get_extra_data = nvenc_extra_data,
	.get_sei_data = nvenc_sei_data,
	.get_video_info = nvenc_soft_video_info,
};
#endif

struct obs_encoder_info av1_nvenc_soft_info = {
	.id = "obs_nvenc_av1_soft",
	.codec = "av1",
	.type = OBS_ENCODER_VIDEO,
	.caps = OBS_ENCODER_CAP_DYN_BITRATE | OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE | OBS_ENCODER_CAP_ROI |
		OBS_ENCODER_CAP_INTERNAL,
	.get_name = av1_nvenc_soft_get_name,
	.create = av1_nvenc_soft_create,
	.destroy = nvenc_destroy,
	.flush = nvenc_flush,
	.update = nvenc_update,
	.encode = cuda_encode,
	.get_defaults = av1_nvenc_defaults,
	.get_properties = av1_nvenc_properties,
	.get_extra_data = nvenc_extra_data,
	.get_video_info = nvenc_soft_video_info,
};

void register_encoders(void)
{
	obs_register_encoder(&h264_nvenc_info);
	obs_register_encoder(&h264_nvenc_soft_info);
#ifdef ENABLE_HEVC
	obs_register_encoder(&hevc_nvenc_info);
	obs_register_encoder(&hevc_nvenc_soft_info);
#endif
	if (is_codec_supported(CODEC_AV1)) {
		obs_register_encoder(&av1_nvenc_info);
		obs_register_encoder(&av1_nvenc_soft_info);
	}
}
