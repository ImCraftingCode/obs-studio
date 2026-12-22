#include "nvenc-internal.h"
#include "nvenc-capability-helpers.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include <util/dstr.h>

static bool parse_legacy_option_int(const struct obs_option *option, int64_t *value)
{
	if (!option->value)
		return false;

	char *end = NULL;
	errno = 0;
	long long parsed = strtoll(option->value, &end, 10);
	if (errno || end == option->value || *end != '\0')
		return false;

	*value = (int64_t)parsed;
	return true;
}

static bool is_legacy_migrated_option(const char *name)
{
	static const char *const names[] = {
		"frameIntervalP", "enableLookahead", "lookaheadDepth", "lookaheadLevel",
		"enableAQ", "enableTemporalAQ", "aqStrength", "useBFramesAsRef", "tfLevel",
	};

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (strcmp(name, names[i]) == 0)
			return true;
	}
	return false;
}

static void migrate_legacy_int_setting(obs_data_t *settings, const char *name, int64_t *destination,
				       int64_t value)
{
	obs_data_set_int(settings, name, value);
	*destination = value;
}

static void migrate_legacy_bool_setting(obs_data_t *settings, const char *name, bool *destination, bool value)
{
	obs_data_set_bool(settings, name, value);
	*destination = value;
}

static void migrate_legacy_nvenc_options(struct nvenc_properties *props, obs_data_t *settings)
{
	bool legacy_enable_aq_seen = false;
	bool legacy_enable_temporal_aq_seen = false;
	bool legacy_enable_aq = false;
	bool legacy_enable_temporal_aq = false;
	const bool legacy_adaptive_quantization =
		obs_data_has_user_value(settings, "adaptive_quantization") &&
		obs_data_get_bool(settings, "adaptive_quantization");

	for (size_t idx = 0; idx < props->opts.count; idx++) {
		const struct obs_option *option = &props->opts.options[idx];
		int64_t value;

		if (!parse_legacy_option_int(option, &value)) {
			if (is_legacy_migrated_option(option->name))
				blog(LOG_WARNING, "[obs-nvenc] Could not migrate legacy option \"%s=%s\"; ignoring it.",
				     option->name, option->value ? option->value : "");
			continue;
		}

		if (strcmp(option->name, "frameIntervalP") == 0) {
			if (value < 0 || value > 32) {
				blog(LOG_WARNING, "[obs-nvenc] Ignoring out-of-range legacy frameIntervalP=%lld.",
				     (long long)value);
				continue;
			}
			migrate_legacy_int_setting(settings, "frame_interval_p_override",
						   &props->frame_interval_p_override, value);
		} else if (strcmp(option->name, "enableLookahead") == 0) {
			if (value != 0 && value != 1) {
				blog(LOG_WARNING, "[obs-nvenc] Ignoring invalid legacy enableLookahead=%lld.",
				     (long long)value);
				continue;
			}
			migrate_legacy_bool_setting(settings, "lookahead", &props->lookahead, value != 0);
		} else if (strcmp(option->name, "lookaheadDepth") == 0) {
			if (value < 1 || value > 31) {
				blog(LOG_WARNING, "[obs-nvenc] Ignoring out-of-range legacy lookaheadDepth=%lld.",
				     (long long)value);
				continue;
			}
			migrate_legacy_int_setting(settings, "lookahead_depth", &props->lookahead_depth, value);
		} else if (strcmp(option->name, "lookaheadLevel") == 0) {
			if (value < NV_ENC_LOOKAHEAD_LEVEL_0 || value > NV_ENC_LOOKAHEAD_LEVEL_3) {
				blog(LOG_WARNING, "[obs-nvenc] Ignoring out-of-range legacy lookaheadLevel=%lld.",
				     (long long)value);
				continue;
			}
			migrate_legacy_int_setting(settings, "lookahead_level", &props->lookahead_level, value);
		} else if (strcmp(option->name, "aqStrength") == 0) {
			if (value < 1 || value > 15) {
				blog(LOG_WARNING, "[obs-nvenc] Ignoring out-of-range legacy aqStrength=%lld.",
				     (long long)value);
				continue;
			}
			migrate_legacy_int_setting(settings, "aq_strength", &props->aq_strength, value);
		} else if (strcmp(option->name, "enableAQ") == 0) {
			if (value != 0 && value != 1) {
				blog(LOG_WARNING, "[obs-nvenc] Ignoring invalid legacy enableAQ=%lld.", (long long)value);
				continue;
			}
			legacy_enable_aq_seen = true;
			legacy_enable_aq = value != 0;
		} else if (strcmp(option->name, "enableTemporalAQ") == 0) {
			if (value != 0 && value != 1) {
				blog(LOG_WARNING, "[obs-nvenc] Ignoring invalid legacy enableTemporalAQ=%lld.",
				     (long long)value);
				continue;
			}
			legacy_enable_temporal_aq_seen = true;
			legacy_enable_temporal_aq = value != 0;
		} else if (strcmp(option->name, "useBFramesAsRef") == 0) {
			migrate_legacy_int_setting(settings, "bframe_ref_mode", &props->bframe_ref_mode, value);
		} else if (strcmp(option->name, "tfLevel") == 0) {
			if (value != NV_ENC_TEMPORAL_FILTER_LEVEL_0 && value != NV_ENC_TEMPORAL_FILTER_LEVEL_4) {
				blog(LOG_WARNING, "[obs-nvenc] Ignoring unsupported legacy tfLevel=%lld.", (long long)value);
				continue;
			}
			migrate_legacy_bool_setting(settings, "temporal_filter", &props->temporal_filter,
						    value == NV_ENC_TEMPORAL_FILTER_LEVEL_4);
		}
	}

	const bool legacy_aq_option_seen = legacy_enable_aq_seen || legacy_enable_temporal_aq_seen;
	const bool spatial_aq = legacy_enable_aq_seen ? legacy_enable_aq : legacy_adaptive_quantization;
	const bool temporal_aq = legacy_enable_temporal_aq_seen && legacy_enable_temporal_aq;
	if (legacy_aq_option_seen) {
		const enum nvenc_aq_mode mode =
			spatial_aq ? NVENC_AQ_SPATIAL : (temporal_aq ? NVENC_AQ_TEMPORAL : NVENC_AQ_DISABLED);
		migrate_legacy_int_setting(settings, "aq_mode", &props->aq_mode, mode);
		if (spatial_aq && temporal_aq)
			blog(LOG_WARNING, "[obs-nvenc] Legacy profile enabled both Spatial and Temporal AQ; preserving Spatial AQ.");
	} else if (!obs_data_has_user_value(settings, "aq_mode") && legacy_adaptive_quantization) {
		migrate_legacy_int_setting(settings, "aq_mode", &props->aq_mode, NVENC_AQ_SPATIAL);
	}
}

static void remove_migrated_legacy_options(struct nvenc_properties *props, obs_data_t *settings)
{
	bool removed = false;
	bool first = true;
	struct dstr remaining = {0};

	for (size_t idx = 0; idx < props->opts.count; idx++) {
		const struct obs_option *option = &props->opts.options[idx];
		if (is_legacy_migrated_option(option->name)) {
			removed = true;
			continue;
		}

		if (!first)
			dstr_cat(&remaining, " ");
		dstr_catf(&remaining, "%s=%s", option->name, option->value);
		first = false;
	}

	/* Preserve tokens the legacy parser did not recognise. */
	for (size_t idx = 0; idx < props->opts.ignored_word_count; idx++) {
		if (!first)
			dstr_cat(&remaining, " ");
		dstr_cat(&remaining, props->opts.ignored_words[idx]);
		first = false;
	}

	if (removed) {
		obs_free_options(props->opts);
		obs_data_set_string(settings, "opts", remaining.array ? remaining.array : "");
		props->opts_str = obs_data_get_string(settings, "opts");
		props->opts = obs_parse_options(props->opts_str);
	}
	dstr_free(&remaining);
}

void nvenc_properties_read(struct nvenc_properties *props, obs_data_t *settings)
{
	/* New profiles store binary MiB/s. Migrate legacy Kbps values once so
	 * existing profiles retain the same encoder bitrate. */
	if (!obs_data_has_user_value(settings, "bitrate_mibs") &&
	    obs_data_has_user_value(settings, "bitrate")) {
		obs_data_set_double(settings, "bitrate_mibs", (double)obs_data_get_int(settings, "bitrate") / 8388.608);
	}
	if (!obs_data_has_user_value(settings, "max_bitrate_mibs") &&
	    obs_data_has_user_value(settings, "max_bitrate")) {
		obs_data_set_double(settings, "max_bitrate_mibs",
				    (double)obs_data_get_int(settings, "max_bitrate") / 8388.608);
	}
	props->bitrate_mibs = obs_data_get_double(settings, "bitrate_mibs");
	props->max_bitrate_mibs = obs_data_get_double(settings, "max_bitrate_mibs");
	props->keyint_sec = obs_data_get_int(settings, "keyint_sec");
	props->cqp = obs_data_get_int(settings, "cqp");
	props->device = obs_data_get_int(settings, "device");
	props->bf = obs_data_get_int(settings, "bf");
	props->frame_interval_p_override = obs_data_get_int(settings, "frame_interval_p_override");
	props->bframe_ref_mode = obs_data_get_int(settings, "bframe_ref_mode");
	props->split_encode = obs_data_get_int(settings, "split_encode");
	props->target_quality = obs_data_get_int(settings, "target_quality");
	props->lookahead_depth = obs_data_get_int(settings, "lookahead_depth");
	props->lookahead_level = obs_data_get_int(settings, "lookahead_level");
	props->aq_mode = obs_data_get_int(settings, "aq_mode");
	props->aq_strength = obs_data_get_int(settings, "aq_strength");
	props->iterative_max_iterations = obs_data_get_int(settings, "iterative_max_iterations");
	props->iterative_target_psnr = obs_data_get_double(settings, "iterative_target_psnr");

	props->rate_control = obs_data_get_string(settings, "rate_control");
	props->preset = obs_data_get_string(settings, "preset");
	props->profile = obs_data_get_string(settings, "profile");
	props->tune = obs_data_get_string(settings, "tune");
	props->multipass = obs_data_get_string(settings, "multipass");

	props->lookahead = obs_data_get_bool(settings, "lookahead");
	props->temporal_filter = obs_data_get_bool(settings, "temporal_filter");
	props->disable_scenecut = obs_data_get_bool(settings, "disable_scenecut");
	props->repeat_headers = obs_data_get_bool(settings, "repeat_headers");
	props->force_cuda_tex = obs_data_get_bool(settings, "force_cuda_tex");
	props->iterative_encoding = obs_data_get_bool(settings, "iterative_encoding");

	if (obs_data_has_user_value(settings, "opts")) {
		props->opts_str = obs_data_get_string(settings, "opts");
		props->opts = obs_parse_options(props->opts_str);
	}
	migrate_legacy_nvenc_options(props, settings);
	if (obs_data_has_user_value(settings, "opts"))
		remove_migrated_legacy_options(props, settings);

	/* Retain settings object until destroyed since we use its strings. */
	obs_data_addref(settings);
	props->data = settings;
}
static void nvenc_defaults_base(enum codec_type codec, obs_data_t *settings)
{
	struct encoder_caps *caps = get_encoder_caps_for_device(codec, 0);
	if (!caps)
		caps = get_encoder_caps(codec);

	obs_data_set_default_double(settings, "bitrate_mibs", 1.1920928955078125);
	obs_data_set_default_double(settings, "max_bitrate_mibs", 0.0);
	obs_data_set_default_int(settings, "target_quality", 20);
	obs_data_set_default_int(settings, "keyint_sec", 2);
	obs_data_set_default_int(settings, "cqp", 20);
	obs_data_set_default_int(settings, "device", -1);
	const int default_bframes = caps->bframes > 1 ? 2 : caps->bframes;
	obs_data_set_default_int(settings, "bf", default_bframes);
	obs_data_set_default_int(settings, "frame_interval_p_override", -1);

	/* Keep optional quality/performance features opt-in. */
	obs_data_set_default_int(settings, "bframe_ref_mode", NV_ENC_BFRAME_REF_MODE_DISABLED);
	obs_data_set_default_int(settings, "lookahead_depth", 31 - default_bframes);
	const int default_lookahead_level =
		caps->lookahead_level < NV_ENC_LOOKAHEAD_LEVEL_0 ? NV_ENC_LOOKAHEAD_LEVEL_0 :
		caps->lookahead_level > NV_ENC_LOOKAHEAD_LEVEL_3 ? NV_ENC_LOOKAHEAD_LEVEL_3 : caps->lookahead_level;
	obs_data_set_default_int(settings, "lookahead_level", default_lookahead_level);
	obs_data_set_default_int(settings, "aq_mode", NVENC_AQ_DISABLED);
	obs_data_set_default_int(settings, "aq_strength", 8);
	obs_data_set_default_int(settings, "split_encode", NV_ENC_SPLIT_DISABLE_MODE);
	obs_data_set_default_int(settings, "iterative_max_iterations", 3);
	obs_data_set_default_double(settings, "iterative_target_psnr", 40.0);
	obs_data_set_default_bool(settings, "iterative_encoding", false);

	obs_data_set_default_string(settings, "rate_control", "cbr");
	obs_data_set_default_string(settings, "preset", "p5");
	obs_data_set_default_string(settings, "multipass", "disabled");
	obs_data_set_default_string(settings, "tune", "hq");
	obs_data_set_default_string(settings, "profile", codec != CODEC_H264 ? "main" : "high");

	/* Preserve the legacy key for saved profiles, but do not enable it by default. */
	obs_data_set_default_bool(settings, "adaptive_quantization", false);
	obs_data_set_default_bool(settings, "lookahead", false);
	obs_data_set_default_bool(settings, "temporal_filter", false);

	/* Hidden options */
	obs_data_set_default_bool(settings, "repeat_headers", false);
	obs_data_set_default_bool(settings, "force_cuda_tex", false);
	obs_data_set_default_bool(settings, "disable_scenecut", false);
}

void h264_nvenc_defaults(obs_data_t *settings)
{
	nvenc_defaults_base(CODEC_H264, settings);
}

#ifdef ENABLE_HEVC
void hevc_nvenc_defaults(obs_data_t *settings)
{
	nvenc_defaults_base(CODEC_HEVC, settings);
}
#endif

void av1_nvenc_defaults(obs_data_t *settings)
{
	nvenc_defaults_base(CODEC_AV1, settings);
}

static bool bframes_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings);

static bool lookahead_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);

	const bool uhq = astrcmpi(obs_data_get_string(settings, "tune"), "uhq") == 0;
	const bool iterative = obs_data_get_bool(settings, "iterative_encoding");
	const bool temporal_filter = obs_data_get_bool(settings, "temporal_filter");
	const bool visible = !uhq && (obs_data_get_bool(settings, "lookahead") || (iterative && temporal_filter)) &&
			     strcmp(obs_data_get_string(settings, "rate_control"), "lossless") != 0;
	obs_property_t *depth = obs_properties_get(ppts, "lookahead_depth");
	obs_property_t *level = obs_properties_get(ppts, "lookahead_level");
	if (depth)
		obs_property_set_visible(depth, visible);
	if (level)
		obs_property_set_visible(level, visible);

	/* Recalculate the legal depth when look-ahead is enabled or disabled. */
	bframes_modified(ppts, NULL, settings);
	return true;
}

static bool aq_mode_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);

	const bool visible = obs_data_get_int(settings, "aq_mode") == NVENC_AQ_SPATIAL &&
			     strcmp(obs_data_get_string(settings, "rate_control"), "lossless") != 0;
	obs_property_set_visible(obs_properties_get(ppts, "aq_strength"), visible);
	return true;
}

static bool bframes_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings)
{
	/* A direct B-frame edit supersedes the migrated legacy GOP pattern.
	 * A NULL property means this callback came from lookahead_modified(). */
	if (p)
		obs_data_set_int(settings, "frame_interval_p_override", -1);

	/* Iterative PTD preserves the selected B-frame structure and its
	 * associated lookahead-depth limit. */
	const int bframes = (int)obs_data_get_int(settings, "bf");
	const int depth_limit = 31 - bframes;
	const int max_lookahead_depth = depth_limit > 0 ? depth_limit : 0;
	obs_property_t *depth = obs_properties_get(ppts, "lookahead_depth");
	if (depth) {
		obs_property_int_set_limits(depth, max_lookahead_depth > 0 ? 1 : 0, max_lookahead_depth, 1);

		/* Keep the displayed value within the limit after the B-frame count changes. */
		const int current_depth = (int)obs_data_get_int(settings, "lookahead_depth");
		if (max_lookahead_depth > 0 && current_depth > max_lookahead_depth)
			obs_data_set_int(settings, "lookahead_depth", max_lookahead_depth);
	}
	return true;
}

static bool iterative_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);

	const bool lossless = astrcmpi(obs_data_get_string(settings, "rate_control"), "lossless") == 0;
	bool enabled = obs_data_get_bool(settings, "iterative_encoding");

	if (enabled && lossless) {
		obs_data_set_bool(settings, "iterative_encoding", false);
		enabled = false;
	}

	p = obs_properties_get(ppts, "iterative_encoding");
	if (p)
		obs_property_set_enabled(p, !lossless);

	p = obs_properties_get(ppts, "iterative_target_psnr");
	if (p)
		obs_property_set_enabled(p, enabled);

	p = obs_properties_get(ppts, "iterative_max_iterations");
	if (p)
		obs_property_set_enabled(p, enabled);

/* Per-device compatibility is applied once by apply_device_caps_to_properties()
 * after this callback. It owns B-frame, reference, multipass and split rules. */

	aq_mode_modified(ppts, NULL, settings);
	lookahead_modified(ppts, NULL, settings);
	return true;
}

static bool tuning_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);

	const bool lossless = astrcmpi(obs_data_get_string(settings, "rate_control"), "lossless") == 0;
	const bool uhq = !lossless && astrcmpi(obs_data_get_string(settings, "tune"), "uhq") == 0;
	static const char *const preset_frame_properties[] = {
		"bf",
		"bframe_ref_mode",
	};
	for (size_t i = 0; i < sizeof(preset_frame_properties) / sizeof(preset_frame_properties[0]); i++) {
		obs_property_t *property = obs_properties_get(ppts, preset_frame_properties[i]);
		if (property)
			obs_property_set_enabled(property, !uhq);
	}

	static const char *const lookahead_properties[] = {
		"lookahead",
		"lookahead_depth",
		"lookahead_level",
		"temporal_filter",
	};
	for (size_t i = 0; i < sizeof(lookahead_properties) / sizeof(lookahead_properties[0]); i++) {
		obs_property_t *property = obs_properties_get(ppts, lookahead_properties[i]);
		if (property)
			obs_property_set_enabled(property, !uhq);
	}

	iterative_modified(ppts, NULL, settings);
	return true;
}

static bool rate_control_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings)
{
	const char *rc = obs_data_get_string(settings, "rate_control");
	bool cqp = strcmp(rc, "CQP") == 0;
	bool vbr = strcmp(rc, "VBR") == 0;
	bool cqvbr = strcmp(rc, "CQVBR") == 0;
	bool lossless = strcmp(rc, "lossless") == 0;

	p = obs_properties_get(ppts, "bitrate_mibs");
	obs_property_set_visible(p, !cqp && !lossless && !cqvbr);
	p = obs_properties_get(ppts, "max_bitrate_mibs");
	obs_property_set_visible(p, vbr || cqvbr);
	p = obs_properties_get(ppts, "target_quality");
	obs_property_set_visible(p, cqvbr);
	p = obs_properties_get(ppts, "cqp");
	obs_property_set_visible(p, cqp);
	p = obs_properties_get(ppts, "preset");
	obs_property_set_visible(p, !lossless);
	p = obs_properties_get(ppts, "tune");
	obs_property_set_visible(p, !lossless);
	p = obs_properties_get(ppts, "multipass");
	if (p)
		obs_property_set_visible(p, !lossless);
	p = obs_properties_get(ppts, "bframe_ref_mode");
	if (p)
		obs_property_set_visible(p, !lossless);
	p = obs_properties_get(ppts, "aq_mode");
	obs_property_set_visible(p, !lossless);
	p = obs_properties_get(ppts, "lookahead");
	if (p)
		obs_property_set_visible(p, !lossless);
	p = obs_properties_get(ppts, "temporal_filter");
	if (p)
		obs_property_set_visible(p, !lossless);

	lookahead_modified(ppts, NULL, settings);
	aq_mode_modified(ppts, NULL, settings);
	tuning_modified(ppts, NULL, settings);
	iterative_modified(ppts, NULL, settings);

	return true;
}


static struct encoder_caps nvenc_property_union_caps(enum codec_type codec)
{
	struct encoder_caps combined = {0};
	bool found_device = false;

	for (int device = 0; device < num_encoder_devices(); device++) {
		const struct encoder_caps *caps = get_encoder_caps_for_device(codec, device);
		if (!caps || !caps->codec_supported)
			continue;

		if (!found_device) {
			combined = *caps;
			found_device = true;
			continue;
		}

		combined.codec_supported = true;
		combined.rate_control_modes |= caps->rate_control_modes;
		combined.profile_mask |= caps->profile_mask;
		combined.bframes = max(combined.bframes, caps->bframes);
		combined.bref_modes |= caps->bref_modes;
		combined.engines = max(combined.engines, caps->engines);
		combined.max_width = max(combined.max_width, caps->max_width);
		combined.max_height = max(combined.max_height, caps->max_height);
		combined.temporal_filter = max(combined.temporal_filter, caps->temporal_filter);
		combined.lookahead_level = max(combined.lookahead_level, caps->lookahead_level);
		combined.dyn_bitrate |= caps->dyn_bitrate;
		combined.lookahead |= caps->lookahead;
		combined.lossless |= caps->lossless;
		combined.temporal_aq |= caps->temporal_aq;
		combined.iterative_encoding |= caps->iterative_encoding;
		combined.recon_output |= caps->recon_output;
		combined.uhq |= caps->uhq;
		combined.ten_bit |= caps->ten_bit;
		combined.four_four_four |= caps->four_four_four;
		combined.four_two_two |= caps->four_two_two;
	}

	if (found_device)
		return combined;

	/* Retain the aggregate record for startup and older capability files. */
	const struct encoder_caps *fallback = get_encoder_caps(codec);
	return fallback ? *fallback : combined;
}

static void set_string_list_item_disabled(obs_properties_t *props, const char *property_name,
					  const char *value, bool disabled)
{
	obs_property_t *property = obs_properties_get(props, property_name);
	if (!property)
		return;

	for (size_t i = 0; i < obs_property_list_item_count(property); i++) {
		const char *item = obs_property_list_item_string(property, i);
		if (item && strcmp(item, value) == 0)
			obs_property_list_item_disable(property, i, disabled);
	}
}

static void set_int_list_item_disabled(obs_properties_t *props, const char *property_name,
				       long long value, bool disabled)
{
	obs_property_t *property = obs_properties_get(props, property_name);
	if (!property)
		return;

	for (size_t i = 0; i < obs_property_list_item_count(property); i++) {
		if (obs_property_list_item_int(property, i) == value)
			obs_property_list_item_disable(property, i, disabled);
	}
}

static void set_property_enabled(obs_properties_t *props, const char *property_name, bool enabled)
{
	obs_property_t *property = obs_properties_get(props, property_name);
	if (property)
		obs_property_set_enabled(property, enabled);
}

static unsigned int nvenc_preset_index(const char *preset)
{
	if (astrcmpi(preset, "p1") == 0)
		return 0;
	if (astrcmpi(preset, "p2") == 0)
		return 1;
	if (astrcmpi(preset, "p3") == 0)
		return 2;
	if (astrcmpi(preset, "p4") == 0)
		return 3;
	if (astrcmpi(preset, "p6") == 0)
		return 5;
	if (astrcmpi(preset, "p7") == 0)
		return 6;
	/* P5 is the default used for unrecognized/legacy preset values. */
	return 4;
}

static const char *nvenc_preset_name(unsigned int preset_index)
{
	static const char *const names[] = {"p1", "p2", "p3", "p4", "p5", "p6", "p7"};
	return preset_index < sizeof(names) / sizeof(names[0]) ? names[preset_index] : "p5";
}

static uint32_t nvenc_profile_mask_for_name(enum codec_type codec, const char *profile)
{
	if (codec == CODEC_H264) {
		if (astrcmpi(profile, "baseline") == 0)
			return NVENC_PROFILE_BASELINE;
		if (astrcmpi(profile, "main") == 0)
			return NVENC_PROFILE_MAIN;
		if (astrcmpi(profile, "high") == 0)
			return NVENC_PROFILE_HIGH;
		if (astrcmpi(profile, "high10") == 0)
			return NVENC_PROFILE_HIGH10;
	} else if (codec == CODEC_HEVC) {
		if (astrcmpi(profile, "main") == 0)
			return NVENC_PROFILE_MAIN;
		if (astrcmpi(profile, "main10") == 0)
			return NVENC_PROFILE_MAIN10;
	} else if (codec == CODEC_AV1) {
		if (astrcmpi(profile, "main") == 0)
			return NVENC_PROFILE_MAIN;
	}

	return 0;
}

static const char *nvenc_first_supported_profile(enum codec_type codec, uint32_t profile_mask)
{
	if (codec == CODEC_H264) {
		if (nvenc_profile_mask_supports(profile_mask, NVENC_PROFILE_HIGH))
			return "high";
		if (nvenc_profile_mask_supports(profile_mask, NVENC_PROFILE_MAIN))
			return "main";
		if (nvenc_profile_mask_supports(profile_mask, NVENC_PROFILE_BASELINE))
			return "baseline";
		if (nvenc_profile_mask_supports(profile_mask, NVENC_PROFILE_HIGH10))
			return "high10";
	} else if (codec == CODEC_HEVC) {
		if (nvenc_profile_mask_supports(profile_mask, NVENC_PROFILE_MAIN))
			return "main";
		if (nvenc_profile_mask_supports(profile_mask, NVENC_PROFILE_MAIN10))
			return "main10";
	} else if (codec == CODEC_AV1 &&
		   nvenc_profile_mask_supports(profile_mask, NVENC_PROFILE_MAIN)) {
		return "main";
	}

	return NULL;
}

static unsigned int nvenc_tuning_index(const char *tuning)
{
	if (astrcmpi(tuning, "ll") == 0)
		return 1;
	if (astrcmpi(tuning, "ull") == 0)
		return 2;
	return 0;
}

static const char *nvenc_tuning_name(unsigned int tuning_index)
{
	static const char *const names[] = {"hq", "ll", "ull"};
	return tuning_index < sizeof(names) / sizeof(names[0]) ? names[tuning_index] : "hq";
}

static bool nvenc_find_tuning_for_preset(const struct encoder_caps *caps, unsigned int preset_index,
					 unsigned int preferred_tuning, unsigned int *selected_tuning)
{
	if (!caps || !selected_tuning || preset_index >= 7)
		return false;

	const uint32_t preset_bit = UINT32_C(1) << preset_index;
	for (unsigned int offset = 0; offset < 3; offset++) {
		const unsigned int candidate = (preferred_tuning + offset) % 3;
		if (nvenc_preset_mask_supports(caps->tune_preset_mask[candidate], preset_index)) {
			*selected_tuning = candidate;
			return true;
		}
	}
	return false;
}

static bool nvenc_find_supported_tuning_preset(const struct encoder_caps *caps,
					       unsigned int preferred_tuning,
					       unsigned int *selected_tuning,
					       unsigned int *selected_preset)
{
	if (!caps || !selected_tuning || !selected_preset)
		return false;

	for (unsigned int offset = 0; offset < 3; offset++) {
		const unsigned int candidate_tuning = (preferred_tuning + offset) % 3;
		for (unsigned int preset = 0; preset < 7; preset++) {
			if (nvenc_preset_mask_supports(caps->tune_preset_mask[candidate_tuning], preset)) {
				*selected_tuning = candidate_tuning;
				*selected_preset = preset;
				return true;
			}
		}
	}
	return false;
}

static bool nvenc_rate_control_supported_for_caps(const struct encoder_caps *caps, const char *rate_control)
{
	if (astrcmpi(rate_control, "CBR") == 0)
		return nvenc_rate_control_mode_supported(caps->rate_control_modes, NV_ENC_PARAMS_RC_CBR);
	if (astrcmpi(rate_control, "CQP") == 0)
		return nvenc_rate_control_mode_supported(caps->rate_control_modes, NV_ENC_PARAMS_RC_CONSTQP);
	if (astrcmpi(rate_control, "VBR") == 0 || astrcmpi(rate_control, "CQVBR") == 0)
		return nvenc_rate_control_mode_supported(caps->rate_control_modes, NV_ENC_PARAMS_RC_VBR);
	if (astrcmpi(rate_control, "lossless") == 0)
		return caps->lossless &&
		       nvenc_rate_control_mode_supported(caps->rate_control_modes, NV_ENC_PARAMS_RC_CONSTQP);
	return false;
}

static const char *nvenc_first_supported_rate_control(const struct encoder_caps *caps)
{
	if (nvenc_rate_control_mode_supported(caps->rate_control_modes, NV_ENC_PARAMS_RC_CBR))
		return "CBR";
	if (nvenc_rate_control_mode_supported(caps->rate_control_modes, NV_ENC_PARAMS_RC_VBR))
		return "VBR";
	if (nvenc_rate_control_mode_supported(caps->rate_control_modes, NV_ENC_PARAMS_RC_CONSTQP))
		return "CQP";
	return NULL;
}

static const char *const nvenc_codec_properties[] = {
	"rate_control", "bitrate_mibs", "max_bitrate_mibs", "target_quality", "cqp", "keyint_sec",
	"preset", "tune", "multipass", "profile", "lookahead", "lookahead_depth",
	"lookahead_level", "aq_mode", "aq_strength", "temporal_filter", "bf",
	"bframe_ref_mode", "split_encode", "iterative_encoding", "iterative_target_psnr",
	"iterative_max_iterations", "opts",
};

static void nvenc_sanitize_settings_iterative(enum codec_type codec, obs_data_t *settings)
{
	if (!settings)
		return;
	bool setting = obs_data_get_bool(settings, "iterative_encoding");
	nvenc_sanitize_iterative_setting(codec, &setting);
	if (!setting)
		obs_data_set_bool(settings, "iterative_encoding", false);
}

static void apply_device_caps_to_properties(obs_properties_t *props, obs_data_t *settings, enum codec_type codec)
{
	if (!props || !settings)
		return;

	nvenc_sanitize_settings_iterative(codec, settings);

	int device = (int)obs_data_get_int(settings, "device");
	if (device < 0)
		device = 0;

	struct encoder_caps *caps = get_encoder_caps_for_device(codec, device);
	if (!caps || !caps->codec_supported) {
		for (size_t i = 0; i < sizeof(nvenc_codec_properties) / sizeof(nvenc_codec_properties[0]); i++)
			set_property_enabled(props, nvenc_codec_properties[i], false);
		return;
	}

	/* A saved profile may contain options unsupported by the newly selected
	 * GPU. Replace only invalid selections; do not alter valid settings. */
	const char *rate_control = obs_data_get_string(settings, "rate_control");
	if (!nvenc_rate_control_supported_for_caps(caps, rate_control)) {
		const char *fallback_rate_control = nvenc_first_supported_rate_control(caps);
		if (fallback_rate_control)
			obs_data_set_string(settings, "rate_control", fallback_rate_control);
	}
	bool lossless = astrcmpi(obs_data_get_string(settings, "rate_control"), "lossless") == 0;
	unsigned int preset_index = nvenc_preset_index(obs_data_get_string(settings, "preset"));
	uint32_t preset_bit = UINT32_C(1) << preset_index;
	unsigned int tuning_index = nvenc_tuning_index(obs_data_get_string(settings, "tune"));
	bool uhq = !lossless && astrcmpi(obs_data_get_string(settings, "tune"), "uhq") == 0;
	bool selection_changed = false;

	/* The capability process queried the real NVENC preset configuration for
	 * every preset/tuning pair on this GPU. Repair stale profiles using only
	 * combinations that the selected device reported as supported. */
	if (uhq && !nvenc_preset_mask_supports(caps->uhq_preset_mask, preset_index)) {
		unsigned int fallback_tuning = 0;
		if (nvenc_find_tuning_for_preset(caps, preset_index, 0, &fallback_tuning)) {
			obs_data_set_string(settings, "tune", nvenc_tuning_name(fallback_tuning));
			tuning_index = fallback_tuning;
			uhq = false;
			selection_changed = true;
		} else if (nvenc_find_supported_tuning_preset(caps, 0, &fallback_tuning, &preset_index)) {
			obs_data_set_string(settings, "tune", nvenc_tuning_name(fallback_tuning));
			obs_data_set_string(settings, "preset", nvenc_preset_name(preset_index));
			tuning_index = fallback_tuning;
			preset_bit = UINT32_C(1) << preset_index;
			uhq = false;
			selection_changed = true;
		}
	} else if (!uhq && !nvenc_preset_mask_supports(caps->tune_preset_mask[tuning_index], preset_index)) {
		unsigned int fallback_tuning = tuning_index;
		if (nvenc_find_tuning_for_preset(caps, preset_index, tuning_index, &fallback_tuning)) {
			obs_data_set_string(settings, "tune", nvenc_tuning_name(fallback_tuning));
			tuning_index = fallback_tuning;
			selection_changed = true;
		} else if (nvenc_find_supported_tuning_preset(caps, tuning_index, &fallback_tuning, &preset_index)) {
			obs_data_set_string(settings, "tune", nvenc_tuning_name(fallback_tuning));
			obs_data_set_string(settings, "preset", nvenc_preset_name(preset_index));
			tuning_index = fallback_tuning;
			preset_bit = UINT32_C(1) << preset_index;
			selection_changed = true;
		}
	}
	if (selection_changed)
		tuning_modified(props, NULL, settings);

	const uint32_t valid_preset_mask =
		uhq ? caps->uhq_preset_mask : caps->tune_preset_mask[tuning_index];
	set_string_list_item_disabled(props, "tune", "hq",
				      !nvenc_preset_mask_supports(caps->tune_preset_mask[0], preset_index));
	set_string_list_item_disabled(props, "tune", "ll",
				      !nvenc_preset_mask_supports(caps->tune_preset_mask[1], preset_index));
	set_string_list_item_disabled(props, "tune", "ull",
				      !nvenc_preset_mask_supports(caps->tune_preset_mask[2], preset_index));
	set_string_list_item_disabled(props, "tune", "uhq",
				      !nvenc_preset_mask_supports(caps->uhq_preset_mask, preset_index));
	for (unsigned int candidate_preset = 0; candidate_preset < 7; candidate_preset++)
		set_string_list_item_disabled(props, "preset", nvenc_preset_name(candidate_preset),
					      !nvenc_preset_mask_supports(valid_preset_mask, candidate_preset));
	set_property_enabled(props, "preset", valid_preset_mask != 0);
	set_property_enabled(props, "tune", valid_preset_mask != 0);
	int configured_bframes = (int)obs_data_get_int(settings, "bf");
	const int legacy_frame_interval = (int)obs_data_get_int(settings, "frame_interval_p_override");
	int effective_configured_bframes =
		legacy_frame_interval >= 0 ? max(0, legacy_frame_interval - 1) : max(0, configured_bframes);
	if (!uhq && effective_configured_bframes > caps->bframes) {
		obs_data_set_int(settings, "bf", max(0, caps->bframes));
		obs_data_set_int(settings, "frame_interval_p_override", -1);
		configured_bframes = max(0, caps->bframes);
		effective_configured_bframes = configured_bframes;
	}

	/* UHQ owns the B-frame pattern. Use the selected preset's probed frame
	 * interval so iterative state-buffer limits match the eventual session. */
	const int effective_bframes =
		uhq ? max(0, caps->uhq_bframes[preset_index]) : effective_configured_bframes;
	const int state_buffer_count = codec == CODEC_AV1 ? 32 : 16;
	const int available_iterations = state_buffer_count - effective_bframes;
	const bool iterative_available = nvenc_codec_supports_iterative(codec) && !lossless &&
					 caps->iterative_encoding && caps->recon_output &&
					 available_iterations >= 2;
	bool iterative = obs_data_get_bool(settings, "iterative_encoding");
	if (iterative && !iterative_available) {
		obs_data_set_bool(settings, "iterative_encoding", false);
		iterative = false;
	}
	if (iterative_available) {
		int iterations = (int)obs_data_get_int(settings, "iterative_max_iterations");
		if (iterations < 2)
			iterations = 2;
		if (iterations > available_iterations)
			iterations = available_iterations;
		obs_data_set_int(settings, "iterative_max_iterations", iterations);

		double target_psnr = obs_data_get_double(settings, "iterative_target_psnr");
		if (target_psnr < 25.0)
			target_psnr = 25.0;
		if (target_psnr > 55.0)
			target_psnr = 55.0;
		obs_data_set_double(settings, "iterative_target_psnr", target_psnr);
	}

	/* UHQ supplies its own reference structure; the manual selector is
	 * disabled and must not be used to infer the preset's effective mode. */
	int bframe_ref_mode = uhq ? NV_ENC_BFRAME_REF_MODE_DISABLED
				  : (int)obs_data_get_int(settings, "bframe_ref_mode");
	bool bframe_ref_supported = bframe_ref_mode == NV_ENC_BFRAME_REF_MODE_DISABLED;
	if (bframe_ref_mode == NV_ENC_BFRAME_REF_MODE_EACH)
		bframe_ref_supported = (caps->bref_modes & NV_ENC_BFRAME_REF_MODE_EACH) != 0;
	else if (bframe_ref_mode == NV_ENC_BFRAME_REF_MODE_MIDDLE)
		bframe_ref_supported = (caps->bref_modes & NV_ENC_BFRAME_REF_MODE_MIDDLE) != 0;
#ifdef NVENC_13_1_OR_LATER
	else if (bframe_ref_mode == NV_ENC_BFRAME_REF_MODE_HIERARCHICAL)
		bframe_ref_supported = codec == CODEC_AV1 &&
				       (caps->bref_modes & NV_ENC_BFRAME_REF_MODE_HIERARCHICAL) != 0 &&
				       nvenc_av1_hierarchical_bframes_valid(effective_bframes, caps->bframes);
#endif
	else if (bframe_ref_mode != NV_ENC_BFRAME_REF_MODE_DISABLED)
		bframe_ref_supported = false;

	if (!bframe_ref_supported ||
	    !nvenc_bframe_reference_mode_valid(effective_bframes, bframe_ref_mode)) {
		obs_data_set_int(settings, "bframe_ref_mode", NV_ENC_BFRAME_REF_MODE_DISABLED);
		bframe_ref_mode = NV_ENC_BFRAME_REF_MODE_DISABLED;
	}

#ifdef NVENC_13_1_OR_LATER
	const bool hierarchical = codec == CODEC_AV1 &&
		(uhq ? nvenc_preset_mask_supports(caps->uhq_hierarchical_preset_mask, preset_index)
		     : bframe_ref_mode == NV_ENC_BFRAME_REF_MODE_HIERARCHICAL);
#else
	const bool hierarchical = false;
#endif

	set_property_enabled(props, "rate_control", true);
	set_string_list_item_disabled(props, "rate_control", "CBR",
				       !nvenc_rate_control_mode_supported(caps->rate_control_modes,
								  NV_ENC_PARAMS_RC_CBR));
	set_string_list_item_disabled(props, "rate_control", "CQP",
				       !nvenc_rate_control_mode_supported(caps->rate_control_modes,
								  NV_ENC_PARAMS_RC_CONSTQP));
	set_string_list_item_disabled(props, "rate_control", "VBR",
				       !nvenc_rate_control_mode_supported(caps->rate_control_modes,
								  NV_ENC_PARAMS_RC_VBR));
	set_string_list_item_disabled(props, "rate_control", "CQVBR",
				       !nvenc_rate_control_mode_supported(caps->rate_control_modes,
								  NV_ENC_PARAMS_RC_VBR));
	set_string_list_item_disabled(props, "rate_control", "lossless",
				       !caps->lossless ||
					       !nvenc_rate_control_mode_supported(caps->rate_control_modes,
								  NV_ENC_PARAMS_RC_CONSTQP));
	set_property_enabled(props, "tune", true);
	set_string_list_item_disabled(props, "tune", "uhq", !nvenc_preset_mask_supports(caps->uhq_preset_mask, preset_index));
	const uint32_t profile_mask = caps->profile_mask;
	static const char *const profile_names[] = {"baseline", "main", "high", "main10", "high10"};
	for (size_t i = 0; i < sizeof(profile_names) / sizeof(profile_names[0]); i++) {
		const uint32_t profile_bit = nvenc_profile_mask_for_name(codec, profile_names[i]);
		if (profile_bit)
			set_string_list_item_disabled(props, "profile", profile_names[i],
					       !nvenc_profile_mask_supports(profile_mask, profile_bit));
	}
	const char *profile = obs_data_get_string(settings, "profile");
	if (!nvenc_profile_mask_supports(profile_mask, nvenc_profile_mask_for_name(codec, profile))) {
		const char *fallback_profile = nvenc_first_supported_profile(codec, profile_mask);
		if (fallback_profile)
			obs_data_set_string(settings, "profile", fallback_profile);
	}
	set_property_enabled(props, "profile", profile_mask != 0);

	/* Look-ahead depth is constrained by the selected GOP. A stale saved depth
	 * must not survive a GPU/profile change and then fail during initialization. */
	const int max_lookahead_depth = max(0, 31 - effective_bframes);
	if (!uhq && !lossless) {
		if (!caps->lookahead || max_lookahead_depth < 1) {
			obs_data_set_bool(settings, "lookahead", false);
		} else {
			int depth = (int)obs_data_get_int(settings, "lookahead_depth");
			if (depth < 1)
				depth = 1;
			if (depth > max_lookahead_depth)
				depth = max_lookahead_depth;
			obs_data_set_int(settings, "lookahead_depth", depth);

			int level = (int)obs_data_get_int(settings, "lookahead_level");
			if (level < NV_ENC_LOOKAHEAD_LEVEL_0)
				level = NV_ENC_LOOKAHEAD_LEVEL_0;
			if (level > caps->lookahead_level)
				level = caps->lookahead_level;
			if (level > NV_ENC_LOOKAHEAD_LEVEL_3)
				level = NV_ENC_LOOKAHEAD_LEVEL_3;
			obs_data_set_int(settings, "lookahead_level", level);
		}
	}

	set_property_enabled(props, "lookahead", caps->lookahead && !uhq && !lossless);
	set_property_enabled(props, "lookahead_depth", caps->lookahead && !uhq && !lossless);
	set_property_enabled(props, "lookahead_level", caps->lookahead && !uhq && !lossless);
	if (caps->lookahead && !uhq && !lossless) {
		obs_property_t *level = obs_properties_get(props, "lookahead_level");
		if (level) {
			for (size_t i = 0; i < obs_property_list_item_count(level); i++) {
				const long long value = obs_property_list_item_int(level, i);
				const bool above_device_cap = value > caps->lookahead_level;
				const bool invalid_for_hierarchical = hierarchical && value != NV_ENC_LOOKAHEAD_LEVEL_0;
				obs_property_list_item_disable(level, i, above_device_cap || invalid_for_hierarchical);
			}
		}
	}

	bool temporal_filter = obs_data_get_bool(settings, "temporal_filter");
	/* Use the selected preset's queried zero-reorder flag. UHQ presets are
	 * admitted only when their probe confirms that zero reorder is disabled.
	 * Iterative temporal filtering uses the SDK external-lookahead path. */
	const bool zero_reorder_delay = !iterative && !uhq &&
		nvenc_preset_mask_supports(caps->zero_reorder_delay_preset_mask[tuning_index], preset_index);
	const bool temporal_filter_bframes_valid =
		nvenc_temporal_filter_bframes_valid(iterative, effective_bframes, zero_reorder_delay);
	const bool temporal_filter_supported = caps->temporal_filter != 0 &&
					       (!iterative || caps->lookahead) &&
					       temporal_filter_bframes_valid;
	if (temporal_filter && !uhq && !lossless && !temporal_filter_supported) {
		obs_data_set_bool(settings, "temporal_filter", false);
		temporal_filter = false;
	}
	set_property_enabled(props, "temporal_filter",
			     temporal_filter_supported && !uhq && !lossless);

	obs_property_t *aq = obs_properties_get(props, "aq_mode");
	if (aq) {
		const int selected_aq_mode = (int)obs_data_get_int(settings, "aq_mode");
		if (selected_aq_mode < NVENC_AQ_DISABLED || selected_aq_mode > NVENC_AQ_TEMPORAL ||
		    (selected_aq_mode == NVENC_AQ_TEMPORAL && !caps->temporal_aq))
			obs_data_set_int(settings, "aq_mode", NVENC_AQ_DISABLED);
		for (size_t i = 0; i < obs_property_list_item_count(aq); i++) {
			if (obs_property_list_item_int(aq, i) == NVENC_AQ_TEMPORAL)
				obs_property_list_item_disable(aq, i, !caps->temporal_aq);
		}
		if (obs_data_get_int(settings, "aq_mode") == NVENC_AQ_SPATIAL) {
			int strength = (int)obs_data_get_int(settings, "aq_strength");
			if (strength < 1)
				strength = 1;
			if (strength > 15)
				strength = 15;
			obs_data_set_int(settings, "aq_strength", strength);
		}
	}

	obs_property_t *bframes = obs_properties_get(props, "bf");
	if (bframes) {
		if (codec == CODEC_AV1) {
			for (size_t i = 0; i < obs_property_list_item_count(bframes); i++) {
				const int value = (int)obs_property_list_item_int(bframes, i);
				const bool device_supported = value <= caps->bframes;
				const bool mode_supported =
					!hierarchical || nvenc_av1_hierarchical_bframes_valid(value, caps->bframes);
				obs_property_list_item_disable(bframes, i, !device_supported || !mode_supported);
			}
		} else {
			obs_property_int_set_limits(bframes, 0, max(0, caps->bframes), 1);
		}
		/* B-frame structure is fixed for the lifetime of an active encoder. */
		set_property_enabled(props, "bf", !uhq && !lossless);
	}

	obs_property_t *bref = obs_properties_get(props, "bframe_ref_mode");
	if (bref) {
		set_property_enabled(props, "bframe_ref_mode",
				     !uhq && !lossless && effective_bframes > 0 && caps->bref_modes != 0);
		set_int_list_item_disabled(props, "bframe_ref_mode", NV_ENC_BFRAME_REF_MODE_EACH,
					   !(caps->bref_modes & NV_ENC_BFRAME_REF_MODE_EACH));
		set_int_list_item_disabled(props, "bframe_ref_mode", NV_ENC_BFRAME_REF_MODE_MIDDLE,
					   !(caps->bref_modes & NV_ENC_BFRAME_REF_MODE_MIDDLE));
#ifdef NVENC_13_1_OR_LATER
		set_int_list_item_disabled(props, "bframe_ref_mode", NV_ENC_BFRAME_REF_MODE_HIERARCHICAL,
					   codec != CODEC_AV1 ||
					   !(caps->bref_modes & NV_ENC_BFRAME_REF_MODE_HIERARCHICAL) ||
					   !nvenc_av1_hierarchical_bframes_valid(effective_bframes, caps->bframes));
#endif
	}

	/*
	 * A disabled reference selector is otherwise ambiguous: the reason may be
	 * zero B-frames, an unsupported hardware capability, or a preset-owned
	 * reference structure. Keep the explanation adjacent to the control.
	 */
	obs_property_t *bref_state = obs_properties_get(props, "bframe_ref_mode_state");
	if (bref_state) {
		const char *state_message = NULL;
		if (!lossless) {
			if (uhq) {
				state_message = "BframeRefMode.State.UHQ";
			} else if (!caps->bref_modes) {
				state_message = "BframeRefMode.State.Unsupported";
			} else if (effective_bframes <= 0) {
				state_message = caps->bframes > 0 ? "BframeRefMode.State.RequiresBFrames"
									 : "BframeRefMode.State.NoBFrames";
			}
		}
		obs_property_set_visible(bref_state, state_message != NULL);
		if (state_message)
			obs_property_set_description(bref_state, obs_module_text(state_message));
	}

	/* AV1 hierarchical references require single-pass and, when lookahead is
	 * enabled, level 0. Correct stale profile values and disable the choices
	 * that would otherwise fail encoder initialisation. */
	if (hierarchical) {
		if (strcmp(obs_data_get_string(settings, "multipass"), "disabled") != 0)
			obs_data_set_string(settings, "multipass", "disabled");
		set_property_enabled(props, "multipass", false);
		set_string_list_item_disabled(props, "multipass", "qres", true);
		set_string_list_item_disabled(props, "multipass", "fullres", true);

		if (obs_data_get_bool(settings, "lookahead") &&
		    obs_data_get_int(settings, "lookahead_level") != NV_ENC_LOOKAHEAD_LEVEL_0)
			obs_data_set_int(settings, "lookahead_level", NV_ENC_LOOKAHEAD_LEVEL_0);
	}

	obs_property_t *multipass = obs_properties_get(props, "multipass");
	if (multipass)
		set_property_enabled(props, "multipass", !lossless && !hierarchical);

	const bool split_driver_healthy = !has_broken_split_encoding();
	const bool split_supported = split_driver_healthy && caps->engines > 1 &&
				     is_codec_supported_for_device(CODEC_AV1, device);
#ifdef NVENC_12_1_OR_LATER
	int selected_split_mode = (int)obs_data_get_int(settings, "split_encode");
	bool selected_split_mode_valid =
		selected_split_mode == NV_ENC_SPLIT_DISABLE_MODE ||
		(selected_split_mode == NV_ENC_SPLIT_AUTO_MODE && split_driver_healthy) ||
		(split_supported &&
		 nvenc_split_mode_engine_count_valid(selected_split_mode, caps->engines));
	if (hierarchical && !nvenc_av1_hierarchical_split_mode_valid(selected_split_mode))
		selected_split_mode_valid = false;
	if (!selected_split_mode_valid)
		selected_split_mode = NV_ENC_SPLIT_DISABLE_MODE;
	/* Preserve the user's split preference while iterative mode temporarily
	 * locks this control. initialize_params() selects a safe effective mode
	 * based on the frame height without overwriting the saved preference. */
	obs_data_set_int(settings, "split_encode", selected_split_mode);
#endif

	obs_property_t *split = obs_properties_get(props, "split_encode");
	if (split) {
#ifdef NVENC_12_1_OR_LATER
		/* Hierarchical AV1 permits Auto or Disabled split mode; only forced
		 * split modes are unavailable. Iterative encoding locks the control. */
		set_property_enabled(props, "split_encode", !iterative);
		/* AUTO is valid with one encoder or without split-capable hardware: it
		 * simply does not activate implicit splitting in those configurations. */
		set_int_list_item_disabled(props, "split_encode", NV_ENC_SPLIT_AUTO_MODE,
				   !split_driver_healthy);
		set_int_list_item_disabled(props, "split_encode", NV_ENC_SPLIT_AUTO_FORCED_MODE,
				   !split_supported || hierarchical);
		set_int_list_item_disabled(props, "split_encode", NV_ENC_SPLIT_TWO_FORCED_MODE,
				   !split_supported || hierarchical);
		/* SDK explicitly falls back to the available NVENC count when fewer
		 * engines exist than the requested strip count. */
		set_int_list_item_disabled(props, "split_encode", NV_ENC_SPLIT_THREE_FORCED_MODE,
					   !split_supported || hierarchical);
#ifdef NVENC_13_0_OR_LATER
		set_int_list_item_disabled(props, "split_encode", NV_ENC_SPLIT_FOUR_FORCED_MODE,
					   !split_supported || hierarchical);
#endif
#else
		set_property_enabled(props, "split_encode", false);
#endif
	}
}
/* Use modified_callback2 so every UI callback reapplies the selected GPU's
 * constraints after its own visibility/enabled-state changes. */
static const enum codec_type property_codec_contexts[] = {CODEC_H264, CODEC_HEVC, CODEC_AV1};

typedef bool (*nvenc_property_modified_t)(obs_properties_t *, obs_property_t *, obs_data_t *);

static bool nvenc_device_modified(void *priv, obs_properties_t *props, obs_property_t *property,
				  obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	const enum codec_type codec = *(const enum codec_type *)priv;

	/* Clear a stale H.264 iterative setting before any generic callback
	 * (including iterative_modified via rate_control_modified) reads it. */
	nvenc_sanitize_settings_iterative(codec, settings);

	/*
	 * A previous GPU selection may have disabled every codec control. Reset
	 * those enable states before reapplying the current rate-control/tuning
	 * constraints and the newly selected device's capability limits.
	 */
	for (size_t i = 0; i < sizeof(nvenc_codec_properties) / sizeof(nvenc_codec_properties[0]); i++)
		set_property_enabled(props, nvenc_codec_properties[i], true);

	rate_control_modified(props, NULL, settings);
	apply_device_caps_to_properties(props, settings, codec);
	return true;
}

static bool nvenc_modified_with_device_caps(void *priv, obs_properties_t *props, obs_property_t *property,
					    obs_data_t *settings, nvenc_property_modified_t callback)
{
	const enum codec_type codec = *(const enum codec_type *)priv;
	nvenc_sanitize_settings_iterative(codec, settings);
	const bool refresh = callback(props, property, settings);
	apply_device_caps_to_properties(props, settings, codec);
	return refresh;
}

static bool rate_control_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
					 obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, rate_control_modified);
}

static bool tuning_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
				   obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, tuning_modified);
}

static bool preset_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	return tuning_modified(props, property, settings);
}

static bool preset_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
				   obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, preset_modified);
}

static bool iterative_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
				      obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, iterative_modified);
}

static bool lookahead_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
				      obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, lookahead_modified);
}

static bool aq_mode_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
				    obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, aq_mode_modified);
}

static bool bframes_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
				    obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, bframes_modified);
}

static bool bframe_ref_mode_modified(obs_properties_t *props, obs_property_t *property,
				    obs_data_t *settings)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);

	/* The current UI mode supersedes a migrated legacy frameIntervalP value.
	 * Otherwise the hidden legacy override could disagree with the displayed
	 * B-frame count and make the visible hierarchical constraints misleading. */
	obs_data_set_int(settings, "frame_interval_p_override", -1);
	return true;
}

static bool bframe_ref_mode_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
					    obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, bframe_ref_mode_modified);
}

static bool split_encode_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	UNUSED_PARAMETER(settings);
	return true;
}

static bool split_encode_modified_device(void *priv, obs_properties_t *props, obs_property_t *property,
					 obs_data_t *settings)
{
	return nvenc_modified_with_device_caps(priv, props, property, settings, split_encode_modified);
}

obs_properties_t *nvenc_properties_internal(enum codec_type codec, obs_data_t *settings)
{
	nvenc_sanitize_settings_iterative(codec, settings);

	obs_properties_t *props = obs_properties_create();
	obs_property_t *p;

	struct encoder_caps union_caps = nvenc_property_union_caps(codec);
	struct encoder_caps *caps = &union_caps;

	p = obs_properties_add_list(props, "rate_control", obs_module_text("RateControl"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("CBR"), "CBR");
	obs_property_list_add_string(p, obs_module_text("CQP"), "CQP");
	obs_property_list_add_string(p, obs_module_text("VBR"), "VBR");
	obs_property_list_add_string(p, obs_module_text("CQVBR"), "CQVBR");
	if (caps->lossless) {
		obs_property_list_add_string(p, obs_module_text("Lossless"), "lossless");
	}

	obs_property_set_long_description(p, obs_module_text("RateControl.ToolTip"));
	obs_property_set_modified_callback2(p, rate_control_modified_device, (void *)&property_codec_contexts[codec]);

	p = obs_properties_add_float(props, "bitrate_mibs", obs_module_text("Bitrate"), (double)50000.0 / 8388608.0,
				     (double)UINT32_MAX / 8388608.0, 0.001);
	obs_property_float_set_suffix(p, " MiB/s");
	obs_property_set_long_description(p, obs_module_text("Bitrate.ToolTip"));

	p = obs_properties_add_int(props, "target_quality", obs_module_text("TargetQuality"), 1,
				   codec == CODEC_AV1 ? 63 : 51, 1);
	obs_property_set_long_description(p, obs_module_text("TargetQuality.ToolTip"));

	p = obs_properties_add_float(props, "max_bitrate_mibs", obs_module_text("MaxBitrate"), 0.0,
				     (double)UINT32_MAX / 1000000.0, 0.001);
	obs_property_float_set_suffix(p, " MiB/s");
	obs_property_set_long_description(p, obs_module_text("MaxBitrate.ToolTip"));

	/* AV1 uses 0-255 instead of 0-51 for QP, and most implementations just
	 * multiply the value by 4 to keep the range smaller. */
	p = obs_properties_add_int(props, "cqp", obs_module_text("CQP"), 1, codec == CODEC_AV1 ? 63 : 51, 1);
	obs_property_set_long_description(p, obs_module_text("CQP.ToolTip"));

	p = obs_properties_add_int(props, "keyint_sec", obs_module_text("KeyframeIntervalSec"), 0, 10, 1);
	obs_property_int_set_suffix(p, " s");
	obs_property_set_long_description(p, obs_module_text("KeyframeIntervalSec.ToolTip"));

	p = obs_properties_add_list(props, "preset", obs_module_text("Preset"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_set_modified_callback2(p, preset_modified_device, (void *)&property_codec_contexts[codec]);

#define add_preset(val) obs_property_list_add_string(p, obs_module_text("Preset." val), val)

	add_preset("p1");
	add_preset("p2");
	add_preset("p3");
	add_preset("p4");
	add_preset("p5");
	add_preset("p6");
	add_preset("p7");
	obs_property_set_long_description(p, obs_module_text("Preset.ToolTip"));
#undef add_preset

	p = obs_properties_add_list(props, "tune", obs_module_text("Tuning"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_set_modified_callback2(p, tuning_modified_device, (void *)&property_codec_contexts[codec]);

#define add_tune(val) obs_property_list_add_string(p, obs_module_text("Tuning." val), val)
	/* UHQ tuning is supported only for HEVC and AV1 on Turing or later. */
	if (caps->uhq && (codec == CODEC_HEVC || codec == CODEC_AV1))
		add_tune("uhq");
	obs_property_set_long_description(p, obs_module_text("Tuning.ToolTip"));

	add_tune("hq");
	add_tune("ll");
	add_tune("ull");
#undef add_tune

	if (nvenc_codec_supports_iterative(codec) && caps->iterative_encoding && caps->recon_output) {
		p = obs_properties_add_bool(props, "iterative_encoding", obs_module_text("IterativeEncoding"));
		obs_property_set_long_description(p, obs_module_text("IterativeEncoding.ToolTip"));
		obs_property_set_modified_callback2(p, iterative_modified_device, (void *)&property_codec_contexts[codec]);
		p = obs_properties_add_float(props, "iterative_target_psnr", obs_module_text("IterativeTargetPSNR"),
					     25.0, 55.0, 0.1);
		obs_property_float_set_suffix(p, " dB");
		obs_property_set_long_description(p, obs_module_text("IterativeTargetPSNR.ToolTip"));
		p = obs_properties_add_int(props, "iterative_max_iterations", obs_module_text("IterativeMaxIterations"), 2,
					   codec == CODEC_AV1 ? 32 : 16, 1);
		obs_property_set_long_description(p, obs_module_text("IterativeMaxIterations.ToolTip"));
	}

	p = obs_properties_add_list(props, "multipass", obs_module_text("Multipass"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(p, obs_module_text("Multipass.ToolTip"));

#define add_multipass(val) obs_property_list_add_string(p, obs_module_text("Multipass." val), val)
	add_multipass("disabled");
	add_multipass("qres");
	add_multipass("fullres");
#undef add_multipass

	p = obs_properties_add_list(props, "profile", obs_module_text("Profile"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);

#define add_profile(val) obs_property_list_add_string(p, val, val)
	if (codec == CODEC_HEVC) {
		if (nvenc_profile_mask_supports(caps->profile_mask, NVENC_PROFILE_MAIN10))
			add_profile("main10");
		if (nvenc_profile_mask_supports(caps->profile_mask, NVENC_PROFILE_MAIN))
			add_profile("main");
	} else if (codec == CODEC_AV1) {
		if (nvenc_profile_mask_supports(caps->profile_mask, NVENC_PROFILE_MAIN))
			add_profile("main");
	} else {
		if (nvenc_profile_mask_supports(caps->profile_mask, NVENC_PROFILE_HIGH10))
			add_profile("high10");
		if (nvenc_profile_mask_supports(caps->profile_mask, NVENC_PROFILE_HIGH))
			add_profile("high");
		if (nvenc_profile_mask_supports(caps->profile_mask, NVENC_PROFILE_MAIN))
			add_profile("main");
		if (nvenc_profile_mask_supports(caps->profile_mask, NVENC_PROFILE_BASELINE))
			add_profile("baseline");
	}
	obs_property_set_long_description(p, obs_module_text("Profile.ToolTip"));
#undef add_profile

	if (caps->lookahead) {
		p = obs_properties_add_bool(props, "lookahead", obs_module_text("LookAhead"));
		obs_property_set_long_description(p, obs_module_text("LookAhead.ToolTip"));
		obs_property_set_modified_callback2(p, lookahead_modified_device, (void *)&property_codec_contexts[codec]);

		p = obs_properties_add_int(props, "lookahead_depth", obs_module_text("LookAheadDepth"), 1,
					   31, 1);
		obs_property_int_set_suffix(p, " frames");
		obs_property_set_visible(p, false);
		obs_property_set_long_description(p, obs_module_text("LookAheadDepth.ToolTip"));

		p = obs_properties_add_list(props, "lookahead_level", obs_module_text("LookAheadLevel"),
					    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(p, obs_module_text("LookAheadLevel.0"), NV_ENC_LOOKAHEAD_LEVEL_0);
		if (caps->lookahead_level >= NV_ENC_LOOKAHEAD_LEVEL_1)
			obs_property_list_add_int(p, obs_module_text("LookAheadLevel.1"), NV_ENC_LOOKAHEAD_LEVEL_1);
		if (caps->lookahead_level >= NV_ENC_LOOKAHEAD_LEVEL_2)
			obs_property_list_add_int(p, obs_module_text("LookAheadLevel.2"), NV_ENC_LOOKAHEAD_LEVEL_2);
		if (caps->lookahead_level >= NV_ENC_LOOKAHEAD_LEVEL_3)
			obs_property_list_add_int(p, obs_module_text("LookAheadLevel.3"), NV_ENC_LOOKAHEAD_LEVEL_3);
		obs_property_set_visible(p, false);
		obs_property_set_long_description(p, obs_module_text("LookAheadLevel.ToolTip"));
	}

	p = obs_properties_add_list(props, "aq_mode", obs_module_text("AQMode"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(p, obs_module_text("AQMode.Disabled"), NVENC_AQ_DISABLED);
	obs_property_list_add_int(p, obs_module_text("AQMode.Spatial"), NVENC_AQ_SPATIAL);
	if (caps->temporal_aq)
		obs_property_list_add_int(p, obs_module_text("AQMode.Temporal"), NVENC_AQ_TEMPORAL);
	obs_property_set_long_description(p, obs_module_text("AQMode.ToolTip"));
	obs_property_set_modified_callback2(p, aq_mode_modified_device, (void *)&property_codec_contexts[codec]);

	p = obs_properties_add_int(props, "aq_strength", obs_module_text("AQStrength"), 1, 15, 1);
	obs_property_int_set_suffix(p, " / 15");
	obs_property_set_long_description(p, obs_module_text("AQStrength.ToolTip"));
	obs_property_set_visible(p, false);

	if (caps->temporal_filter) {
		p = obs_properties_add_bool(props, "temporal_filter", obs_module_text("TemporalFilter"));
		obs_property_set_long_description(p, obs_module_text("TemporalFilter.ToolTip"));
		obs_property_set_modified_callback2(p, lookahead_modified_device, (void *)&property_codec_contexts[codec]);
	}

	if (num_encoder_devices() > 1) {
		p = obs_properties_add_int(props, "device", obs_module_text("GPU"), -1, num_encoder_devices() - 1, 1);
		obs_property_set_long_description(p, obs_module_text("GPU.ToolTip"));
		obs_property_set_modified_callback2(p, nvenc_device_modified, (void *)&property_codec_contexts[codec]);
	}

	if (caps->bframes > 0) {
		if (codec == CODEC_AV1) {
			p = obs_properties_add_list(props, "bf", obs_module_text("BFrames"), OBS_COMBO_TYPE_LIST,
					    OBS_COMBO_FORMAT_INT);
			for (int value = 0; value <= caps->bframes; value++) {
				char label[16];
				snprintf(label, sizeof(label), "%d", value);
				obs_property_list_add_int(p, label, value);
			}
		} else {
			p = obs_properties_add_int(props, "bf", obs_module_text("BFrames"), 0, caps->bframes, 1);
		}
		obs_property_set_long_description(p, obs_module_text("BFrames.ToolTip"));
		obs_property_set_modified_callback2(p, bframes_modified_device, (void *)&property_codec_contexts[codec]);
	}

	/* H.264 supports this, but seems to cause issues with some decoders,
	 * so restrict it to the custom options field for now. */
	if (codec != CODEC_H264) {
		if (caps->bref_modes) {
			p = obs_properties_add_list(props, "bframe_ref_mode", obs_module_text("BFrameRefMode"),
						    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);

			obs_property_list_add_int(p, obs_module_text("BframeRefMode.Disabled"),
						  NV_ENC_BFRAME_REF_MODE_DISABLED);

			if (caps->bref_modes & NV_ENC_BFRAME_REF_MODE_EACH) {
				obs_property_list_add_int(p, obs_module_text("BframeRefMode.Each"),
							  NV_ENC_BFRAME_REF_MODE_EACH);
			}
			if (caps->bref_modes & NV_ENC_BFRAME_REF_MODE_MIDDLE) {
				obs_property_list_add_int(p, obs_module_text("BframeRefMode.Middle"),
							  NV_ENC_BFRAME_REF_MODE_MIDDLE);
			}
#ifdef NVENC_13_1_OR_LATER
			if (codec == CODEC_AV1 && (caps->bref_modes & NV_ENC_BFRAME_REF_MODE_HIERARCHICAL)) {
				obs_property_list_add_int(p, obs_module_text("BframeRefMode.Hierarchical"),
							  NV_ENC_BFRAME_REF_MODE_HIERARCHICAL);
			}
#endif
			obs_property_set_long_description(p, obs_module_text("BframeRefMode.ToolTip"));
			obs_property_set_modified_callback2(p, bframe_ref_mode_modified_device,
						    (void *)&property_codec_contexts[codec]);
		}

		p = obs_properties_add_text(props, "bframe_ref_mode_state", obs_module_text("BframeRefMode.State"),
				    OBS_TEXT_INFO);
		obs_property_text_set_info_type(p, OBS_TEXT_INFO_NORMAL);
		obs_property_text_set_info_word_wrap(p, true);
		obs_property_set_visible(p, false);
	}

#ifdef NVENC_12_1_OR_LATER
	/* Some older GPUs such as the 1080 Ti have 2 NVENC chips, but do not
	 * support split encoding. Therefore, we check for AV1 support here to
	 * make sure this option is only presented on 40-series and later. */
	if (is_codec_supported(CODEC_AV1) && caps->engines > 1 && !has_broken_split_encoding() &&
	    (codec == CODEC_HEVC || codec == CODEC_AV1)) {
		p = obs_properties_add_list(props, "split_encode", obs_module_text("SplitEncode"), OBS_COMBO_TYPE_LIST,
					    OBS_COMBO_FORMAT_INT);
		obs_property_set_long_description(p, obs_module_text("SplitEncode.ToolTip"));

		obs_property_list_add_int(p, obs_module_text("SplitEncode.Auto"), NV_ENC_SPLIT_AUTO_MODE);
		obs_property_list_add_int(p, obs_module_text("SplitEncode.Disabled"), NV_ENC_SPLIT_DISABLE_MODE);
		obs_property_set_modified_callback2(p, split_encode_modified_device,
					     (void *)&property_codec_contexts[codec]);
		obs_property_list_add_int(p, obs_module_text("SplitEncode.Enabled"), NV_ENC_SPLIT_TWO_FORCED_MODE);
		if (caps->engines > 2) {
			obs_property_list_add_int(p, obs_module_text("SplitEncode.ThreeWay"),
						  NV_ENC_SPLIT_THREE_FORCED_MODE);
		}
#ifdef NVENC_13_0_OR_LATER
		if (caps->engines > 3) {
			obs_property_list_add_int(p, obs_module_text("SplitEncode.FourWay"),
						  NV_ENC_SPLIT_FOUR_FORCED_MODE);
		}
#endif
	}
#endif

	p = obs_properties_add_text(props, "opts", obs_module_text("Opts"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, obs_module_text("Opts.TT"));

	/* Invisible properties */
	p = obs_properties_add_bool(props, "repeat_headers", "repeat_headers");
	obs_property_set_visible(p, false);
	p = obs_properties_add_bool(props, "force_cuda_tex", "force_cuda_tex");
	obs_property_set_visible(p, false);
	p = obs_properties_add_bool(props, "disable_scenecut", "disable_scenecut");
	obs_property_set_visible(p, false);

	/* Reconstruct mode state from persisted settings before applying the
	 * selected device's capability restrictions. */
	if (settings) {
		rate_control_modified(props, NULL, settings);
		apply_device_caps_to_properties(props, settings, codec);
	}

	return props;
}

static obs_properties_t *nvenc_get_properties(void *data, enum codec_type codec)
{
	struct nvenc_data *enc = data;
	obs_data_t *settings = enc ? enc->props.data : NULL;

	if (settings) {
		obs_data_addref(settings);
	} else {
		settings = obs_data_create();
		if (!settings)
			return NULL;
		nvenc_defaults_base(codec, settings);
	}

	obs_properties_t *props = nvenc_properties_internal(codec, settings);
	obs_data_release(settings);
	return props;
}

obs_properties_t *h264_nvenc_properties(void *data)
{
	return nvenc_get_properties(data, CODEC_H264);
}

#ifdef ENABLE_HEVC
obs_properties_t *hevc_nvenc_properties(void *data)
{
	return nvenc_get_properties(data, CODEC_HEVC);
}
#endif

obs_properties_t *av1_nvenc_properties(void *data)
{
	return nvenc_get_properties(data, CODEC_AV1);
}
