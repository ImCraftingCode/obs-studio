/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "obs.h"
#include "obs-internal.h"
#include "util/util_uint64.h"

#include <inttypes.h>

#define encoder_active(encoder) os_atomic_load_bool(&encoder->active)
#define set_encoder_active(encoder, val) os_atomic_set_bool(&encoder->active, val)

#define get_weak(encoder) ((obs_weak_encoder_t *)encoder->context.control)

static void encoder_group_new_reconfigure_request(struct obs_encoder_group *group);
void full_stop(struct obs_encoder *encoder);

static void encoder_set_video(obs_encoder_t *encoder, video_t *video);
static void obs_encoder_shutdown_internal(struct obs_encoder *encoder);

struct obs_encoder_info *find_encoder(const char *id)
{
	for (size_t i = 0; i < obs->encoder_types.num; i++) {
		struct obs_encoder_info *info = obs->encoder_types.array + i;

		if (strcmp(info->id, id) == 0)
			return info;
	}

	return NULL;
}

const char *obs_encoder_get_display_name(const char *id)
{
	struct obs_encoder_info *ei = find_encoder(id);
	return ei ? ei->get_name(ei->type_data) : NULL;
}

obs_module_t *obs_encoder_get_module(const char *id)
{
	obs_module_t *module = obs->first_module;
	while (module) {
		for (size_t i = 0; i < module->encoders.num; i++) {
			if (strcmp(module->encoders.array[i], id) == 0) {
				return module;
			}
		}
		module = module->next;
	}

	module = obs->first_disabled_module;
	while (module) {
		for (size_t i = 0; i < module->encoders.num; i++) {
			if (strcmp(module->encoders.array[i], id) == 0) {
				return module;
			}
		}
		module = module->next;
	}

	return NULL;
}

enum obs_module_load_state obs_encoder_load_state(const char *id)
{
	obs_module_t *module = obs_encoder_get_module(id);
	if (!module) {
		return OBS_MODULE_MISSING;
	}
	return module->load_state;
}

static bool init_encoder(struct obs_encoder *encoder, const char *name, obs_data_t *settings, obs_data_t *hotkey_data)
{
	pthread_mutex_init_value(&encoder->init_mutex);
	pthread_mutex_init_value(&encoder->audio_stats_mutex);
	pthread_mutex_init_value(&encoder->video_stats_mutex);
	pthread_mutex_init_value(&encoder->video_packet_stats_mutex);
	pthread_mutex_init_value(&encoder->callbacks_mutex);
	pthread_mutex_init_value(&encoder->outputs_mutex);
	pthread_mutex_init_value(&encoder->pause.mutex);
	pthread_mutex_init_value(&encoder->roi_mutex);
	os_atomic_set_long(&encoder->failure_stop_generation, -1);

	if (!obs_context_data_init(&encoder->context, OBS_OBJ_TYPE_ENCODER, settings, name, NULL, hotkey_data, false))
		return false;
	if (pthread_mutex_init_recursive(&encoder->init_mutex) != 0)
		return false;
	if (pthread_mutex_init(&encoder->audio_stats_mutex, NULL) != 0)
		return false;
	if (pthread_mutex_init(&encoder->video_stats_mutex, NULL) != 0)
		return false;
	encoder->video_stats_mutex_initialized = true;
	if (pthread_mutex_init(&encoder->video_packet_stats_mutex, NULL) != 0)
		return false;
	encoder->video_packet_stats_mutex_initialized = true;
	if (pthread_mutex_init_recursive(&encoder->callbacks_mutex) != 0)
		return false;
	if (pthread_mutex_init(&encoder->outputs_mutex, NULL) != 0)
		return false;
	if (pthread_mutex_init(&encoder->pause.mutex, NULL) != 0)
		return false;
	if (pthread_mutex_init(&encoder->roi_mutex, NULL) != 0)
		return false;

	if (encoder->orig_info.get_defaults) {
		encoder->orig_info.get_defaults(encoder->context.settings);
	}
	if (encoder->orig_info.get_defaults2) {
		encoder->orig_info.get_defaults2(encoder->context.settings, encoder->orig_info.type_data);
	}

	return true;
}

static struct obs_encoder *create_encoder(const char *id, enum obs_encoder_type type, const char *name,
					  obs_data_t *settings, size_t mixer_idx, obs_data_t *hotkey_data)
{
	struct obs_encoder *encoder;
	struct obs_encoder_info *ei = find_encoder(id);
	bool success;

	if (ei && ei->type != type)
		return NULL;

	encoder = bzalloc(sizeof(struct obs_encoder));
	encoder->mixer_idx = mixer_idx;

	if (!ei) {
		blog(LOG_ERROR, "Encoder ID '%s' not found", id);

		encoder->info.id = bstrdup(id);
		encoder->info.type = type;
		encoder->owns_info_id = true;
		encoder->orig_info = encoder->info;
	} else {
		encoder->info = *ei;
		encoder->orig_info = *ei;
	}

	success = init_encoder(encoder, name, settings, hotkey_data);
	if (!success) {
		blog(LOG_ERROR, "creating encoder '%s' (%s) failed", name, id);
		obs_encoder_destroy(encoder);
		return NULL;
	}

	obs_context_init_control(&encoder->context, encoder, (obs_destroy_cb)obs_encoder_destroy);
	obs_context_data_insert(&encoder->context, &obs->data.encoders_mutex, &obs->data.first_encoder);

	if (type == OBS_ENCODER_VIDEO) {
		encoder->frame_rate_divisor = 1;
	}

	blog(LOG_DEBUG, "encoder '%s' (%s) created", name, id);

	if (ei && ei->caps & OBS_ENCODER_CAP_DEPRECATED) {
		blog(LOG_WARNING, "Encoder ID '%s' is deprecated and may be removed in a future version.", id);
	}

	return encoder;
}

obs_encoder_t *obs_video_encoder_create(const char *id, const char *name, obs_data_t *settings, obs_data_t *hotkey_data)
{
	if (!name || !id)
		return NULL;
	return create_encoder(id, OBS_ENCODER_VIDEO, name, settings, 0, hotkey_data);
}

obs_encoder_t *obs_audio_encoder_create(const char *id, const char *name, obs_data_t *settings, size_t mixer_idx,
					obs_data_t *hotkey_data)
{
	if (!name || !id)
		return NULL;
	return create_encoder(id, OBS_ENCODER_AUDIO, name, settings, mixer_idx, hotkey_data);
}

static void receive_video(void *param, struct video_data *frame);
static void receive_video_failure(void *param);
static void receive_audio(void *param, size_t mix_idx, struct audio_data *data);

static inline void get_audio_info(const struct obs_encoder *encoder, struct audio_convert_info *info)
{
	const struct audio_output_info *aoi;
	aoi = audio_output_get_info(encoder->media);

	if (info->format == AUDIO_FORMAT_UNKNOWN)
		info->format = aoi->format;
	if (!info->samples_per_sec)
		info->samples_per_sec = aoi->samples_per_sec;
	if (info->speakers == SPEAKERS_UNKNOWN)
		info->speakers = aoi->speakers;

	if (encoder->info.get_audio_info)
		encoder->info.get_audio_info(encoder->context.data, info);
}

static inline void get_video_info(struct obs_encoder *encoder, struct video_scale_info *info)
{
	const struct video_output_info *voi;
	voi = video_output_get_info(encoder->media);

	info->format = voi->format;
	info->colorspace = voi->colorspace;
	info->range = voi->range;
	info->width = obs_encoder_get_width(encoder);
	info->height = obs_encoder_get_height(encoder);

	if (encoder->info.get_video_info)
		encoder->info.get_video_info(encoder->context.data, info);

	/**
	 * Prevent video output from performing an actual scale. If GPU scaling is
	 * enabled, the voi will contain the scaled size. Therefore, GPU scaling
	 * takes priority over self-scaling functionality.
	 */
	if ((encoder->info.caps & OBS_ENCODER_CAP_SCALING) != 0) {
		info->width = voi->width;
		info->height = voi->height;
	}
}

static uint64_t audio_buffered_samples(const struct obs_encoder *encoder)
{
	if (!encoder || !encoder->blocksize || !encoder->planes)
		return 0;
	return encoder->audio_input_buffer[0].size / encoder->blocksize;
}

static void audio_stats_reset_internal(struct obs_encoder *encoder)
{
	const uint64_t buffered = audio_buffered_samples(encoder);
	pthread_mutex_lock(&encoder->audio_stats_mutex);
	memset(&encoder->audio_stats, 0, sizeof(encoder->audio_stats));
	encoder->audio_stats.buffered_samples = buffered;
	encoder->audio_stats.peak_buffered_samples = buffered;
	pthread_mutex_unlock(&encoder->audio_stats_mutex);
}

static void audio_stats_record_stop_buffer(struct obs_encoder *encoder)
{
	const uint64_t trailing = audio_buffered_samples(encoder);
	pthread_mutex_lock(&encoder->audio_stats_mutex);
	encoder->audio_stats.buffered_samples = trailing;
	encoder->audio_stats.trailing_samples_on_stop = trailing;
	if (trailing > encoder->audio_stats.peak_buffered_samples)
		encoder->audio_stats.peak_buffered_samples = trailing;
	pthread_mutex_unlock(&encoder->audio_stats_mutex);
}

static void log_audio_pipeline_stats(obs_encoder_t *encoder);

static inline bool gpu_encode_available(const struct obs_encoder *encoder)
{
	struct obs_core_video_mix *video = get_mix_for_video(encoder->media);
	if (!video)
		return false;
	return (encoder->info.caps & OBS_ENCODER_CAP_PASS_TEXTURE) != 0 &&
	       (video->using_p010_tex || video->using_nv12_tex);
}

/**
 * GPU based rescaling is currently implemented via core video mixes,
 * i.e. a core mix with matching width/height/format/colorspace/range
 * will be created if it doesn't exist already to generate encoder
 * input
 */
static void maybe_set_up_gpu_rescale(struct obs_encoder *encoder)
{
	struct obs_core_video_mix *mix, *current_mix;
	bool create_mix = true;
	struct obs_video_info ovi;
	const struct video_output_info *info;
	uint32_t width;
	uint32_t height;
	enum video_format format;
	enum video_colorspace space;
	enum video_range_type range;

	if (!encoder->media)
		return;
	if (encoder->gpu_scale_type == OBS_SCALE_DISABLE)
		return;
	if (!encoder->scaled_height && !encoder->scaled_width && encoder->preferred_format == VIDEO_FORMAT_NONE &&
	    encoder->preferred_space == VIDEO_CS_DEFAULT && encoder->preferred_range == VIDEO_RANGE_DEFAULT)
		return;

	info = video_output_get_info(encoder->media);
	width = encoder->scaled_width ? encoder->scaled_width : info->width;
	height = encoder->scaled_height ? encoder->scaled_height : info->height;
	format = encoder->preferred_format != VIDEO_FORMAT_NONE ? encoder->preferred_format : info->format;
	space = encoder->preferred_space != VIDEO_CS_DEFAULT ? encoder->preferred_space : info->colorspace;
	range = encoder->preferred_range != VIDEO_RANGE_DEFAULT ? encoder->preferred_range : info->range;

	current_mix = get_mix_for_video(encoder->media);
	if (!current_mix)
		return;

	/* Store original video_t so it can be restored if scaling is disabled. */
	if (!current_mix->encoder_only_mix)
		encoder->original_video = encoder->media;

	pthread_mutex_lock(&obs->video.mixes_mutex);
	for (size_t i = 0; i < obs->video.mixes.num; i++) {
		struct obs_core_video_mix *current = obs->video.mixes.array[i];
		const struct video_output_info *voi = video_output_get_info(current->video);
		if (current_mix->view != current->view)
			continue;

		if (current->ovi.scale_type != encoder->gpu_scale_type)
			continue;

		if (voi->width != width || voi->height != height)
			continue;

		if (voi->format != format || voi->colorspace != space || voi->range != range)
			continue;

		current->encoder_refs += 1;
		obs_encoder_set_video(encoder, current->video);
		create_mix = false;
		break;
	}

	pthread_mutex_unlock(&obs->video.mixes_mutex);

	if (!create_mix)
		return;

	ovi = current_mix->ovi;

	ovi.output_format = format;
	ovi.colorspace = space;
	ovi.range = range;

	ovi.output_height = height;
	ovi.output_width = width;
	ovi.scale_type = encoder->gpu_scale_type;

	ovi.gpu_conversion = true;

	mix = obs_create_video_mix(&ovi);
	if (!mix)
		return;

	mix->encoder_only_mix = true;
	mix->encoder_refs = 1;
	mix->view = current_mix->view;

	pthread_mutex_lock(&obs->video.mixes_mutex);

	// double check that nobody else added a matching mix while we've created our mix
	for (size_t i = 0; i < obs->video.mixes.num; i++) {
		struct obs_core_video_mix *current = obs->video.mixes.array[i];
		const struct video_output_info *voi = video_output_get_info(current->video);
		if (current->view != current_mix->view)
			continue;

		if (current->ovi.scale_type != encoder->gpu_scale_type)
			continue;

		if (voi->width != width || voi->height != height)
			continue;

		if (voi->format != format || voi->colorspace != space || voi->range != range)
			continue;

		obs_encoder_set_video(encoder, current->video);
		create_mix = false;
		break;
	}

	if (!create_mix) {
		/* A temporary mix can still own a retained GPU dispatcher/resource set.
		 * Keep it registered so a later backend cleanup retry can find it. */
		if (!obs_free_video_mix(mix))
			da_push_back(obs->video.mixes, &mix);
	} else {
		da_push_back(obs->video.mixes, &mix);
		obs_encoder_set_video(encoder, mix->video);
	}

	pthread_mutex_unlock(&obs->video.mixes_mutex);
}

static int gcd(int a, int b)
{
	if (a < b) {
		int temp = a;
		a = b;
		b = temp;
	}

	int remainder = a % b;
	if (!remainder)
		return b;

	return gcd(b, remainder);
}

static int lcm(int a, int b)
{
	return (a / gcd(a, b)) * b;
}

static bool add_connection(struct obs_encoder *encoder)
{
	bool gpu_texture_encoder = false;

	/* A GPU worker may report its first failure immediately after activation.
	 * Publish the connection generation before it can receive any frames. */
	os_atomic_inc_long(&encoder->connection_generation);

	if (encoder->info.type == OBS_ENCODER_AUDIO) {
		struct audio_convert_info audio_info = {0};
		get_audio_info(encoder, &audio_info);

		audio_stats_reset_internal(encoder);
		audio_output_connect(encoder->media, encoder->mixer_idx, &audio_info, receive_audio, encoder);
	} else {
		struct video_scale_info info = {0};
		get_video_info(encoder, &info);

		if (gpu_encode_available(encoder)) {
			if (!start_gpu_encode(encoder))
				return false;
			gpu_texture_encoder = true;
		} else {
			start_raw_video(encoder->media, &info, encoder->frame_rate_divisor, receive_video,
					receive_video_failure, encoder);
		}
	}

	if (encoder->encoder_group) {
		pthread_mutex_lock(&encoder->encoder_group->mutex);
		if (encoder->encoder_group->frame_rate_divisors_lcm == 0)
			encoder->encoder_group->frame_rate_divisors_lcm = 1;

		/* The Least Common Multiple (LCM) of all frame rate divisors determines the alignment boundary
		 * for group reconfiguration. When DBR triggers a bitrate change via obs_encoder_update, all
		 * encoders in the group must reconfigure on the same frame to produce synchronized keyframes.
		 * The LCM gives the next PTS where all encoders will have a frame simultaneously (e.g., if one
		 * encoder runs at 60fps and another at 30fps, reconfiguration can only occur on every 2nd frame
		 * of the 60fps encoder).
		 */
		encoder->encoder_group->frame_rate_divisors_lcm =
			lcm(encoder->encoder_group->frame_rate_divisors_lcm, encoder->frame_rate_divisor);

		encoder->encoder_group->num_encoders_started += 1;
		bool ready = encoder->encoder_group->num_encoders_started >= encoder->encoder_group->encoders.num;
		pthread_mutex_unlock(&encoder->encoder_group->mutex);
		if (ready)
			add_ready_encoder_group(encoder);
	}

	set_encoder_active(encoder, true);

	/* Registration alone must not enable producer frames. This activation is
	 * deliberately last, after the connection generation, group membership
	 * and encoder active state are all visible to the worker. */
	if (gpu_texture_encoder)
		activate_gpu_encode(encoder);

	return true;
}

void obs_encoder_group_actually_destroy(obs_encoder_group_t *group);
static void remove_connection(struct obs_encoder *encoder, bool shutdown)
{
	if (encoder->info.type == OBS_ENCODER_AUDIO) {
		audio_output_disconnect(encoder->media, encoder->mixer_idx, receive_audio, encoder);
	} else {
		if (gpu_encode_available(encoder)) {
			stop_gpu_encode(encoder);
		} else {
			stop_raw_video(encoder->media, receive_video, encoder);
		}
	}

	if (encoder->encoder_group) {
		struct obs_encoder_group *group = encoder->encoder_group;
		pthread_mutex_lock(&group->mutex);
		if (--group->num_encoders_started == 0) {
			group->start_timestamp = 0;
			group->frame_rate_divisors_lcm = 1;

			group->reconfigure_request = 0;
			group->next_pts = 0;
			group->encoders_reconfigured = 0;
			group->encoders_updated_next_pts = 0;
			group->reconfigure_again = false;
		} else {
			/* Membership changed while the group remains active. Restart the
			 * alignment barrier for the encoders that are still connected. */
			group->frame_rate_divisors_lcm = 1;
			if (group->reconfigure_request) {
				group->encoders_updated_next_pts = 0;
				group->encoders_reconfigured = 0;
			}
			for (size_t i = 0; i < group->encoders.num; i++) {
				struct obs_encoder *member = group->encoders.array[i];
				if (member == encoder || !encoder_active(member))
					continue;

				group->frame_rate_divisors_lcm =
					lcm(group->frame_rate_divisors_lcm, member->frame_rate_divisor);

				/* These counters represent acknowledgements from active
				 * members, not the group's full configured membership. */
				if (group->reconfigure_request) {
					if (member->last_reconfigure_request == group->reconfigure_request)
						group->encoders_updated_next_pts++;
					if (member->last_handled_reconfigure_request == group->reconfigure_request)
						group->encoders_reconfigured++;
				}
			}
		}
		pthread_mutex_unlock(&group->mutex);
	}

	/* obs_encoder_shutdown locks init_mutex, so don't call it on encode
	 * errors, otherwise you can get a deadlock with outputs when they end
	 * data capture, which will lock init_mutex and the video callback
	 * mutex in the reverse order.  instead, call shutdown before starting
	 * up again */
	if (shutdown)
		obs_encoder_shutdown(encoder);
	encoder->initialized = false;

	set_encoder_active(encoder, false);
}

static inline void free_audio_buffers(struct obs_encoder *encoder)
{
	for (size_t i = 0; i < MAX_AV_PLANES; i++) {
		deque_free(&encoder->audio_input_buffer[i]);
		bfree(encoder->audio_output_buffer[i]);
		encoder->audio_output_buffer[i] = NULL;
	}
}

void obs_encoder_destroy(obs_encoder_t *encoder)
{
	if (encoder) {
		pthread_mutex_lock(&encoder->outputs_mutex);
		for (size_t i = 0; i < encoder->outputs.num; i++) {
			struct obs_output *output = encoder->outputs.array[i];
			// This happens while the output is still "active", so
			// remove without checking active
			obs_output_remove_encoder_internal(output, encoder);
		}
		da_free(encoder->outputs);
		pthread_mutex_unlock(&encoder->outputs_mutex);

		blog(LOG_DEBUG, "encoder '%s' destroyed", encoder->context.name);

		obs_encoder_set_group(encoder, NULL);

		free_audio_buffers(encoder);

		void *context_data = NULL;
		struct obs_encoder_info context_info = {0};
		if (encoder->video_stats_mutex_initialized) {
			pthread_mutex_lock(&encoder->video_stats_mutex);
			context_data = encoder->context.data;
			context_info = encoder->info;
			encoder->video_stats_data = NULL;
			encoder->video_stats_callback = NULL;
			pthread_mutex_unlock(&encoder->video_stats_mutex);
		} else {
			context_data = encoder->context.data;
			context_info = encoder->info;
		}
		/* Keep context.data intact throughout the plugin destroy callback. */
		if (context_data && context_info.destroy)
			context_info.destroy(context_data);
		if (encoder->video_stats_mutex_initialized) {
			pthread_mutex_lock(&encoder->video_stats_mutex);
			encoder->context.data = NULL;
			pthread_mutex_unlock(&encoder->video_stats_mutex);
		} else {
			encoder->context.data = NULL;
		}
		da_free(encoder->callbacks);
		da_free(encoder->roi);
		da_free(encoder->encoder_packet_times);
		pthread_mutex_destroy(&encoder->init_mutex);
		pthread_mutex_destroy(&encoder->audio_stats_mutex);
		if (encoder->video_stats_mutex_initialized)
			pthread_mutex_destroy(&encoder->video_stats_mutex);
		if (encoder->video_packet_stats_mutex_initialized)
			pthread_mutex_destroy(&encoder->video_packet_stats_mutex);
		pthread_mutex_destroy(&encoder->callbacks_mutex);
		pthread_mutex_destroy(&encoder->outputs_mutex);
		pthread_mutex_destroy(&encoder->pause.mutex);
		pthread_mutex_destroy(&encoder->roi_mutex);
		obs_context_data_free(&encoder->context);
		if (encoder->owns_info_id)
			bfree((void *)encoder->info.id);
		if (encoder->last_error_message)
			bfree(encoder->last_error_message);
		if (encoder->fps_override)
			video_output_free_frame_rate_divisor(encoder->fps_override);
		bfree(encoder);
	}
}

const char *obs_encoder_get_name(const obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_encoder_get_name") ? encoder->context.name : NULL;
}

void obs_encoder_set_name(obs_encoder_t *encoder, const char *name)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_name"))
		return;

	if (name && *name && strcmp(name, encoder->context.name) != 0)
		obs_context_data_setname(&encoder->context, name);
}

static inline obs_data_t *get_defaults(const struct obs_encoder_info *info)
{
	obs_data_t *settings = obs_data_create();
	if (info->get_defaults) {
		info->get_defaults(settings);
	}
	if (info->get_defaults2) {
		info->get_defaults2(settings, info->type_data);
	}
	return settings;
}

obs_data_t *obs_encoder_defaults(const char *id)
{
	const struct obs_encoder_info *info = find_encoder(id);
	return (info) ? get_defaults(info) : NULL;
}

obs_data_t *obs_encoder_get_defaults(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_defaults"))
		return NULL;

	return get_defaults(&encoder->info);
}

obs_properties_t *obs_get_encoder_properties(const char *id)
{
	const struct obs_encoder_info *ei = find_encoder(id);
	if (ei && (ei->get_properties || ei->get_properties2)) {
		obs_data_t *defaults = get_defaults(ei);
		obs_properties_t *properties = NULL;

		if (ei->get_properties2) {
			properties = ei->get_properties2(NULL, ei->type_data);
		} else if (ei->get_properties) {
			properties = ei->get_properties(NULL);
		}

		obs_properties_apply_settings(properties, defaults);
		obs_data_release(defaults);
		return properties;
	}
	return NULL;
}

obs_properties_t *obs_encoder_properties(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_properties"))
		return NULL;

	if (encoder->orig_info.get_properties2) {
		obs_properties_t *props;
		props = encoder->orig_info.get_properties2(encoder->context.data, encoder->orig_info.type_data);
		obs_properties_apply_settings(props, encoder->context.settings);
		return props;

	} else if (encoder->orig_info.get_properties) {
		obs_properties_t *props;
		props = encoder->orig_info.get_properties(encoder->context.data);
		obs_properties_apply_settings(props, encoder->context.settings);
		return props;
	}

	return NULL;
}

void obs_encoder_update(obs_encoder_t *encoder, obs_data_t *settings)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_update"))
		return;

	obs_data_apply(encoder->context.settings, settings);

	// Encoder isn't initialized yet, only apply changes to settings
	if (!encoder->context.data)
		return;

	// Encoder doesn't support updates
	if (!encoder->info.update)
		return;

	if (!encoder_active(encoder)) {
		encoder->info.update(encoder->context.data, encoder->context.settings);
		return;
	}

	/* If the encoder is active we defer the update as it may not be reentrant. Setting reconfigure_requested to
	 * true makes the changes apply at the next possible moment in the encoder / GPU encoder thread.
	 */
	if (!encoder->encoder_group) {
		encoder->reconfigure_requested = true;
		return;
	}

	/* Encoder groups need slightly more special handling since encoders generally start new GOPs/insert IDR frames
	 * when reconfigured, so we need to reconfigure them all on the same frame.
	 */
	struct obs_encoder_group *group = encoder->encoder_group;
	pthread_mutex_lock(&group->mutex);
	bool first_reconfigure_request = group->reconfigure_request == 0;
	bool all_encoders_reconfigured = group->encoders_reconfigured == group->num_encoders_started;
	bool current_encoder_reconfigured = encoder->last_handled_reconfigure_request == group->reconfigure_request;
	if (first_reconfigure_request || all_encoders_reconfigured) {
		encoder_group_new_reconfigure_request(group);
	} else if (current_encoder_reconfigured) {
		group->reconfigure_again = true;
	}
	pthread_mutex_unlock(&group->mutex);
}

bool obs_encoder_get_extra_data(const obs_encoder_t *encoder, uint8_t **extra_data, size_t *size)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_extra_data"))
		return false;

	if (encoder->info.get_extra_data && encoder->context.data)
		return encoder->info.get_extra_data(encoder->context.data, extra_data, size);

	return false;
}

obs_data_t *obs_encoder_get_settings(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_settings"))
		return NULL;

	obs_data_addref(encoder->context.settings);
	return encoder->context.settings;
}

static inline void reset_audio_buffers(struct obs_encoder *encoder)
{
	free_audio_buffers(encoder);

	for (size_t i = 0; i < encoder->planes; i++)
		encoder->audio_output_buffer[i] = bmalloc(encoder->framesize_bytes);
}

static void intitialize_audio_encoder(struct obs_encoder *encoder)
{
	struct audio_convert_info info = {0};
	get_audio_info(encoder, &info);

	encoder->samplerate = info.samples_per_sec;
	encoder->planes = get_audio_planes(info.format, info.speakers);
	encoder->blocksize = get_audio_size(info.format, info.speakers, 1);
	encoder->framesize = encoder->info.get_frame_size(encoder->context.data);

	encoder->framesize_bytes = encoder->blocksize * encoder->framesize;
	reset_audio_buffers(encoder);
}

static THREAD_LOCAL bool can_reroute = false;

static inline bool obs_encoder_initialize_internal(obs_encoder_t *encoder)
{
	if (!encoder->media) {
		blog(LOG_ERROR, "obs_encoder_initialize_internal: encoder '%s' has no media set",
		     encoder->context.name);
		return false;
	}

	if (encoder_active(encoder))
		return true;
	if (encoder->initialized)
		return true;

	obs_encoder_shutdown_internal(encoder);

	pthread_mutex_lock(&encoder->video_packet_stats_mutex);
	encoder->video_packet_packets_received = 0;
	encoder->video_packet_bytes_received = 0;
	encoder->video_packet_dispatches = 0;
	encoder->video_packet_callback_invocations = 0;
	encoder->video_packet_dispatch_time_ns_total = 0;
	encoder->video_packet_dispatch_time_ns_max = 0;
	pthread_mutex_unlock(&encoder->video_packet_stats_mutex);

	maybe_set_up_gpu_rescale(encoder);

	if (encoder->orig_info.create) {
		can_reroute = true;
		pthread_mutex_lock(&encoder->video_stats_mutex);
		encoder->info = encoder->orig_info;
		encoder->video_stats_data = NULL;
		encoder->video_stats_callback = NULL;
		pthread_mutex_unlock(&encoder->video_stats_mutex);

		void *context_data = encoder->orig_info.create(encoder->context.settings, encoder);
		pthread_mutex_lock(&encoder->video_stats_mutex);
		encoder->context.data = context_data;
		pthread_mutex_unlock(&encoder->video_stats_mutex);
		can_reroute = false;
	}
	if (!encoder->context.data)
		return false;

	if (encoder->orig_info.type == OBS_ENCODER_AUDIO)
		intitialize_audio_encoder(encoder);

	encoder->initialized = true;
	return true;
}

void *obs_encoder_create_rerouted(obs_encoder_t *encoder, const char *reroute_id)
{
	if (!obs_ptr_valid(encoder, "obs_encoder_reroute"))
		return NULL;
	if (!obs_ptr_valid(reroute_id, "obs_encoder_reroute"))
		return NULL;
	if (!can_reroute)
		return NULL;

	const struct obs_encoder_info *ei = find_encoder(reroute_id);
	if (ei) {
		if (ei->type != encoder->orig_info.type || astrcmpi(ei->codec, encoder->orig_info.codec) != 0) {
			return NULL;
		}
		struct obs_encoder_info info = *ei;
		pthread_mutex_lock(&encoder->video_stats_mutex);
		encoder->info = info;
		pthread_mutex_unlock(&encoder->video_stats_mutex);
		return info.create(encoder->context.settings, encoder);
	}

	return NULL;
}

bool obs_encoder_initialize(obs_encoder_t *encoder)
{
	bool success;

	if (!encoder)
		return false;

	pthread_mutex_lock(&encoder->init_mutex);
	success = obs_encoder_initialize_internal(encoder);
	pthread_mutex_unlock(&encoder->init_mutex);

	return success;
}

/**
 * free video mix if it's an encoder only video mix
 * see `maybe_set_up_gpu_rescale`
 */
static void maybe_clear_encoder_core_video_mix(obs_encoder_t *encoder)
{
	pthread_mutex_lock(&obs->video.mixes_mutex);
	for (size_t i = 0; i < obs->video.mixes.num; i++) {
		struct obs_core_video_mix *mix = obs->video.mixes.array[i];
		if (mix->video != encoder->media)
			continue;

		if (!mix->encoder_only_mix)
			break;

		encoder_set_video(encoder, encoder->original_video);
		mix->encoder_refs -= 1;
		if (mix->encoder_refs == 0 && obs_free_video_mix(mix))
			da_erase(obs->video.mixes, i);
	}
	pthread_mutex_unlock(&obs->video.mixes_mutex);
}

static void obs_encoder_shutdown_internal(struct obs_encoder *encoder)
{
	void *context_data = NULL;
	struct obs_encoder_info context_info = {0};
	struct obs_core_video_mix *pool_trim_video = encoder->gpu_pool_trim_video;
	encoder->gpu_pool_trim_video = NULL;
	pthread_mutex_lock(&encoder->video_stats_mutex);
	context_data = encoder->context.data;
	context_info = encoder->info;
	encoder->video_stats_data = NULL;
	encoder->video_stats_callback = NULL;
	pthread_mutex_unlock(&encoder->video_stats_mutex);

	if (context_data) {
		if (context_info.destroy)
			context_info.destroy(context_data);
		/* The backend's destroy callback has now released any NVENC
		 * registrations and COM references to shared lane textures. */
		if (pool_trim_video)
			request_gpu_encoder_pool_trim(pool_trim_video);
		pthread_mutex_lock(&encoder->video_stats_mutex);
		encoder->context.data = NULL;
		pthread_mutex_unlock(&encoder->video_stats_mutex);
		encoder->first_received = false;
		encoder->offset_usec = 0;
		encoder->start_ts = 0;
		encoder->frame_rate_divisor_counter = 0;
		maybe_clear_encoder_core_video_mix(encoder);

		for (size_t i = 0; i < encoder->paired_encoders.num; i++) {
			obs_weak_encoder_release(encoder->paired_encoders.array[i]);
		}
		da_free(encoder->paired_encoders);
	}
	/* A context-less encoder can still carry a deferred request after a failed
	 * backend initialization, so do not leave the video mix waiting forever. */
	if (!context_data && pool_trim_video)
		request_gpu_encoder_pool_trim(pool_trim_video);
	obs_encoder_set_last_error(encoder, NULL);
}

void obs_encoder_shutdown(obs_encoder_t *encoder)
{
	pthread_mutex_lock(&encoder->init_mutex);
	obs_encoder_shutdown_internal(encoder);
	pthread_mutex_unlock(&encoder->init_mutex);
}

static inline size_t get_callback_idx(const struct obs_encoder *encoder, encoded_callback_t new_packet, void *param)
{
	for (size_t i = 0; i < encoder->callbacks.num; i++) {
		struct encoder_callback *cb = encoder->callbacks.array + i;

		if (cb->new_packet == new_packet && cb->param == param)
			return i;
	}

	return DARRAY_INVALID;
}

void pause_reset(struct pause_data *pause)
{
	pthread_mutex_lock(&pause->mutex);
	pause->last_video_ts = 0;
	pause->ts_start = 0;
	pause->ts_end = 0;
	pause->ts_offset = 0;
	pthread_mutex_unlock(&pause->mutex);
}

static inline bool obs_encoder_start_internal(obs_encoder_t *encoder, encoded_callback_t new_packet, void *param)
{
	struct encoder_callback cb = {false, new_packet, param};
	bool first = false;

	/* A queued failure task owns shutdown until it has completed. Reject
	 * restart attempts instead of reporting success without installing a
	 * callback; the caller can retry after the cleanup task finishes. */
	if (os_atomic_load_long(&encoder->failure_stop_generation) != -1) {
		obs_encoder_set_last_error(encoder, "The previous asynchronous encoder failure is still being shut down.");
		return false;
	}

	if (!encoder->context.data || !encoder->media)
		return true;

	pthread_mutex_lock(&encoder->callbacks_mutex);

	/*
	 * A GPU-lane callback may have removed the final output callback and
	 * queued its stop on the destroy worker. If that worker has not drained
	 * the still-active connection yet, a new output can attach to that live
	 * lane; it must not create a second lane for the same encoder.
	 */
	first = encoder->callbacks.num == 0 && !encoder_active(encoder);

	size_t idx = get_callback_idx(encoder, new_packet, param);
	if (idx == DARRAY_INVALID)
		da_push_back(encoder->callbacks, &cb);

	pthread_mutex_unlock(&encoder->callbacks_mutex);

	if (first) {
		os_atomic_set_bool(&encoder->paused, false);
		pause_reset(&encoder->pause);

		encoder->cur_pts = 0;
		if (!add_connection(encoder)) {
			/* A failed GPU worker initialisation must not leave an encoder
			 * callback registered as though the encoder were active. */
			pthread_mutex_lock(&encoder->callbacks_mutex);
			idx = get_callback_idx(encoder, new_packet, param);
			if (idx != DARRAY_INVALID)
				da_erase(encoder->callbacks, idx);
			pthread_mutex_unlock(&encoder->callbacks_mutex);
			obs_encoder_set_last_error(encoder, "Failed to initialise the GPU texture encoding pipeline");
			return false;
		}
	}

	return true;
}

void obs_encoder_start(obs_encoder_t *encoder, encoded_callback_t new_packet, void *param)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_start"))
		return;
	if (!obs_ptr_valid(new_packet, "obs_encoder_start"))
		return;

	bool success;
	pthread_mutex_lock(&encoder->init_mutex);
	success = obs_encoder_start_internal(encoder, new_packet, param);
	pthread_mutex_unlock(&encoder->init_mutex);

	if (!success) {
		/* Stop attached outputs outside init_mutex. The encoder is not active,
		 * and its callback was rolled back, so no GPU stop/join is attempted. */
		full_stop(encoder);
	}
}

static void flush_encoder(struct obs_encoder *encoder);

struct encoder_stop_task {
	obs_encoder_t *encoder;
};

static void encoder_stop_task(void *data)
{
	struct encoder_stop_task *task = data;
	obs_encoder_t *encoder = task->encoder;
	struct obs_encoder_group *group = NULL;

	pthread_mutex_lock(&encoder->init_mutex);
	pthread_mutex_lock(&encoder->callbacks_mutex);
	const bool no_callbacks = encoder->callbacks.num == 0;
	pthread_mutex_unlock(&encoder->callbacks_mutex);

	/*
	 * The lane callback was removed synchronously before this task was
	 * queued. Only the last callback owns encoder disconnection and backend
	 * destruction; a new output may have registered a callback in the
	 * meantime, in which case this deferred stop becomes a no-op.
	 */
	if (no_callbacks && encoder_active(encoder)) {
		remove_connection(encoder, false);
		flush_encoder(encoder);
		encoder->encoder_packet_times.num = 0;
		obs_encoder_shutdown_internal(encoder);
		group = encoder->encoder_group;
	}
	pthread_mutex_unlock(&encoder->init_mutex);

	if (group) {
		pthread_mutex_lock(&group->mutex);
		if (group->destroy_on_stop && group->num_encoders_started == 0)
			obs_encoder_group_actually_destroy(group);
		else
			pthread_mutex_unlock(&group->mutex);
	}

	obs_encoder_release(encoder);
	bfree(task);
}


static void defer_encoder_stop_from_gpu_lane(obs_encoder_t *encoder)
{
	obs_encoder_t *ref = obs_encoder_get_ref(encoder);
	if (!ref) {
		blog(LOG_ERROR, "Unable to retain encoder '%s' for deferred lane-thread stop.",
		     encoder->context.name);
		obs_encoder_signal_failure(encoder);
		return;
	}

	struct encoder_stop_task *task = bzalloc(sizeof(*task));
	if (!task) {
		obs_encoder_release(ref);
		blog(LOG_ERROR, "Unable to allocate deferred stop state for encoder '%s'.",
		     encoder->context.name);
		obs_encoder_signal_failure(encoder);
		return;
	}

	task->encoder = ref;
	obs_queue_task(OBS_TASK_DESTROY, encoder_stop_task, task, false);
}

void obs_encoder_stop(obs_encoder_t *encoder, encoded_callback_t new_packet, void *param)
{
	bool last = false;
	size_t idx;

	if (!obs_encoder_valid(encoder, "obs_encoder_stop"))
		return;
	if (!obs_ptr_valid(new_packet, "obs_encoder_stop"))
		return;

	/*
	 * A packet callback can call back into libobs. Never join the lane worker
	 * from that same worker: queue a control-thread stop and let this callback
	 * return before the stop path drains and destroys the encoder context.
	 */
	if (obs_is_gpu_encoder_lane_thread()) {
		pthread_mutex_lock(&encoder->callbacks_mutex);
		idx = get_callback_idx(encoder, new_packet, param);
		if (idx != DARRAY_INVALID) {
			last = encoder->callbacks.num == 1;
			da_erase(encoder->callbacks, idx);
		}
		pthread_mutex_unlock(&encoder->callbacks_mutex);

		if (last)
			defer_encoder_stop_from_gpu_lane(encoder);
		return;
	}

	pthread_mutex_lock(&encoder->init_mutex);
	pthread_mutex_lock(&encoder->callbacks_mutex);

	idx = get_callback_idx(encoder, new_packet, param);
	if (idx != DARRAY_INVALID) {
		last = encoder->callbacks.num == 1;
		if (!last)
			da_erase(encoder->callbacks, idx);
	}

	pthread_mutex_unlock(&encoder->callbacks_mutex);

	if (last) {
		/*
		 * Stop accepting input first, but retain the final output callback
		 * while draining encoder-internal delay.
		 */
		remove_connection(encoder, false);
		if (encoder->info.type == OBS_ENCODER_AUDIO) {
			audio_stats_record_stop_buffer(encoder);
			flush_encoder(encoder);
			log_audio_pipeline_stats(encoder);
		} else {
			flush_encoder(encoder);
		}

		pthread_mutex_lock(&encoder->callbacks_mutex);
		idx = get_callback_idx(encoder, new_packet, param);
		if (idx != DARRAY_INVALID)
			da_erase(encoder->callbacks, idx);
		pthread_mutex_unlock(&encoder->callbacks_mutex);

		encoder->encoder_packet_times.num = 0;
		obs_encoder_shutdown_internal(encoder);
		pthread_mutex_unlock(&encoder->init_mutex);

		struct obs_encoder_group *group = encoder->encoder_group;

		/* Keep group destruction at the point where its encoders are disconnected. */
		if (group) {
			pthread_mutex_lock(&group->mutex);
			if (group->destroy_on_stop && group->num_encoders_started == 0)
				obs_encoder_group_actually_destroy(group);
			else
				pthread_mutex_unlock(&group->mutex);
		}
		return;
	}

	encoder->encoder_packet_times.num = 0;
	pthread_mutex_unlock(&encoder->init_mutex);
}

const char *obs_encoder_get_codec(const obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_encoder_get_codec") ? encoder->info.codec : NULL;
}

const char *obs_get_encoder_codec(const char *id)
{
	struct obs_encoder_info *info = find_encoder(id);
	return info ? info->codec : NULL;
}

enum obs_encoder_type obs_encoder_get_type(const obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_encoder_get_type") ? encoder->info.type : OBS_ENCODER_AUDIO;
}

enum obs_encoder_type obs_get_encoder_type(const char *id)
{
	struct obs_encoder_info *info = find_encoder(id);
	return info ? info->type : OBS_ENCODER_AUDIO;
}

uint32_t obs_encoder_get_encoded_frames(const obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_output_get_encoded_frames") ? encoder->encoded_frames : 0;
}

void obs_encoder_set_scaled_size(obs_encoder_t *encoder, uint32_t width, uint32_t height)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_scaled_size"))
		return;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_set_scaled_size: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return;
	}
	if (encoder_active(encoder)) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot set the scaled "
		     "resolution while the encoder is active",
		     obs_encoder_get_name(encoder));
		return;
	}
	if (encoder->initialized) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot set the scaled resolution "
		     "after the encoder has been initialized",
		     obs_encoder_get_name(encoder));
		return;
	}

	const struct video_output_info *voi;
	voi = video_output_get_info(encoder->media);
	if (voi && voi->width == width && voi->height == height) {
		blog(LOG_WARNING,
		     "encoder '%s': Scaled resolution "
		     "matches output resolution, scaling "
		     "disabled",
		     obs_encoder_get_name(encoder));
		encoder->scaled_width = encoder->scaled_height = 0;
		return;
	}

	encoder->scaled_width = width;
	encoder->scaled_height = height;
}

void obs_encoder_set_gpu_scale_type(obs_encoder_t *encoder, enum obs_scale_type gpu_scale_type)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_gpu_scale_type"))
		return;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_set_gpu_scale_type: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return;
	}
	if (encoder_active(encoder)) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot enable GPU scaling "
		     "while the encoder is active",
		     obs_encoder_get_name(encoder));
		return;
	}
	if (encoder->initialized) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot enable GPU scaling "
		     "after the encoder has been initialized",
		     obs_encoder_get_name(encoder));
		return;
	}

	encoder->gpu_scale_type = gpu_scale_type;
}

bool obs_encoder_set_frame_rate_divisor(obs_encoder_t *encoder, uint32_t frame_rate_divisor)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_frame_rate_divisor"))
		return false;

	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_set_frame_rate_divisor: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return false;
	}

	if (encoder_active(encoder)) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot set frame rate divisor "
		     "while the encoder is active",
		     obs_encoder_get_name(encoder));
		return false;
	}

	if (encoder->initialized) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot set frame rate divisor "
		     "after the encoder has been initialized",
		     obs_encoder_get_name(encoder));
		return false;
	}

	if (frame_rate_divisor == 0) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot set frame "
		     "rate divisor to 0",
		     obs_encoder_get_name(encoder));
		return false;
	}

	encoder->frame_rate_divisor = frame_rate_divisor;

	if (encoder->fps_override) {
		video_output_free_frame_rate_divisor(encoder->fps_override);
		encoder->fps_override = NULL;
	}

	if (encoder->media) {
		encoder->fps_override =
			video_output_create_with_frame_rate_divisor(encoder->media, encoder->frame_rate_divisor);
	}

	return true;
}

bool obs_encoder_scaling_enabled(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_scaling_enabled"))
		return false;

	return encoder->scaled_width || encoder->scaled_height;
}

uint32_t obs_encoder_get_width(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_width"))
		return 0;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_get_width: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return 0;
	}
	if (!encoder->media)
		return 0;

	return encoder->scaled_width != 0 ? encoder->scaled_width : video_output_get_width(encoder->media);
}

uint32_t obs_encoder_get_height(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_height"))
		return 0;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_get_height: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return 0;
	}
	if (!encoder->media)
		return 0;

	return encoder->scaled_height != 0 ? encoder->scaled_height : video_output_get_height(encoder->media);
}

bool obs_encoder_gpu_scaling_enabled(obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_gpu_scaling_enabled"))
		return 0;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_gpu_scaling_enabled: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return 0;
	}

	return encoder->gpu_scale_type != OBS_SCALE_DISABLE;
}

enum obs_scale_type obs_encoder_get_scale_type(obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_scale_type"))
		return 0;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_get_scale_type: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return 0;
	}

	return encoder->gpu_scale_type;
}

uint32_t obs_encoder_get_frame_rate_divisor(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_frame_rate_divisor"))
		return 0;

	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_set_frame_rate_divisor: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return 0;
	}

	return encoder->frame_rate_divisor;
}

uint32_t obs_encoder_get_sample_rate(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_sample_rate"))
		return 0;
	if (encoder->info.type != OBS_ENCODER_AUDIO) {
		blog(LOG_WARNING,
		     "obs_encoder_get_sample_rate: "
		     "encoder '%s' is not an audio encoder",
		     obs_encoder_get_name(encoder));
		return 0;
	}
	if (!encoder->media)
		return 0;

	return encoder->samplerate != 0 ? encoder->samplerate : audio_output_get_sample_rate(encoder->media);
}

size_t obs_encoder_get_frame_size(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_frame_size"))
		return 0;
	if (encoder->info.type != OBS_ENCODER_AUDIO) {
		blog(LOG_WARNING,
		     "obs_encoder_get_frame_size: "
		     "encoder '%s' is not an audio encoder",
		     obs_encoder_get_name(encoder));
		return 0;
	}

	return encoder->framesize;
}

size_t obs_encoder_get_mixer_index(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_mixer_index"))
		return 0;

	if (encoder->info.type != OBS_ENCODER_AUDIO) {
		blog(LOG_WARNING,
		     "obs_encoder_get_mixer_index: "
		     "encoder '%s' is not an audio encoder",
		     obs_encoder_get_name(encoder));
		return 0;
	}

	return encoder->mixer_idx;
}

bool obs_encoder_get_audio_stats(const obs_encoder_t *encoder, struct obs_encoder_audio_stats *stats)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_audio_stats") || !stats ||
	    encoder->info.type != OBS_ENCODER_AUDIO)
		return false;
	pthread_mutex_lock((pthread_mutex_t *)&encoder->audio_stats_mutex);
	*stats = encoder->audio_stats;
	pthread_mutex_unlock((pthread_mutex_t *)&encoder->audio_stats_mutex);
	return true;
}

bool obs_encoder_try_get_audio_stats(const obs_encoder_t *encoder, struct obs_encoder_audio_stats *stats)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_try_get_audio_stats") || !stats ||
	    encoder->info.type != OBS_ENCODER_AUDIO)
		return false;
	if (pthread_mutex_trylock((pthread_mutex_t *)&encoder->audio_stats_mutex) != 0)
		return false;
	*stats = encoder->audio_stats;
	pthread_mutex_unlock((pthread_mutex_t *)&encoder->audio_stats_mutex);
	return true;
}

bool obs_encoder_set_video_pipeline_stats_callback(obs_encoder_t *encoder,
						    obs_encoder_video_pipeline_stats_cb callback,
						    void *data)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_video_pipeline_stats_callback") ||
	    encoder->orig_info.type != OBS_ENCODER_VIDEO || (callback && !data) ||
	    !encoder->video_stats_mutex_initialized)
		return false;

	pthread_mutex_lock(&encoder->video_stats_mutex);
	encoder->video_stats_callback = callback;
	encoder->video_stats_data = callback ? data : NULL;
	pthread_mutex_unlock(&encoder->video_stats_mutex);
	return true;
}

bool obs_encoder_get_video_pipeline_stats(const obs_encoder_t *encoder,
					  struct obs_encoder_video_pipeline_stats *stats)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_video_pipeline_stats") || !stats ||
	    encoder->orig_info.type != OBS_ENCODER_VIDEO)
		return false;

	memset(stats, 0, sizeof(*stats));
	if (pthread_mutex_trylock((pthread_mutex_t *)&encoder->video_stats_mutex) != 0)
		return false;
	const bool available = encoder->video_stats_data && encoder->video_stats_callback;
	const bool success =
		available && encoder->video_stats_callback(encoder->video_stats_data, stats);

	/* The shared texture pool belongs to the encoder's video mix, not to an
	 * individual backend. Hold mixes_mutex while locating the mix so teardown
	 * cannot free it, then snapshot only fields protected by gpu_encoder_mutex. */
	stats->shared_gpu_snapshot_valid = !encoder->media;
	if (success && obs && encoder->media) {
		if (pthread_mutex_trylock(&obs->video.mixes_mutex) == 0) {
			stats->shared_gpu_snapshot_valid = true;
			for (size_t i = 0; i < obs->video.mixes.num; i++) {
				struct obs_core_video_mix *mix = obs->video.mixes.array[i];
				if (mix->video != encoder->media)
					continue;
				if (!mix->gpu_encoder_mutex_initialized)
					break;

				if (pthread_mutex_trylock(&mix->gpu_encoder_mutex) != 0) {
					stats->shared_gpu_snapshot_valid = false;
					break;
				}
			const size_t queued = mix->gpu_encoder_queue.size / sizeof(struct obs_tex_frame);
			const size_t available_surfaces =
				mix->gpu_encoder_avail_queue.size / sizeof(struct obs_tex_frame);
			const size_t retired = mix->gpu_encoder_retired_queue.size / sizeof(struct obs_tex_frame);
			const size_t dispatching = mix->gpu_encoder_dispatching;
			const size_t producers = mix->gpu_encoder_producers;
			const size_t in_use = queued + retired + dispatching + producers;
			const size_t capacity = mix->gpu_encoder_source_capacity;

			stats->shared_gpu_pool_present = capacity != 0;
			stats->shared_gpu_overflowed = os_atomic_load_bool(&mix->gpu_encoder_overflowed);
			stats->shared_gpu_active_sequence = dispatching != 0;
			stats->shared_gpu_queue_depth = (uint32_t)queued;
			stats->shared_gpu_surface_capacity = (uint32_t)capacity;
			stats->shared_gpu_surfaces_in_use = (uint32_t)in_use;
			stats->shared_gpu_surfaces_available = (uint32_t)available_surfaces;
			stats->shared_gpu_surfaces_retired = (uint32_t)retired;
			stats->shared_gpu_producers = (uint32_t)producers;
			const long active_encoders = os_atomic_load_long(&mix->gpu_encoder_active);
			stats->shared_gpu_active_encoders = active_encoders > 0 ? (uint32_t)active_encoders : 0;
			stats->shared_gpu_sequence_backlog =
				mix->gpu_encoder_next_sequence >= mix->gpu_encoder_completed_sequence
					? mix->gpu_encoder_next_sequence - mix->gpu_encoder_completed_sequence
					: 0;
			stats->shared_gpu_fanout_avg_us = mix->gpu_encoder_fanout_samples
				? mix->gpu_encoder_fanout_time_ns_total / mix->gpu_encoder_fanout_samples / 1000
				: 0;
			stats->shared_gpu_fanout_max_us = mix->gpu_encoder_fanout_time_ns_max / 1000;
			stats->shared_gpu_fanout_failures = mix->gpu_encoder_fanout_failures;
			stats->shared_gpu_memory_budget_valid = mix->gpu_encoder_memory_budget_valid;
			stats->shared_gpu_pool_allocated_bytes = mix->gpu_encoder_pool_allocated_bytes;
			stats->shared_gpu_pool_peak_allocated_bytes = mix->gpu_encoder_pool_peak_allocated_bytes;
			stats->shared_gpu_pool_budget_bytes = mix->gpu_encoder_pool_budget_bytes;
			stats->shared_gpu_adapter_budget_bytes = mix->gpu_encoder_adapter_budget_bytes;
			stats->shared_gpu_adapter_usage_bytes = mix->gpu_encoder_adapter_usage_bytes;
			stats->shared_gpu_adapter_headroom_bytes = mix->gpu_encoder_adapter_headroom_bytes;
			stats->shared_gpu_pool_allocation_count = mix->gpu_encoder_pool_allocation_count;
			stats->shared_gpu_pool_release_count = mix->gpu_encoder_pool_release_count;
			stats->shared_gpu_pool_growth_requests = mix->gpu_encoder_pool_growth_requests;
			stats->shared_gpu_pool_growth_successes = mix->gpu_encoder_pool_growth_successes;
			stats->shared_gpu_pool_growth_failures = mix->gpu_encoder_pool_growth_failures;
			stats->shared_gpu_pool_growth_budget_denials = mix->gpu_encoder_pool_growth_budget_denials;

			struct obs_gpu_encoder_lane *lane = encoder->gpu_lane;
			stats->lane_snapshot_valid = true;
			if (lane) {
				stats->lane_snapshot_valid = false;
				if (pthread_mutex_trylock(&lane->mutex) == 0) {
					const size_t lane_queued = lane->queue.size / sizeof(struct obs_tex_frame);
					const size_t lane_available =
						lane->available.size / sizeof(struct obs_tex_frame);
					const size_t lane_retired = lane->retired.size / sizeof(struct obs_tex_frame);
					stats->lane_snapshot_valid = true;
					stats->lane_present = true;
					stats->lane_worker_active = lane->thread_started && !lane->worker_exited && lane->active &&
								    !lane->stop_requested;
					stats->lane_worker_processing = lane->worker_processing;
					stats->lane_overflowed = lane->overflowed;
					stats->lane_failed = lane->failed;
					stats->lane_queue_depth = (uint32_t)lane_queued;
					stats->lane_queue_peak = lane->queue_peak;
					stats->lane_surface_capacity = lane->surface_capacity;
					stats->lane_surfaces_available = (uint32_t)lane_available;
					stats->lane_surfaces_retired = (uint32_t)lane_retired;
					stats->lane_surfaces_in_use =
						lane->surface_capacity > lane_available
							? lane->surface_capacity - (uint32_t)lane_available
							: 0;
					stats->lane_dispatch_references = (uint32_t)lane->dispatch_references;
					stats->lane_dispatched_sequence = lane->dispatched_sequence;
					stats->lane_completed_sequence = lane->completed_sequence;
					stats->lane_callback_avg_us = lane->callback_time_samples
						? lane->callback_time_ns_total / lane->callback_time_samples / 1000
						: 0;
					stats->lane_callback_max_us = lane->callback_time_ns_max / 1000;
					stats->lane_dispatch_failures = lane->dispatch_failures;
					stats->lane_queue_saturations = lane->queue_saturations;
					stats->lane_callback_failures = lane->callback_failures;

					if (stats->bottleneck == OBS_ENCODER_VIDEO_PIPELINE_NO_PRESSURE) {
						if (lane->overflowed || lane->failed ||
						    (lane->surface_capacity && lane_available == 0)) {
							stats->bottleneck =
								OBS_ENCODER_VIDEO_PIPELINE_ENCODER_LANE_POOL_EXHAUSTED;
						} else if (lane->surface_capacity > 1 &&
							   lane_queued >= (lane->surface_capacity + 1U) / 2U) {
							stats->bottleneck =
								OBS_ENCODER_VIDEO_PIPELINE_ENCODER_LANE_QUEUE_BACKED_UP;
						}
					}
					pthread_mutex_unlock(&lane->mutex);
				}
			}

			if (stats->bottleneck == OBS_ENCODER_VIDEO_PIPELINE_NO_PRESSURE) {
				if (stats->shared_gpu_overflowed ||
				    (capacity && available_surfaces == 0 && in_use >= capacity)) {
					stats->bottleneck = OBS_ENCODER_VIDEO_PIPELINE_SHARED_GPU_POOL_EXHAUSTED;
				} else if (capacity > 1 && queued >= (capacity + 1U) / 2U) {
					stats->bottleneck = OBS_ENCODER_VIDEO_PIPELINE_SHARED_GPU_QUEUE_BACKED_UP;
				}
			}
				pthread_mutex_unlock(&mix->gpu_encoder_mutex);
				break;
			}
			pthread_mutex_unlock(&obs->video.mixes_mutex);
		}
	}

	pthread_mutex_unlock((pthread_mutex_t *)&encoder->video_stats_mutex);

	if (success && pthread_mutex_trylock((pthread_mutex_t *)&encoder->video_packet_stats_mutex) == 0) {
		stats->core_video_snapshot_valid = true;
		stats->core_video_packets_received = encoder->video_packet_packets_received;
		stats->core_video_bytes_received = encoder->video_packet_bytes_received;
		stats->core_video_packet_dispatches = encoder->video_packet_dispatches;
		stats->core_video_callback_invocations = encoder->video_packet_callback_invocations;
		stats->core_video_dispatch_avg_us = encoder->video_packet_dispatches
			? encoder->video_packet_dispatch_time_ns_total / encoder->video_packet_dispatches / 1000
			: 0;
		stats->core_video_dispatch_max_us = encoder->video_packet_dispatch_time_ns_max / 1000;
		pthread_mutex_unlock((pthread_mutex_t *)&encoder->video_packet_stats_mutex);
	}

	if (!success)
		memset(stats, 0, sizeof(*stats));
	return success;
}

void obs_encoder_reset_audio_stats(obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_reset_audio_stats") ||
	    encoder->info.type != OBS_ENCODER_AUDIO)
		return;
	pthread_mutex_lock(&encoder->audio_stats_mutex);
	const uint64_t buffered = encoder->audio_stats.buffered_samples;
	memset(&encoder->audio_stats, 0, sizeof(encoder->audio_stats));
	encoder->audio_stats.buffered_samples = buffered;
	encoder->audio_stats.peak_buffered_samples = buffered;
	pthread_mutex_unlock(&encoder->audio_stats_mutex);
}

void obs_encoder_set_video(obs_encoder_t *encoder, video_t *video)
{

	if (!obs_encoder_valid(encoder, "obs_encoder_set_video"))
		return;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_set_video: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return;
	}
	if (encoder_active(encoder)) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot apply a new video_t "
		     "object while the encoder is active",
		     obs_encoder_get_name(encoder));
		return;
	}
	if (encoder->initialized) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot apply a new video_t object "
		     "after the encoder has been initialized",
		     obs_encoder_get_name(encoder));
		return;
	}

	encoder_set_video(encoder, video);
}

static void encoder_set_video(obs_encoder_t *encoder, video_t *video)
{
	const struct video_output_info *voi;

	if (encoder->fps_override) {
		video_output_free_frame_rate_divisor(encoder->fps_override);
		encoder->fps_override = NULL;
	}

	if (video) {
		voi = video_output_get_info(video);
		encoder->media = video;
		encoder->timebase_num = voi->fps_den;
		encoder->timebase_den = voi->fps_num;

		if (encoder->frame_rate_divisor) {
			encoder->fps_override =
				video_output_create_with_frame_rate_divisor(video, encoder->frame_rate_divisor);
		}
	} else {
		encoder->media = NULL;
		encoder->timebase_num = 0;
		encoder->timebase_den = 0;
	}
}

void obs_encoder_set_audio(obs_encoder_t *encoder, audio_t *audio)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_audio"))
		return;
	if (encoder->info.type != OBS_ENCODER_AUDIO) {
		blog(LOG_WARNING,
		     "obs_encoder_set_audio: "
		     "encoder '%s' is not an audio encoder",
		     obs_encoder_get_name(encoder));
		return;
	}
	if (encoder_active(encoder)) {
		blog(LOG_WARNING,
		     "encoder '%s': Cannot apply a new audio_t "
		     "object while the encoder is active",
		     obs_encoder_get_name(encoder));
		return;
	}

	if (audio) {
		encoder->media = audio;
		encoder->timebase_num = 1;
		encoder->timebase_den = audio_output_get_sample_rate(audio);
	} else {
		encoder->media = NULL;
		encoder->timebase_num = 0;
		encoder->timebase_den = 0;
	}
}

video_t *obs_encoder_video(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_video"))
		return NULL;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_set_video: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return NULL;
	}

	return encoder->fps_override ? encoder->fps_override : encoder->media;
}

video_t *obs_encoder_parent_video(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_parent_video"))
		return NULL;
	if (encoder->info.type != OBS_ENCODER_VIDEO) {
		blog(LOG_WARNING,
		     "obs_encoder_parent_video: "
		     "encoder '%s' is not a video encoder",
		     obs_encoder_get_name(encoder));
		return NULL;
	}

	return encoder->media;
}

audio_t *obs_encoder_audio(const obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_audio"))
		return NULL;
	if (encoder->info.type != OBS_ENCODER_AUDIO) {
		blog(LOG_WARNING,
		     "obs_encoder_set_audio: "
		     "encoder '%s' is not an audio encoder",
		     obs_encoder_get_name(encoder));
		return NULL;
	}

	return encoder->media;
}

bool obs_encoder_active(const obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_encoder_active") ? encoder_active(encoder) : false;
}

static inline bool get_sei(const struct obs_encoder *encoder, uint8_t **sei, size_t *size)
{
	if (encoder->info.get_sei_data)
		return encoder->info.get_sei_data(encoder->context.data, sei, size);
	return false;
}

static void send_first_video_packet(struct obs_encoder *encoder, struct encoder_callback *cb,
				    struct encoder_packet *packet, struct encoder_packet_time *packet_time)
{
	struct encoder_packet first_packet;
	DARRAY(uint8_t) data;
	uint8_t *sei;
	size_t size;

	/* always wait for first keyframe */
	if (!packet->keyframe)
		return;

	da_init(data);

	if (!get_sei(encoder, &sei, &size) || !sei || !size) {
		cb->new_packet(cb->param, packet, packet_time);
		cb->sent_first_packet = true;
		return;
	}

	da_push_back_array(data, sei, size);
	da_push_back_array(data, packet->data, packet->size);

	first_packet = *packet;
	first_packet.data = data.array;
	first_packet.size = data.num;

	cb->new_packet(cb->param, &first_packet, packet_time);
	cb->sent_first_packet = true;

	da_free(data);
}

static const char *send_packet_name = "send_packet";
static inline void send_packet(struct obs_encoder *encoder, struct encoder_callback *cb, struct encoder_packet *packet,
			       struct encoder_packet_time *packet_time)
{
	profile_start(send_packet_name);
	/* include SEI in first video packet */
	if (encoder->info.type == OBS_ENCODER_VIDEO && !cb->sent_first_packet)
		send_first_video_packet(encoder, cb, packet, packet_time);
	else
		cb->new_packet(cb->param, packet, packet_time);
	profile_end(send_packet_name);
}

static void full_stop_internal(struct obs_encoder *encoder, bool check_generation, long generation)
{
	if (!encoder)
		return;

	/* Reject an obsolete deferred failure before it can stop outputs from a
	 * newer connection. The generation is checked again before disconnection. */
	if (check_generation && os_atomic_load_long(&encoder->connection_generation) != generation)
		return;

	pthread_mutex_lock(&encoder->outputs_mutex);
	for (size_t i = 0; i < encoder->outputs.num; i++) {
		struct obs_output *output = encoder->outputs.array[i];
		obs_output_force_stop(output);

		pthread_mutex_lock(&output->interleaved_mutex);
		output->info.encoded_packet(output->context.data, NULL);
		pthread_mutex_unlock(&output->interleaved_mutex);
	}
	pthread_mutex_unlock(&encoder->outputs_mutex);

	/* Do not hold init_mutex while asking outputs to stop. The legacy raw
	 * encoder failure path deliberately does not acquire it because output
	 * shutdown can take video callback locks in the opposite order. Only the
	 * deferred GPU failure path serializes against start/stop here. */
	if (check_generation) {
		if (os_atomic_load_long(&encoder->connection_generation) != generation)
			return;
		pthread_mutex_lock(&encoder->init_mutex);
	}

	if ((!check_generation ||
	     os_atomic_load_long(&encoder->connection_generation) == generation) &&
	    encoder_active(encoder)) {
		pthread_mutex_lock(&encoder->callbacks_mutex);
		da_free(encoder->callbacks);
		pthread_mutex_unlock(&encoder->callbacks_mutex);

		remove_connection(encoder, false);
	}

	if (check_generation)
		pthread_mutex_unlock(&encoder->init_mutex);
}

void full_stop(struct obs_encoder *encoder)
{
	full_stop_internal(encoder, false, 0);
}

static void encoder_failure_task(void *param)
{
	/* The queued reference owns the encoder until deferred shutdown finishes.
	 * The generation marker prevents a stale task from stopping a restarted
	 * encoder connection. */
	obs_encoder_t *encoder = param;
	const long generation = os_atomic_load_long(&encoder->failure_stop_generation);

	/* This disconnects the failed input and requests output stop. Encoded
	 * outputs drain on their own end_data_capture threads, which may still call
	 * obs_encoder_stop() and flush the backend. Do not destroy encoder data here:
	 * obs_encoder_initialize_internal() serializes that destruction before the
	 * next backend instance is created. */
	full_stop_internal(encoder, true, generation);

	/* Do not clear a newer failure queued for a later connection lifetime. */
	os_atomic_compare_swap_long(&encoder->failure_stop_generation, generation, -1);
	obs_encoder_release(encoder);
}

void obs_encoder_signal_failure(obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_signal_failure"))
		return;

	/*
	 * A lane worker closes its own dispatch lane immediately through TLS.
	 * This avoids reading encoder->gpu_lane concurrently with stop/start
	 * lifecycle updates from another thread. The deferred stop task still owns
	 * lifecycle/flush work; marking overflow (not failed) preserves its queue
	 * for ordered draining.
	 */
	obs_gpu_encoder_lane_mark_failure(encoder);

	obs_encoder_t *ref = obs_encoder_get_ref(encoder);
	if (!ref)
		return;

	const long generation = os_atomic_load_long(&encoder->connection_generation);
	for (;;) {
		long pending = os_atomic_load_long(&encoder->failure_stop_generation);
		if (pending == generation) {
			obs_encoder_release(ref);
			return;
		}
		if (os_atomic_compare_swap_long(&encoder->failure_stop_generation, pending, generation))
			break;
	}

	/* Never stop an encoder inline on an encode worker. The deferred task can
	 * flush outputs and disconnect callbacks only after the caller has returned. */
	obs_queue_task(OBS_TASK_DESTROY, encoder_failure_task, ref, false);
}

void send_off_encoder_packet_gpu(obs_encoder_t *encoder, bool success, bool received, struct encoder_packet *pkt)
{
	if (success) {
		send_off_encoder_packet(encoder, true, received, pkt);
		return;
	}

	blog(LOG_ERROR, "Error encoding with GPU texture encoder '%s'", encoder->context.name);
	obs_encoder_signal_failure(encoder);
}

void send_off_encoder_packet(obs_encoder_t *encoder, bool success, bool received, struct encoder_packet *pkt)
{
	if (!success) {
		blog(LOG_ERROR, "Error encoding with encoder '%s'", encoder->context.name);
		full_stop(encoder);
		return;
	}

	if (received) {
		if (!encoder->first_received) {
			encoder->offset_usec = packet_dts_usec(pkt);
			encoder->first_received = true;
		}

		/* we use system time here to ensure sync with other encoders,
		 * you do not want to use relative timestamps here */
		pkt->dts_usec = encoder->start_ts / 1000 + packet_dts_usec(pkt) - encoder->offset_usec;
		pkt->sys_dts_usec = pkt->dts_usec;

		pthread_mutex_lock(&encoder->pause.mutex);
		pkt->sys_dts_usec += encoder->pause.ts_offset / 1000;
		pthread_mutex_unlock(&encoder->pause.mutex);

		/* Find the encoder packet timing entry in the encoder
		 * timing array with the corresponding PTS value, then remove
		 * the entry from the array to ensure it doesn't continuously fill.
		 */
		struct encoder_packet_time ept_local;
		struct encoder_packet_time *ept = NULL;
		bool found_ept = false;
		if (pkt->type == OBS_ENCODER_VIDEO) {
			for (size_t i = encoder->encoder_packet_times.num; i > 0; i--) {
				ept = &encoder->encoder_packet_times.array[i - 1];
				if (ept->pts == pkt->pts) {
					ept_local = *ept;
					da_erase(encoder->encoder_packet_times, i - 1);
					found_ept = true;
					break;
				}
			}
			if (!found_ept)
				blog(LOG_DEBUG, "%s: Encoder packet timing for PTS %" PRId64 " not found", __FUNCTION__,
				     pkt->pts);
		}

		const bool audio_packet = encoder->info.type == OBS_ENCODER_AUDIO;
		const bool video_packet = pkt->type == OBS_ENCODER_VIDEO;
		uint64_t audio_dispatch_start_ns = 0;
		uint64_t video_dispatch_start_ns = 0;
		size_t audio_callback_count = 0;
		size_t video_callback_count = 0;
		if (audio_packet) {
			pthread_mutex_lock(&encoder->audio_stats_mutex);
			encoder->audio_stats.packets_produced++;
			encoder->audio_stats.bytes_produced += pkt->size;
			pthread_mutex_unlock(&encoder->audio_stats_mutex);
			audio_dispatch_start_ns = os_gettime_ns();
		}
		if (video_packet)
			video_dispatch_start_ns = os_gettime_ns();

		pthread_mutex_lock(&encoder->callbacks_mutex);
		if (audio_packet)
			audio_callback_count = encoder->callbacks.num;
		if (video_packet)
			video_callback_count = encoder->callbacks.num;

		for (size_t i = encoder->callbacks.num; i > 0; i--) {
			struct encoder_callback *cb;
			cb = encoder->callbacks.array + (i - 1);
			send_packet(encoder, cb, pkt, found_ept ? &ept_local : NULL);
		}

		pthread_mutex_unlock(&encoder->callbacks_mutex);
		if (audio_packet) {
			const uint64_t elapsed_ns = os_gettime_ns() - audio_dispatch_start_ns;
			pthread_mutex_lock(&encoder->audio_stats_mutex);
			encoder->audio_stats.packet_dispatches++;
			encoder->audio_stats.packet_callback_invocations += audio_callback_count;
			encoder->audio_stats.packet_dispatch_time_ns_total += elapsed_ns;
			if (elapsed_ns > encoder->audio_stats.packet_dispatch_time_ns_max)
				encoder->audio_stats.packet_dispatch_time_ns_max = elapsed_ns;
			pthread_mutex_unlock(&encoder->audio_stats_mutex);
		}
		if (video_packet) {
			const uint64_t elapsed_ns = os_gettime_ns() - video_dispatch_start_ns;
			pthread_mutex_lock(&encoder->video_packet_stats_mutex);
			encoder->video_packet_packets_received++;
			encoder->video_packet_bytes_received += pkt->size;
			if (video_callback_count) {
				encoder->video_packet_dispatches++;
				encoder->video_packet_dispatch_time_ns_total += elapsed_ns;
				if (elapsed_ns > encoder->video_packet_dispatch_time_ns_max)
					encoder->video_packet_dispatch_time_ns_max = elapsed_ns;
			}
			encoder->video_packet_callback_invocations += video_callback_count;
			pthread_mutex_unlock(&encoder->video_packet_stats_mutex);
		}

		// Count number of video frames successfully encoded
		if (pkt->type == OBS_ENCODER_VIDEO)
			encoder->encoded_frames++;
	}
}

static void flush_encoder(struct obs_encoder *encoder)
{
	if (!encoder->info.flush || !encoder->context.data)
		return;

	for (;;) {
		struct encoder_packet packet = {0};
		bool received = false;

		/* PTS remains in source-frame ticks; the divisor changes the step, not the time base. */
		packet.timebase_num = encoder->timebase_num;
		packet.timebase_den = encoder->timebase_den;
		packet.encoder = encoder;

		const bool audio_encoder = encoder->info.type == OBS_ENCODER_AUDIO;
		const uint64_t flush_start_ns = audio_encoder ? os_gettime_ns() : 0;
		const bool flush_success = encoder->info.flush(encoder->context.data, &packet, &received);
		if (audio_encoder) {
			const uint64_t elapsed_ns = os_gettime_ns() - flush_start_ns;
			pthread_mutex_lock(&encoder->audio_stats_mutex);
			encoder->audio_stats.flush_calls++;
			encoder->audio_stats.flush_time_ns_total += elapsed_ns;
			if (elapsed_ns > encoder->audio_stats.flush_time_ns_max)
				encoder->audio_stats.flush_time_ns_max = elapsed_ns;
			if (!flush_success)
				encoder->audio_stats.flush_failures++;
			else if (received)
				encoder->audio_stats.flush_packets++;
			else
				encoder->audio_stats.flush_drained++;
			pthread_mutex_unlock(&encoder->audio_stats_mutex);
		}
		if (!flush_success) {
			blog(LOG_ERROR, "Encoder '%s' failed while flushing delayed packets", encoder->context.name);
			break;
		}
		if (!received)
			break;
		send_off_encoder_packet(encoder, true, true, &packet);
	}
}

static const char *do_encode_name = "do_encode";
static void log_audio_pipeline_stats(obs_encoder_t *encoder)
{
	struct obs_encoder_audio_stats stats = {0};
	if (!obs_encoder_get_audio_stats(encoder, &stats))
		return;
	const uint64_t encode_avg = stats.encode_calls ? stats.encode_time_ns_total / stats.encode_calls / 1000 : 0;
	const uint64_t dispatch_avg = stats.packet_dispatches ? stats.packet_dispatch_time_ns_total / stats.packet_dispatches / 1000 : 0;
	const uint64_t receive_avg = stats.input_callbacks ? stats.receive_callback_time_ns_total / stats.input_callbacks / 1000 : 0;
	const uint64_t flush_avg = stats.flush_calls ? stats.flush_time_ns_total / stats.flush_calls / 1000 : 0;
	blog(LOG_INFO,
	     "Audio encoder pipeline summary: encoder='%s' sample_rate=%u frame_size=%zu "
	     "input_callbacks=%" PRIu64 " input_samples=%" PRIu64 " paused_samples=%" PRIu64
	     " sync_wait_callbacks=%" PRIu64 " sync_wait_samples=%" PRIu64
	     " buffered_samples=%" PRIu64 " peak_buffered_samples=%" PRIu64
	     " trailing_samples_on_stop=%" PRIu64 " encode_calls=%" PRIu64
	     " encode_samples=%" PRIu64 " encode_failures=%" PRIu64
	     " encode_time_us(avg/max)=%" PRIu64 "/%" PRIu64
	     " packets_produced=%" PRIu64 " bytes_produced=%" PRIu64
	     " packet_dispatches=%" PRIu64 " packet_callback_invocations=%" PRIu64
	     " packet_dispatch_us(avg/max)=%" PRIu64 "/%" PRIu64
	     " receive_callback_us(avg/max)=%" PRIu64 "/%" PRIu64
	     " flush_calls=%" PRIu64 " flush_packets=%" PRIu64
	     " flush_failures=%" PRIu64 " flush_drained=%" PRIu64
	     " flush_time_us(avg/max)=%" PRIu64 "/%" PRIu64,
	     obs_encoder_get_name(encoder), obs_encoder_get_sample_rate(encoder), obs_encoder_get_frame_size(encoder),
	     stats.input_callbacks, stats.input_samples, stats.paused_samples,
	     stats.sync_wait_callbacks, stats.sync_wait_samples,
	     stats.buffered_samples, stats.peak_buffered_samples, stats.trailing_samples_on_stop,
	     stats.encode_calls, stats.encode_samples, stats.encode_failures, encode_avg, stats.encode_time_ns_max / 1000,
	     stats.packets_produced, stats.bytes_produced, stats.packet_dispatches, stats.packet_callback_invocations,
	     dispatch_avg, stats.packet_dispatch_time_ns_max / 1000, receive_avg, stats.receive_callback_time_ns_max / 1000,
	     stats.flush_calls, stats.flush_packets, stats.flush_failures, stats.flush_drained, flush_avg,
	     stats.flush_time_ns_max / 1000);
}

bool do_encode(struct obs_encoder *encoder, struct encoder_frame *frame, const uint64_t *frame_cts)
{
	profile_start(do_encode_name);
	if (!encoder->profile_encoder_encode_name)
		encoder->profile_encoder_encode_name =
			profile_store_name(obs_get_profiler_name_store(), "encode(%s)", encoder->context.name);

	struct encoder_packet pkt = {0};
	bool received = false;
	bool success;
	uint64_t fer_ts = 0;

	if (encoder->reconfigure_requested) {
		encoder->reconfigure_requested = false;
		encoder->info.update(encoder->context.data, encoder->context.settings);
	}

	/* cur_pts advances by the divisor in source-frame ticks. */
	pkt.timebase_num = encoder->timebase_num;
	pkt.timebase_den = encoder->timebase_den;
	pkt.encoder = encoder;

	/* Get the frame encode request timestamp. This
	 * needs to be read just before the encode request.
	 */
	fer_ts = os_gettime_ns();

	profile_start(encoder->profile_encoder_encode_name);
	const uint64_t audio_encode_start_ns = encoder->info.type == OBS_ENCODER_AUDIO ? os_gettime_ns() : 0;
	success = encoder->info.encode(encoder->context.data, frame, &pkt, &received);
	if (encoder->info.type == OBS_ENCODER_AUDIO) {
		const uint64_t elapsed_ns = os_gettime_ns() - audio_encode_start_ns;
		pthread_mutex_lock(&encoder->audio_stats_mutex);
		encoder->audio_stats.encode_calls++;
		encoder->audio_stats.encode_samples += frame->frames;
		encoder->audio_stats.encode_time_ns_total += elapsed_ns;
		if (elapsed_ns > encoder->audio_stats.encode_time_ns_max)
			encoder->audio_stats.encode_time_ns_max = elapsed_ns;
		if (!success)
			encoder->audio_stats.encode_failures++;
		pthread_mutex_unlock(&encoder->audio_stats_mutex);
	}
	profile_end(encoder->profile_encoder_encode_name);

	/* Generate and enqueue the frame timing metrics, namely
	 * the CTS (composition time), FER (frame encode request), FERC
	 * (frame encode request complete) and current PTS. PTS is used to
	 * associate the frame timing data with the encode packet. */
	if (frame_cts) {
		struct encoder_packet_time *ept = da_push_back_new(encoder->encoder_packet_times);
		// Get the frame encode request complete timestamp
		if (success) {
			ept->ferc = os_gettime_ns();
		} else {
			// Encode had error, set ferc to 0
			ept->ferc = 0;
		}
		ept->pts = frame->pts;
		ept->cts = *frame_cts;
		ept->fer = fer_ts;
	}
	send_off_encoder_packet(encoder, success, received, &pkt);

	profile_end(do_encode_name);

	return success;
}

static inline bool video_pause_check_internal(struct pause_data *pause, uint64_t ts)
{
	pause->last_video_ts = ts;
	if (!pause->ts_start) {
		return false;
	}

	if (ts == pause->ts_end) {
		pause->ts_start = 0;
		pause->ts_end = 0;

	} else if (ts >= pause->ts_start) {
		return true;
	}

	return false;
}

bool video_pause_check(struct pause_data *pause, uint64_t timestamp)
{
	bool ignore_frame;

	pthread_mutex_lock(&pause->mutex);
	ignore_frame = video_pause_check_internal(pause, timestamp);
	pthread_mutex_unlock(&pause->mutex);

	return ignore_frame;
}

static void encoder_group_new_reconfigure_request(struct obs_encoder_group *group)
{
	group->reconfigure_request += 1;
	group->encoders_updated_next_pts = 0;
	group->encoders_reconfigured = 0;
	group->reconfigure_again = false;
}

void handle_encoder_group_reconfigure_request(obs_encoder_t *encoder)
{
	if (!encoder->encoder_group)
		return;

	struct obs_encoder_group *group = encoder->encoder_group;
	pthread_mutex_lock(&group->mutex);
	bool new_reconfigure_request = encoder->last_reconfigure_request != group->reconfigure_request;
	if (!new_reconfigure_request && group->encoders_updated_next_pts == group->num_encoders_started &&
	    encoder->cur_pts == group->next_pts &&
	    encoder->last_handled_reconfigure_request != encoder->last_reconfigure_request) {
		group->encoders_reconfigured += 1;

		encoder->last_handled_reconfigure_request = encoder->last_reconfigure_request;
		encoder->reconfigure_requested = true;

		if (group->encoders_reconfigured == group->num_encoders_started && group->reconfigure_again)
			encoder_group_new_reconfigure_request(group);

	} else if (new_reconfigure_request || encoder->cur_pts == group->next_pts) {
		encoder->last_reconfigure_request = group->reconfigure_request;

		int64_t overall_timestep = encoder->timebase_num * group->frame_rate_divisors_lcm;

		int64_t next_pts = encoder->cur_pts + encoder->timebase_num * encoder->frame_rate_divisor;

		if (next_pts % overall_timestep != 0)
			next_pts = (next_pts / overall_timestep + 1) * overall_timestep;

		if (next_pts > group->next_pts)
			group->next_pts = next_pts;

		if (new_reconfigure_request)
			group->encoders_updated_next_pts += 1;
	}
	pthread_mutex_unlock(&group->mutex);
}

static void receive_video_failure(void *param)
{
	obs_encoder_t *encoder = param;
	obs_encoder_set_last_error(
		encoder,
		"Raw video frame retention capacity was exhausted. Previously accepted frames were drained, but recording could not retain the next composed frame.");
	obs_encoder_signal_failure(encoder);
}

static const char *receive_video_name = "receive_video";
static void receive_video(void *param, struct video_data *frame)
{
	profile_start(receive_video_name);

	struct obs_encoder *encoder = param;
	struct encoder_frame enc_frame;

	/* Do not submit additional frames after a raw-cache overflow or another
	 * asynchronous failure has already scheduled this encoder's stop. */
	if (os_atomic_load_long(&encoder->failure_stop_generation) != -1)
		goto wait_for_audio;

	if (encoder->encoder_group && !encoder->start_ts) {
		struct obs_encoder_group *group = encoder->encoder_group;
		bool ready = false;
		pthread_mutex_lock(&group->mutex);
		ready = group->start_timestamp == frame->timestamp;
		pthread_mutex_unlock(&group->mutex);
		if (!ready)
			goto wait_for_audio;
	}

	if (!encoder->first_received && encoder->paired_encoders.num) {
		for (size_t i = 0; i < encoder->paired_encoders.num; i++) {
			obs_encoder_t *paired = obs_weak_encoder_get_encoder(encoder->paired_encoders.array[i]);
			if (!paired)
				continue;

			if (!paired->first_received || paired->first_raw_ts > frame->timestamp) {
				obs_encoder_release(paired);
				goto wait_for_audio;
			}

			obs_encoder_release(paired);
		}
	}

	if (video_pause_check(&encoder->pause, frame->timestamp))
		goto wait_for_audio;

	handle_encoder_group_reconfigure_request(encoder);

	memset(&enc_frame, 0, sizeof(struct encoder_frame));

	for (size_t i = 0; i < MAX_AV_PLANES; i++) {
		enc_frame.data[i] = frame->data[i];
		enc_frame.linesize[i] = frame->linesize[i];
	}

	if (!encoder->start_ts)
		encoder->start_ts = frame->timestamp;

	enc_frame.frames = 1;
	enc_frame.pts = encoder->cur_pts;

	if (do_encode(encoder, &enc_frame, &frame->timestamp))
		encoder->cur_pts += encoder->timebase_num * encoder->frame_rate_divisor;

wait_for_audio:
	profile_end(receive_video_name);
}

static void clear_audio(struct obs_encoder *encoder)
{
	for (size_t i = 0; i < encoder->planes; i++)
		deque_free(&encoder->audio_input_buffer[i]);
}

static inline void push_back_audio(struct obs_encoder *encoder, struct audio_data *data, size_t size,
				   size_t offset_size)
{
	if (offset_size >= size)
		return;

	size -= offset_size;

	/* push in to the circular buffer */
	for (size_t i = 0; i < encoder->planes; i++)
		deque_push_back(&encoder->audio_input_buffer[i], data->data[i] + offset_size, size);
}

static inline size_t calc_offset_size(struct obs_encoder *encoder, uint64_t v_start_ts, uint64_t a_start_ts)
{
	uint64_t offset = v_start_ts - a_start_ts;
	offset = util_mul_div64(offset, encoder->samplerate, 1000000000ULL);
	return (size_t)offset * encoder->blocksize;
}

static void start_from_buffer(struct obs_encoder *encoder, uint64_t v_start_ts)
{
	size_t size = encoder->audio_input_buffer[0].size;
	struct audio_data audio = {0};
	size_t offset_size = 0;

	for (size_t i = 0; i < MAX_AV_PLANES; i++) {
		audio.data[i] = encoder->audio_input_buffer[i].data;
		memset(&encoder->audio_input_buffer[i], 0, sizeof(struct deque));
	}

	if (encoder->first_raw_ts < v_start_ts)
		offset_size = calc_offset_size(encoder, v_start_ts, encoder->first_raw_ts);

	push_back_audio(encoder, &audio, size, offset_size);

	for (size_t i = 0; i < MAX_AV_PLANES; i++)
		bfree(audio.data[i]);
}

static const char *buffer_audio_name = "buffer_audio";
static bool buffer_audio(struct obs_encoder *encoder, struct audio_data *data)
{
	profile_start(buffer_audio_name);

	size_t size = data->frames * encoder->blocksize;
	size_t offset_size = 0;
	bool success = true;

	struct obs_encoder *paired_encoder = NULL;
	/* Audio encoders can only be paired to one video encoder */
	if (encoder->paired_encoders.num) {
		paired_encoder = obs_weak_encoder_get_encoder(encoder->paired_encoders.array[0]);
	}

	if (!encoder->start_ts && paired_encoder) {
		uint64_t end_ts = data->timestamp;
		uint64_t v_start_ts = paired_encoder->start_ts;

		/* no video yet, so don't start audio */
		if (!v_start_ts) {
			success = false;
			goto fail;
		}

		/* audio starting point still not synced with video starting
		 * point, so don't start audio */
		end_ts += util_mul_div64(data->frames, 1000000000ULL, encoder->samplerate);
		if (end_ts <= v_start_ts) {
			success = false;
			goto fail;
		}

		/* ready to start audio, truncate if necessary */
		if (data->timestamp < v_start_ts)
			offset_size = calc_offset_size(encoder, v_start_ts, data->timestamp);
		if (data->timestamp <= v_start_ts)
			clear_audio(encoder);

		encoder->start_ts = v_start_ts;

		/* use currently buffered audio instead */
		if (v_start_ts < data->timestamp) {
			start_from_buffer(encoder, v_start_ts);
		}

	} else if (!encoder->start_ts && !paired_encoder) {
		encoder->start_ts = data->timestamp;
	}

fail:
	push_back_audio(encoder, data, size, offset_size);
	obs_encoder_release(paired_encoder);

	profile_end(buffer_audio_name);
	return success;
}

static bool send_audio_data(struct obs_encoder *encoder)
{
	struct encoder_frame enc_frame;

	memset(&enc_frame, 0, sizeof(struct encoder_frame));

	for (size_t i = 0; i < encoder->planes; i++) {
		deque_pop_front(&encoder->audio_input_buffer[i], encoder->audio_output_buffer[i],
				encoder->framesize_bytes);

		enc_frame.data[i] = encoder->audio_output_buffer[i];
		enc_frame.linesize[i] = (uint32_t)encoder->framesize_bytes;
	}

	enc_frame.frames = (uint32_t)encoder->framesize;
	enc_frame.pts = encoder->cur_pts;

	if (!do_encode(encoder, &enc_frame, NULL))
		return false;

	encoder->cur_pts += encoder->framesize;
	return true;
}

static void pause_audio(struct pause_data *pause, struct audio_data *data, size_t sample_rate)
{
	uint64_t cutoff_frames = pause->ts_start - data->timestamp;
	cutoff_frames = ns_to_audio_frames(sample_rate, cutoff_frames);

	data->frames = (uint32_t)cutoff_frames;
}

static void unpause_audio(struct pause_data *pause, struct audio_data *data, size_t sample_rate)
{
	uint64_t cutoff_frames = pause->ts_end - data->timestamp;
	cutoff_frames = ns_to_audio_frames(sample_rate, cutoff_frames);

	for (size_t i = 0; i < MAX_AV_PLANES; i++) {
		if (!data->data[i])
			break;
		data->data[i] += cutoff_frames * sizeof(float);
	}

	data->timestamp = pause->ts_start;
	data->frames = data->frames - (uint32_t)cutoff_frames;
	pause->ts_start = 0;
	pause->ts_end = 0;
}

static inline bool audio_pause_check_internal(struct pause_data *pause, struct audio_data *data, size_t sample_rate)
{
	uint64_t end_ts;

	if (!pause->ts_start) {
		return false;
	}

	end_ts = data->timestamp + audio_frames_to_ns(sample_rate, data->frames);

	if (pause->ts_start >= data->timestamp) {
		if (pause->ts_start <= end_ts) {
			pause_audio(pause, data, sample_rate);
			return !data->frames;
		}

	} else {
		if (pause->ts_end >= data->timestamp && pause->ts_end <= end_ts) {
			unpause_audio(pause, data, sample_rate);
			return !data->frames;
		}

		return true;
	}

	return false;
}

bool audio_pause_check(struct pause_data *pause, struct audio_data *data, size_t sample_rate)
{
	bool ignore_audio;

	pthread_mutex_lock(&pause->mutex);
	ignore_audio = audio_pause_check_internal(pause, data, sample_rate);
	data->timestamp -= pause->ts_offset;
	pthread_mutex_unlock(&pause->mutex);

	return ignore_audio;
}

static const char *receive_audio_name = "receive_audio";
static void receive_audio(void *param, size_t mix_idx, struct audio_data *in)
{
	const uint64_t callback_start_ns = os_gettime_ns();
	profile_start(receive_audio_name);
	struct obs_encoder *encoder = param;
	struct audio_data audio = *in;
	const uint32_t input_samples = audio.frames;
	uint64_t paused_samples = 0, peak_buffered_samples = 0;
	bool sync_wait = false;
	if (!encoder->first_received) {
		encoder->first_raw_ts = audio.timestamp;
		encoder->first_received = true;
		clear_audio(encoder);
	}
	if (audio_pause_check(&encoder->pause, &audio, encoder->samplerate)) {
		paused_samples = input_samples;
		goto end;
	}
	paused_samples = input_samples - audio.frames;
	if (!buffer_audio(encoder, &audio)) {
		sync_wait = true;
		peak_buffered_samples = audio_buffered_samples(encoder);
		goto end;
	}
	peak_buffered_samples = audio_buffered_samples(encoder);
	while (encoder->audio_input_buffer[0].size >= encoder->framesize_bytes) {
		if (!send_audio_data(encoder))
			break;
	}
	UNUSED_PARAMETER(mix_idx);

end:
	{
		const uint64_t buffered = audio_buffered_samples(encoder);
		const uint64_t elapsed_ns = os_gettime_ns() - callback_start_ns;
		pthread_mutex_lock(&encoder->audio_stats_mutex);
		encoder->audio_stats.input_callbacks++;
		encoder->audio_stats.input_samples += input_samples;
		encoder->audio_stats.paused_samples += paused_samples;
		if (sync_wait) {
			encoder->audio_stats.sync_wait_callbacks++;
			encoder->audio_stats.sync_wait_samples += audio.frames;
		}
		encoder->audio_stats.buffered_samples = buffered;
		if (peak_buffered_samples > encoder->audio_stats.peak_buffered_samples)
			encoder->audio_stats.peak_buffered_samples = peak_buffered_samples;
		if (buffered > encoder->audio_stats.peak_buffered_samples)
			encoder->audio_stats.peak_buffered_samples = buffered;
		encoder->audio_stats.receive_callback_time_ns_total += elapsed_ns;
		if (elapsed_ns > encoder->audio_stats.receive_callback_time_ns_max)
			encoder->audio_stats.receive_callback_time_ns_max = elapsed_ns;
		pthread_mutex_unlock(&encoder->audio_stats_mutex);
	}
	profile_end(receive_audio_name);
}

void obs_encoder_add_output(struct obs_encoder *encoder, struct obs_output *output)
{
	if (!encoder || !output)
		return;

	pthread_mutex_lock(&encoder->outputs_mutex);
	da_push_back(encoder->outputs, &output);
	pthread_mutex_unlock(&encoder->outputs_mutex);
}

void obs_encoder_remove_output(struct obs_encoder *encoder, struct obs_output *output)
{
	if (!encoder || !output)
		return;

	pthread_mutex_lock(&encoder->outputs_mutex);
	da_erase_item(encoder->outputs, &output);
	pthread_mutex_unlock(&encoder->outputs_mutex);
}

void obs_encoder_packet_create_instance(struct encoder_packet *dst, const struct encoder_packet *src)
{
	long *p_refs;

	*dst = *src;
	p_refs = bmalloc(src->size + sizeof(long));
	dst->data = (void *)(p_refs + 1);
	*p_refs = 1;
	memcpy(dst->data, src->data, src->size);
}

void obs_encoder_packet_ref(struct encoder_packet *dst, struct encoder_packet *src)
{
	if (!src)
		return;

	if (src->data) {
		long *p_refs = ((long *)src->data) - 1;
		os_atomic_inc_long(p_refs);
	}

	*dst = *src;
}

void obs_encoder_packet_release(struct encoder_packet *pkt)
{
	if (!pkt)
		return;

	if (pkt->data) {
		long *p_refs = ((long *)pkt->data) - 1;
		if (os_atomic_dec_long(p_refs) == 0)
			bfree(p_refs);
	}

	memset(pkt, 0, sizeof(struct encoder_packet));
}

void obs_encoder_set_preferred_video_format(obs_encoder_t *encoder, enum video_format format)
{
	if (!encoder || encoder->info.type != OBS_ENCODER_VIDEO)
		return;

	encoder->preferred_format = format;
}

enum video_format obs_encoder_get_preferred_video_format(const obs_encoder_t *encoder)
{
	if (!encoder || encoder->info.type != OBS_ENCODER_VIDEO)
		return VIDEO_FORMAT_NONE;

	return encoder->preferred_format;
}

void obs_encoder_set_preferred_color_space(obs_encoder_t *encoder, enum video_colorspace colorspace)
{
	if (!encoder || encoder->info.type != OBS_ENCODER_VIDEO)
		return;

	encoder->preferred_space = colorspace;
}

enum video_colorspace obs_encoder_get_preferred_color_space(const obs_encoder_t *encoder)
{
	if (!encoder || encoder->info.type != OBS_ENCODER_VIDEO)
		return VIDEO_CS_DEFAULT;

	return encoder->preferred_space;
}

void obs_encoder_set_preferred_range(obs_encoder_t *encoder, enum video_range_type range)
{
	if (!encoder || encoder->info.type != OBS_ENCODER_VIDEO)
		return;

	encoder->preferred_range = range;
}

enum video_range_type obs_encoder_get_preferred_range(const obs_encoder_t *encoder)
{
	if (!encoder || encoder->info.type != OBS_ENCODER_VIDEO)
		return VIDEO_RANGE_DEFAULT;

	return encoder->preferred_range;
}

void obs_encoder_release(obs_encoder_t *encoder)
{
	if (!encoder)
		return;

	obs_weak_encoder_t *control = get_weak(encoder);
	if (obs_ref_release(&control->ref)) {
		// The order of operations is important here since
		// get_context_by_name in obs.c relies on weak refs
		// being alive while the context is listed
		obs_encoder_destroy(encoder);
		obs_weak_encoder_release(control);
	}
}

void obs_weak_encoder_addref(obs_weak_encoder_t *weak)
{
	if (!weak)
		return;

	obs_weak_ref_addref(&weak->ref);
}

void obs_weak_encoder_release(obs_weak_encoder_t *weak)
{
	if (!weak)
		return;

	if (obs_weak_ref_release(&weak->ref))
		bfree(weak);
}

obs_encoder_t *obs_encoder_get_ref(obs_encoder_t *encoder)
{
	if (!encoder)
		return NULL;

	return obs_weak_encoder_get_encoder(get_weak(encoder));
}

obs_weak_encoder_t *obs_encoder_get_weak_encoder(obs_encoder_t *encoder)
{
	if (!encoder)
		return NULL;

	obs_weak_encoder_t *weak = get_weak(encoder);
	obs_weak_encoder_addref(weak);
	return weak;
}

obs_encoder_t *obs_weak_encoder_get_encoder(obs_weak_encoder_t *weak)
{
	if (!weak)
		return NULL;

	if (obs_weak_ref_get_ref(&weak->ref))
		return weak->encoder;

	return NULL;
}

bool obs_weak_encoder_references_encoder(obs_weak_encoder_t *weak, obs_encoder_t *encoder)
{
	return weak && encoder && weak->encoder == encoder;
}

void *obs_encoder_get_type_data(obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_encoder_get_type_data") ? encoder->orig_info.type_data : NULL;
}

const char *obs_encoder_get_id(const obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_encoder_get_id") ? encoder->orig_info.id : NULL;
}

uint32_t obs_get_encoder_caps(const char *encoder_id)
{
	struct obs_encoder_info *info = find_encoder(encoder_id);
	return info ? info->caps : 0;
}

uint32_t obs_encoder_get_caps(const obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_encoder_get_caps") ? encoder->orig_info.caps : 0;
}

bool obs_encoder_paused(const obs_encoder_t *encoder)
{
	return obs_encoder_valid(encoder, "obs_encoder_paused") ? os_atomic_load_bool(&encoder->paused) : false;
}

const char *obs_encoder_get_last_error(obs_encoder_t *encoder)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_get_last_error"))
		return NULL;

	return encoder->last_error_message;
}

void obs_encoder_set_last_error(obs_encoder_t *encoder, const char *message)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_last_error"))
		return;

	if (encoder->last_error_message)
		bfree(encoder->last_error_message);

	if (message)
		encoder->last_error_message = bstrdup(message);
	else
		encoder->last_error_message = NULL;
}

uint64_t obs_encoder_get_pause_offset(const obs_encoder_t *encoder)
{
	return encoder ? encoder->pause.ts_offset : 0;
}

bool obs_encoder_has_roi(const obs_encoder_t *encoder)
{
	return encoder->roi.num > 0;
}

bool obs_encoder_add_roi(obs_encoder_t *encoder, const struct obs_encoder_roi *roi)
{
	if (!roi)
		return false;
	if (!(encoder->info.caps & OBS_ENCODER_CAP_ROI))
		return false;
	/* Area smaller than the smallest possible block (16x16) */
	if (roi->bottom - roi->top < 16 || roi->right - roi->left < 16)
		return false;
	/* Other invalid ROIs */
	if (roi->priority < -1.0f || roi->priority > 1.0f)
		return false;

	pthread_mutex_lock(&encoder->roi_mutex);
	da_push_back(encoder->roi, roi);
	encoder->roi_increment++;
	pthread_mutex_unlock(&encoder->roi_mutex);

	return true;
}

void obs_encoder_clear_roi(obs_encoder_t *encoder)
{
	if (!encoder->roi.num)
		return;
	pthread_mutex_lock(&encoder->roi_mutex);
	da_clear(encoder->roi);
	encoder->roi_increment++;
	pthread_mutex_unlock(&encoder->roi_mutex);
}

void obs_encoder_enum_roi(obs_encoder_t *encoder, void (*enum_proc)(void *, struct obs_encoder_roi *), void *param)
{
	float scale_x = 0;
	float scale_y = 0;

	/* Scale ROI passed to callback to output size */
	if (encoder->scaled_height && encoder->scaled_width) {
		const uint32_t width = video_output_get_width(encoder->media);
		const uint32_t height = video_output_get_height(encoder->media);

		if (!width || !height)
			return;

		scale_x = (float)encoder->scaled_width / (float)width;
		scale_y = (float)encoder->scaled_height / (float)height;
	}

	pthread_mutex_lock(&encoder->roi_mutex);

	size_t idx = encoder->roi.num;
	while (idx) {
		struct obs_encoder_roi *roi = &encoder->roi.array[--idx];

		if (scale_x > 0 && scale_y > 0) {
			struct obs_encoder_roi scaled_roi = {
				.top = (uint32_t)((float)roi->top * scale_y),
				.bottom = (uint32_t)((float)roi->bottom * scale_y),
				.left = (uint32_t)((float)roi->left * scale_x),
				.right = (uint32_t)((float)roi->right * scale_x),
				.priority = roi->priority,
			};

			enum_proc(param, &scaled_roi);
		} else {
			enum_proc(param, roi);
		}
	}

	pthread_mutex_unlock(&encoder->roi_mutex);
}

uint32_t obs_encoder_get_roi_increment(const obs_encoder_t *encoder)
{
	return encoder->roi_increment;
}

bool obs_encoder_set_group(obs_encoder_t *encoder, obs_encoder_group_t *group)
{
	if (!obs_encoder_valid(encoder, "obs_encoder_set_group"))
		return false;

	if (obs_encoder_active(encoder)) {
		blog(LOG_ERROR, "obs_encoder_set_group: encoder '%s' is already active", obs_encoder_get_name(encoder));
		return false;
	}

	if (encoder->encoder_group) {
		struct obs_encoder_group *old_group = encoder->encoder_group;
		pthread_mutex_lock(&old_group->mutex);
		if (old_group->num_encoders_started) {
			pthread_mutex_unlock(&old_group->mutex);
			blog(LOG_ERROR, "obs_encoder_set_group: encoder '%s' existing group has started encoders",
			     obs_encoder_get_name(encoder));
			return false;
		}
		da_erase_item(old_group->encoders, &encoder);
		obs_encoder_release(encoder);
		pthread_mutex_unlock(&old_group->mutex);
	}

	if (!group)
		return true;

	pthread_mutex_lock(&group->mutex);

	if (group->num_encoders_started) {
		pthread_mutex_unlock(&group->mutex);
		blog(LOG_ERROR, "obs_encoder_set_group: specified group has started encoders");
		return false;
	}

	obs_encoder_t *ref = obs_encoder_get_ref(encoder);
	if (!ref) {
		pthread_mutex_unlock(&group->mutex);
		return false;
	}
	da_push_back(group->encoders, &ref);
	encoder->encoder_group = group;

	pthread_mutex_unlock(&group->mutex);

	return true;
}

obs_encoder_group_t *obs_encoder_group_create()
{
	struct obs_encoder_group *group = bzalloc(sizeof(struct obs_encoder_group));

	pthread_mutex_init_value(&group->mutex);
	if (pthread_mutex_init(&group->mutex, NULL) != 0) {
		bfree(group);
		return NULL;
	}

	return group;
}

void obs_encoder_group_actually_destroy(obs_encoder_group_t *group)
{
	for (size_t i = 0; i < group->encoders.num; i++) {
		struct obs_encoder *encoder = group->encoders.array[i];
		encoder->encoder_group = NULL;
		obs_encoder_release(encoder);
	}

	da_free(group->encoders);
	pthread_mutex_unlock(&group->mutex);
	pthread_mutex_destroy(&group->mutex);

	bfree(group);
}

void obs_encoder_group_destroy(obs_encoder_group_t *group)
{
	if (!group)
		return;

	pthread_mutex_lock(&group->mutex);

	if (group->num_encoders_started) {
		group->destroy_on_stop = true;
		pthread_mutex_unlock(&group->mutex);
		return;
	}

	obs_encoder_group_actually_destroy(group);
}

bool obs_encoder_video_tex_active(const obs_encoder_t *encoder, enum video_format format)
{
	struct obs_core_video_mix *mix = get_mix_for_video(encoder->media);

	if (format == VIDEO_FORMAT_NV12)
		return mix->using_nv12_tex;
	if (format == VIDEO_FORMAT_P010)
		return mix->using_p010_tex;

	return false;
}

uint32_t obs_encoder_get_priming_samples(const obs_encoder_t *encoder)
{
	if (encoder->info.get_priming_samples) {
		return encoder->info.get_priming_samples(encoder->context.data);
	}

	return 0;
}
