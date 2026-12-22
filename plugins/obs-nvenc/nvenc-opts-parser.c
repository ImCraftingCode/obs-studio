#include "nvenc-internal.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

/* NVIDIA uses bitfields for a variety of options. As it is not possible to
 * use offsetof() or similar with those we resort to macros here to avoid too
 * much boilerplate. */

static bool parse_integer_value(const char *value, int64_t minimum, int64_t maximum, int64_t *result)
{
	if (!value || !*value)
		return false;

	char *end = NULL;
	errno = 0;
	long long parsed = strtoll(value, &end, 10);
	if (errno || end == value || *end != '\0' || parsed < minimum || parsed > maximum)
		return false;

	*result = (int64_t)parsed;
	return true;
}

#define APPLY_BIT_OPT(opt_name, bits)                                                                               \
	if (strcmp(opt->name, #opt_name) == 0) {                                                                    \
		int64_t parsed;                                                                                     \
		if (!parse_integer_value(opt->value, 0, (INT64_C(1) << (bits)) - 1, &parsed)) {                       \
			blog(LOG_WARNING, "[obs-nvenc] Invalid value for custom option \"%s\": \"%s\".", #opt_name,  \
			     opt->value ? opt->value : "");                                                               \
			return false;                                                                                    \
		}                                                                                                    \
		uint32_t old_val = nv_conf->opt_name;                                                               \
		nv_conf->opt_name = (uint32_t)parsed;                                                               \
		blog(LOG_DEBUG, "[obs-nvenc] Changing parameter: \"%s\": %u -> %u (%d bit(s))", #opt_name, old_val, \
		     nv_conf->opt_name, bits);                                                                      \
		return true;                                                                                        \
	}

#define APPLY_INT_OPT(opt_name, type, format, minimum, maximum)                                                       \
	if (strcmp(opt->name, #opt_name) == 0) {                                                                      \
		int64_t parsed;                                                                                       \
		if (!parse_integer_value(opt->value, minimum, maximum, &parsed)) {                                     \
			blog(LOG_WARNING, "[obs-nvenc] Invalid value for custom option \"%s\": \"%s\".", #opt_name,  \
			     opt->value ? opt->value : "");                                                                 \
			return false;                                                                                      \
		}                                                                                                      \
		type old_val = nv_conf->opt_name;                                                                     \
		nv_conf->opt_name = (type)parsed;                                                                     \
		blog(LOG_DEBUG, "[obs-nvenc] Changing parameter: \"%s\": %" format " -> %" format " (%s)", #opt_name, \
		     old_val, nv_conf->opt_name, #type);                                                              \
		return true;                                                                                          \
	}

static bool parse_qp_component(const char *value, int32_t *result, const char **end_out)
{
	if (!value || !*value)
		return false;

	char *end = NULL;
	errno = 0;
	long long parsed = strtoll(value, &end, 10);
	if (errno || end == value || parsed < INT32_MIN || parsed > INT32_MAX)
		return false;

	*result = (int32_t)parsed;
	*end_out = end;
	return true;
}

static bool parse_qp_opt(const char *name, const char *val, NV_ENC_QP *qp_opt)
{
	int32_t p, b, i;
	const char *end = NULL;

	if (!parse_qp_component(val, &p, &end))
		return false;

	if (*end == '\0') {
		b = i = p;
	} else {
		if (*end != ':' || !parse_qp_component(end + 1, &b, &end) || *end != ':' ||
		    !parse_qp_component(end + 1, &i, &end) || *end != '\0')
			return false;
	}

	blog(LOG_DEBUG, "[obs-nvenc] Applying custom %s = %d / %d / %d (P / B / I)", name, p, b, i);

	/* Values should be treated as int32_t but are passed in as uint32_t
	 * for legacy reasons, see comment in nvEncodeAPI.h */
	qp_opt->qpInterP = (uint32_t)p;
	qp_opt->qpInterB = (uint32_t)b;
	qp_opt->qpIntra = (uint32_t)i;
	return true;
}

#define APPLY_QP_OPT(opt_name)                                           \
	if (strcmp(opt->name, #opt_name) == 0) {                         \
		if (!parse_qp_opt(#opt_name, opt->value, &nv_conf->opt_name)) \
			return false;                                         \
		return true;                                             \
	}

static bool apply_rc_opt(const struct obs_option *opt, NV_ENC_RC_PARAMS *nv_conf)
{
	APPLY_QP_OPT(constQP)
	APPLY_QP_OPT(minQP)
	APPLY_QP_OPT(maxQP)
	APPLY_QP_OPT(initialRCQP)

	APPLY_INT_OPT(averageBitRate, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_INT_OPT(maxBitRate, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_INT_OPT(vbvBufferSize, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_INT_OPT(vbvInitialDelay, uint32_t, PRIu32, 0, UINT32_MAX)

	APPLY_INT_OPT(targetQuality, uint8_t, PRIu8, 0, UINT8_MAX)
	APPLY_INT_OPT(targetQualityLSB, uint8_t, PRIu8, 0, UINT8_MAX)

	APPLY_INT_OPT(cbQPIndexOffset, int8_t, PRIi8, INT8_MIN, INT8_MAX)
	APPLY_INT_OPT(crQPIndexOffset, int8_t, PRIi8, INT8_MIN, INT8_MAX)

	APPLY_BIT_OPT(enableMinQP, 1)
	APPLY_BIT_OPT(enableMaxQP, 1)
	APPLY_BIT_OPT(enableInitialRCQP, 1)
	APPLY_BIT_OPT(disableIadapt, 1)
	APPLY_BIT_OPT(disableBadapt, 1)

	/* Macros above will return true if successfully evaluated.
	 * Otherwise, return false if option unknown/unsupported. */
	return false;
}

static bool parse_level_opt(const char *val, uint32_t *level, bool hevc)
{
	/* Support raw levels (e.g. "42") and one-decimal levels (e.g. "4.2"). */
	int64_t parsed = 0;
	const char *dot = val ? strchr(val, '.') : NULL;

	if (dot) {
		if (dot == val || !dot[1] || strchr(dot + 1, '.') != NULL)
			return false;

		char *high_end = NULL;
		errno = 0;
		long long high = strtoll(val, &high_end, 10);
		if (errno || high_end != dot || high < 0 || high > (UINT32_MAX - 9) / 10)
			return false;

		int64_t low = 0;
		if (!parse_integer_value(dot + 1, 0, 9, &low))
			return false;

		parsed = high * 10 + low;
	} else if (!parse_integer_value(val, 0, UINT32_MAX, &parsed)) {
		return false;
	}

	/* Preserve the existing convention that level 0 leaves the preset value. */
	if (parsed == 0)
		return true;

	if (hevc) {
		if (parsed > UINT32_MAX / 3)
			return false;
		parsed *= 3;
	}

	blog(LOG_DEBUG, "[obs-nvenc] Applying custom level = %s (%u)", val, (uint32_t)parsed);
	*level = (uint32_t)parsed;
	return true;
}

static bool apply_h264_opt(struct obs_option *opt, NV_ENC_CONFIG_H264 *nv_conf)
{
	if (strcmp(opt->name, "level") == 0) {
		if (!parse_level_opt(opt->value, &nv_conf->level, false))
			return false;
		return true;
	}


	APPLY_INT_OPT(idrPeriod, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_BIT_OPT(enableFillerDataInsertion, 1)

	return false;
}

static bool apply_hevc_opt(struct obs_option *opt, NV_ENC_CONFIG_HEVC *nv_conf)
{
	if (strcmp(opt->name, "level") == 0) {
		if (!parse_level_opt(opt->value, &nv_conf->level, true))
			return false;
		return true;
	}

	APPLY_INT_OPT(tier, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_INT_OPT(idrPeriod, uint32_t, PRIu32, 0, UINT32_MAX)

	APPLY_BIT_OPT(enableFillerDataInsertion, 1)

	return false;
}

static bool apply_av1_opt(struct obs_option *opt, NV_ENC_CONFIG_AV1 *nv_conf)
{
	APPLY_INT_OPT(level, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_INT_OPT(tier, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_INT_OPT(numTileColumns, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_INT_OPT(numTileRows, uint32_t, PRIu32, 0, UINT32_MAX)
	APPLY_INT_OPT(idrPeriod, uint32_t, PRIu32, 0, UINT32_MAX)

	APPLY_BIT_OPT(enableBitstreamPadding, 1)

	return false;
}

static bool apply_codec_opt(enum codec_type codec, struct obs_option *opt, NV_ENC_CODEC_CONFIG *enc_config)
{
	if (codec == CODEC_H264)
		return apply_h264_opt(opt, &enc_config->h264Config);
	if (codec == CODEC_HEVC)
		return apply_hevc_opt(opt, &enc_config->hevcConfig);
	if (codec == CODEC_AV1)
		return apply_av1_opt(opt, &enc_config->av1Config);

	return false;
}

/* These fields are controlled by OBS settings and participate in
 * capability validation or internal buffer/timestamp sizing. Applying them
 * after init_encoder_base() would invalidate those checks. */
static bool is_obs_managed_option(const char *name)
{
	static const char *const managed_options[] = {
		"frameIntervalP",
		"gopLength",
		"enableAQ",
		"enableTemporalAQ",
		"aqStrength",
		"enableLookahead",
		"enableExtLookahead",
		"lookaheadDepth",
		"lookaheadLevel",
		"zeroReorderDelay",
		"useBFramesAsRef",
		"tfLevel",
		"idrPeriod",
	};

	for (size_t i = 0; i < sizeof(managed_options) / sizeof(managed_options[0]); i++) {
		if (strcmp(name, managed_options[i]) == 0)
			return true;
	}

	return false;
}

static bool is_rate_control_option(const char *name)
{
	static const char *const rate_control_options[] = {
		"constQP", "minQP", "maxQP", "initialRCQP",
		"cbQPIndexOffset", "crQPIndexOffset",
		"enableMinQP", "enableMaxQP", "enableInitialRCQP",
	};

	for (size_t i = 0; i < sizeof(rate_control_options) / sizeof(rate_control_options[0]); i++) {
		if (strcmp(name, rate_control_options[i]) == 0)
			return true;
	}

	return false;
}

bool apply_user_args(struct nvenc_data *enc)
{
	bool success = true;

	for (size_t idx = 0; idx < enc->props.opts.count; idx++) {
		struct obs_option *opt = &enc->props.opts.options[idx];

		/* Legacy options were migrated into dedicated OBS settings when
		 * encoder properties were read. Do not apply them a second time. */
		if (is_obs_managed_option(opt->name))
			continue;

		/* Special options handled elsewhere */
		if (strcmp(opt->name, "keyint") == 0 || strcmp(opt->name, "gopLength") == 0)
			continue;

		if (astrcmpi(enc->props.rate_control, "lossless") == 0 && is_rate_control_option(opt->name)) {
			warn("Custom rate-control option \"%s\" cannot be combined with Lossless mode.", opt->name);
			success = false;
			continue;
		}

		if (apply_rc_opt(opt, &enc->config.rcParams))
			continue;
		if (apply_codec_opt(enc->codec, opt, &enc->config.encodeCodecConfig))
			continue;

		warn("Unknown or invalid custom option: \"%s\"", opt->name);
		success = false;
	}

	return success;
}

bool get_user_arg_int(struct nvenc_data *enc, const char *name, int *val)
{
	for (size_t idx = 0; idx < enc->props.opts.count; idx++) {
		struct obs_option *opt = &enc->props.opts.options[idx];
		if (strcmp(opt->name, name) != 0)
			continue;

		char *end = NULL;
		errno = 0;
		long parsed = strtol(opt->value, &end, 10);
		if (errno || end == opt->value || *end != '\0' || parsed < INT_MIN || parsed > INT_MAX) {
			warn("Invalid integer value for custom option \"%s\": \"%s\".", name, opt->value);
			return false;
		}

		*val = (int)parsed;
		return true;
	}

	return false;
}
