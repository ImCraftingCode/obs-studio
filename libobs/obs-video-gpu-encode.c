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

#include "obs-internal.h"

void handle_encoder_group_reconfigure_request(obs_encoder_t *encoder);

#define NBSP "\xC2\xA0"
static const char *gpu_encode_frame_name = "gpu_encode_frame";
static void *gpu_encode_thread(void *data)
{
	struct obs_core_video_mix *video = data;
	const uint64_t interval = video_output_get_frame_time(video->video);
	DARRAY(obs_encoder_t *) encoders;
	int wait_frames = NUM_ENCODE_TEXTURE_FRAMES_TO_WAIT;

	da_init(encoders);

	os_set_thread_name("obs gpu encode thread");
	const char *gpu_encode_thread_name = profile_store_name(
		obs_get_profiler_name_store(), "obs_gpu_encode_thread(%g" NBSP "ms)", interval / 1000000.);
	profile_register_root(gpu_encode_thread_name, interval);

	for (;;) {
		bool stopping = os_atomic_load_bool(&video->gpu_encode_stop);
		if (!stopping && os_sem_wait(video->gpu_encode_semaphore) != 0)
			break;
		stopping = os_atomic_load_bool(&video->gpu_encode_stop);

		/* The warm-up is a queue-consumer delay, not a frame discard. During
		 * shutdown every already-accepted descriptor is drained immediately. */
		if (wait_frames && !stopping &&
		    !os_atomic_load_bool(&video->gpu_encoder_overflowed) &&
		    !os_atomic_load_bool(&video->gpu_encoder_drain_requested)) {
			wait_frames--;
			continue;
		}

		struct obs_tex_frame tf = {0};
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		if (video->gpu_encoder_queue.size < sizeof(tf)) {
			const bool report_overflow = os_atomic_load_bool(&video->gpu_encoder_overflowed) &&
						     !video->gpu_encoder_failure_reported;
			const bool should_exit = stopping;
			if (report_overflow) {
				video->gpu_encoder_failure_reported = true;
				for (size_t i = 0; i < video->gpu_encoders.num; i++) {
					obs_encoder_t *candidate = video->gpu_encoders.array[i];
					/* Do not queue a second stop for an encoder whose stop
					 * boundary or failure task is already in progress. */
					if (candidate->gpu_encode_stop_pending ||
					    os_atomic_load_long(&candidate->failure_stop_generation) != -1)
						continue;
					obs_encoder_t *encoder = obs_encoder_get_ref(candidate);
					if (encoder)
						da_push_back(encoders, &encoder);
				}
			}
			pthread_mutex_unlock(&video->gpu_encoder_mutex);

			if (report_overflow) {
				for (size_t i = 0; i < encoders.num; i++) {
					obs_encoder_t *encoder = encoders.array[i];
					obs_encoder_set_last_error(
						encoder,
						"The GPU recording frame queue could not retain a newly composed frame. Recording was stopped rather than silently dropping frame content.");
					obs_encoder_signal_failure(encoder);
					obs_encoder_release(encoder);
				}
				da_resize(encoders, 0);
			}

			os_event_signal(video->gpu_encode_inactive);
			if (should_exit)
				break;
			continue;
		}

		deque_pop_front(&video->gpu_encoder_queue, &tf, sizeof(tf));
		video->gpu_encoder_active_sequence = tf.sequence;
		const uint64_t timestamp = tf.timestamp;
		uint64_t lock_key = tf.lock_key;
		uint64_t next_key = tf.lock_key;
		size_t lock_count = 0;
		uint64_t fer_ts = 0;
		bool texture_reusable = true;

		video_output_inc_texture_frames(video->video);

		for (size_t i = 0; i < video->gpu_encoders.num; i++) {
			obs_encoder_t *encoder = video->gpu_encoders.array[i];
			if (encoder->gpu_encode_stop_pending && tf.sequence > encoder->gpu_encode_stop_sequence)
				continue;

			encoder = obs_encoder_get_ref(encoder);
			if (!encoder)
				continue;

			/* Once a failure task is queued, this encoder must not be
			 * invoked again while the deferred shutdown is pending. */
			if (os_atomic_load_long(&encoder->failure_stop_generation) != -1) {
				obs_encoder_release(encoder);
				continue;
			}

			da_push_back(encoders, &encoder);
		}
		pthread_mutex_unlock(&video->gpu_encoder_mutex);

		profile_start(gpu_encode_thread_name);
		os_event_reset(video->gpu_encode_inactive);

		for (size_t i = 0; i < encoders.num; i++) {
			struct encoder_packet pkt = {0};
			bool received = false;
			bool success = false;
			bool texture_returned = false;
			bool frame_submitted = false;
			uint32_t skip = 0;

			obs_encoder_t *encoder = encoders.array[i];
			obs_weak_encoder_t **paired = encoder->paired_encoders.array;
			size_t num_paired = encoder->paired_encoders.num;

			pkt.timebase_num = encoder->timebase_num * encoder->frame_rate_divisor;
			pkt.timebase_den = encoder->timebase_den;
			pkt.encoder = encoder;

			if (encoder->encoder_group && !encoder->start_ts) {
				struct obs_encoder_group *group = encoder->encoder_group;
				bool ready = false;
				pthread_mutex_lock(&group->mutex);
				ready = group->start_timestamp == timestamp;
				pthread_mutex_unlock(&group->mutex);
				if (!ready)
					continue;
			}

			if (!encoder->first_received && num_paired) {
				bool wait_for_audio = false;

				for (size_t idx = 0; !wait_for_audio && idx < num_paired; idx++) {
					obs_encoder_t *enc = obs_weak_encoder_get_encoder(paired[idx]);
					if (!enc)
						continue;

					if (!enc->first_received || enc->first_raw_ts > timestamp)
						wait_for_audio = true;

					obs_encoder_release(enc);
				}

				if (wait_for_audio)
					continue;
			}

			if (video_pause_check(&encoder->pause, timestamp))
				continue;

			/* Align encoders which are configured to use a divisor of the
			 * composed frame rate. */
			skip = encoder->frame_rate_divisor_counter++;
			if (encoder->frame_rate_divisor_counter == encoder->frame_rate_divisor)
				encoder->frame_rate_divisor_counter = 0;
			if (skip)
				continue;

			handle_encoder_group_reconfigure_request(encoder);

			if (encoder->reconfigure_requested) {
				encoder->reconfigure_requested = false;
				encoder->info.update(encoder->context.data, encoder->context.settings);
			}

			if (!encoder->start_ts)
				encoder->start_ts = timestamp;

			if (++lock_count == encoders.num)
				next_key = 0;
			else
				next_key++;

			fer_ts = os_gettime_ns();

			profile_start(gpu_encode_frame_name);
			if (encoder->info.encode_texture3 || encoder->info.encode_texture2) {
				struct encoder_texture tex = {0};

				tex.handle = tf.handle;
				tex.tex[0] = tf.tex;
				tex.tex[1] = tf.tex_uv;
				tex.tex[2] = NULL;
				if (encoder->info.encode_texture3) {
					success = encoder->info.encode_texture3(encoder->context.data, &tex, encoder->cur_pts,
										lock_key, &next_key, &pkt, &received,
										&texture_returned, &frame_submitted);
				} else {
					success = encoder->info.encode_texture2(encoder->context.data, &tex,
										encoder->cur_pts, lock_key, &next_key, &pkt,
										&received, &texture_returned);
					frame_submitted = success;
				}
			} else {
				success = encoder->info.encode_texture(encoder->context.data, tf.handle,
								       encoder->cur_pts, lock_key, &next_key, &pkt,
								       &received, &texture_returned);
				frame_submitted = success;
			}
			profile_end(gpu_encode_frame_name);

			if (tf.timestamp && frame_submitted) {
				struct encoder_packet_time *ept = da_push_back_new(encoder->encoder_packet_times);
				ept->ferc = success ? os_gettime_ns() : 0;
				ept->pts = encoder->cur_pts;
				ept->cts = tf.timestamp;
				ept->fer = fer_ts;
			}

			if (!texture_returned) {
				if (success)
					blog(LOG_ERROR,
					     "GPU texture encoder '%s' reported success without returning texture ownership.",
					     encoder->context.name);
				send_off_encoder_packet_gpu(encoder, false, false, &pkt);
				texture_reusable = false;
				break;
			}

			send_off_encoder_packet_gpu(encoder, success, received, &pkt);
			lock_key = next_key;

			/* A backend may retain this frame in its own bounded queue.
			 * Only an accepted frame consumes an encoder PTS. */
			if (frame_submitted)
				encoder->cur_pts += encoder->timebase_num * encoder->frame_rate_divisor;
		}

		pthread_mutex_lock(&video->gpu_encoder_mutex);
		tf.lock_key = next_key;

		if (!texture_reusable) {
			deque_push_back(&video->gpu_encoder_retired_queue, &tf, sizeof(tf));
			os_atomic_set_bool(&video->gpu_encoder_overflowed, true);
			/* The failed resource also represents its duplicated timestamps. */
			video->gpu_encoder_completed_sequence = tf.sequence + (uint64_t)(tf.count > 0 ? tf.count - 1 : 0);
		} else if (--tf.count) {
			tf.timestamp += interval;
			tf.sequence++;
			deque_push_front(&video->gpu_encoder_queue, &tf, sizeof(tf));
			video_output_inc_texture_skipped_frames(video->video);
			video->gpu_encoder_completed_sequence = tf.sequence - 1;
		} else {
			deque_push_back(&video->gpu_encoder_avail_queue, &tf, sizeof(tf));
			video->gpu_encoder_completed_sequence = tf.sequence;
		}

		video->gpu_encoder_active_sequence = 0;
		pthread_cond_broadcast(&video->gpu_encoder_cond);
		pthread_mutex_unlock(&video->gpu_encoder_mutex);

		/*
		 * Overflow is a drain-and-fail condition. Keep the worker runnable
		 * until every accepted descriptor has completed and the empty-queue
		 * branch can signal encoder failure, even when the overflow wake
		 * itself was consumed to process the final queued frame.
		 */
		if (os_atomic_load_bool(&video->gpu_encoder_overflowed))
			os_sem_post(video->gpu_encode_semaphore);

		os_event_signal(video->gpu_encode_inactive);
		for (size_t i = 0; i < encoders.num; i++)
			obs_encoder_release(encoders.array[i]);
		da_resize(encoders, 0);

		profile_end(gpu_encode_thread_name);
		profile_reenable_thread();
	}

	da_free(encoders);
	return NULL;
}

bool init_gpu_encoding(struct obs_core_video_mix *video)
{
	const struct video_output_info *info = video_output_get_info(video->video);
	bool semaphore_initialized = false;
	bool inactive_event_initialized = false;

	/*
	 * Size shared surfaces from the output dimensions and format. The budget
	 * measures nominal image payload; graphics drivers may add pitch and
	 * allocation metadata. A hard count cap limits per-frame bookkeeping.
	 */
	const uint64_t pixels = (uint64_t)info->width * (uint64_t)info->height;
	const uint64_t bytes_per_pixel_x2 = info->format == VIDEO_FORMAT_P010 ? 6ULL : 3ULL;
	if (!pixels || pixels > UINT64_MAX / bytes_per_pixel_x2)
		return false;
	const uint64_t payload_bytes_x2 = pixels * bytes_per_pixel_x2;
	const uint64_t frame_bytes = payload_bytes_x2 / 2ULL + payload_bytes_x2 % 2ULL;
	if (!frame_bytes)
		return false;

	size_t encode_texture_count =
		(size_t)(GPU_ENCODE_TEXTURE_BUDGET_BYTES / frame_bytes);
	if (!encode_texture_count)
		encode_texture_count = 1;
	if (encode_texture_count > MAX_ENCODE_TEXTURES)
		encode_texture_count = MAX_ENCODE_TEXTURES;

	video->gpu_encode_stop = false;
	video->gpu_encoder_next_sequence = 0;
	video->gpu_encoder_completed_sequence = 0;
	video->gpu_encoder_active_sequence = 0;
	video->gpu_encoder_producers = 0;
	os_atomic_set_bool(&video->gpu_encoder_overflowed, false);
	os_atomic_set_bool(&video->gpu_encoder_drain_requested, false);
	video->gpu_encoder_failure_reported = false;

	deque_reserve(&video->gpu_encoder_avail_queue, encode_texture_count);
	for (size_t i = 0; i < encode_texture_count; i++) {
		gs_texture_t *tex = NULL;
		gs_texture_t *tex_uv = NULL;

		if (info->format == VIDEO_FORMAT_P010) {
			gs_texture_create_p010(&tex, &tex_uv, info->width, info->height,
					       GS_RENDER_TARGET | GS_SHARED_KM_TEX);
		} else {
			gs_texture_create_nv12(&tex, &tex_uv, info->width, info->height,
					       GS_RENDER_TARGET | GS_SHARED_KM_TEX);
		}
		if (!tex || !tex_uv) {
			if (tex)
				gs_texture_destroy(tex);
			if (tex_uv)
				gs_texture_destroy(tex_uv);
			goto fail;
		}

#ifdef _WIN32
		uint32_t handle = gs_texture_get_shared_handle(tex);
#else
		uint32_t handle = (uint32_t)-1;
#endif

		struct obs_tex_frame frame = {.tex = tex, .tex_uv = tex_uv, .handle = handle};
		deque_push_back(&video->gpu_encoder_avail_queue, &frame, sizeof(frame));
	}

	if (os_sem_init(&video->gpu_encode_semaphore, 0) != 0)
		goto fail;
	semaphore_initialized = true;
	if (os_event_init(&video->gpu_encode_inactive, OS_EVENT_TYPE_MANUAL) != 0)
		goto fail;
	inactive_event_initialized = true;
	if (pthread_create(&video->gpu_encode_thread, NULL, gpu_encode_thread, video) != 0)
		goto fail;

	os_event_signal(video->gpu_encode_inactive);

	video->gpu_encode_thread_initialized = true;
	return true;

fail:
	/*
	 * Initialization can fail after allocating any prefix of the texture
	 * pool or after creating only one synchronization primitive. Roll back
	 * only primitives whose initialization completed successfully.
	 */
	if (inactive_event_initialized) {
		os_event_destroy(video->gpu_encode_inactive);
		video->gpu_encode_inactive = NULL;
	}
	if (semaphore_initialized) {
		os_sem_destroy(video->gpu_encode_semaphore);
		video->gpu_encode_semaphore = NULL;
	}

	while (video->gpu_encoder_avail_queue.size) {
		struct obs_tex_frame frame;
		deque_pop_front(&video->gpu_encoder_avail_queue, &frame, sizeof(frame));
		gs_texture_destroy(frame.tex);
		gs_texture_destroy(frame.tex_uv);
	}
	deque_free(&video->gpu_encoder_avail_queue);
	return false;
}

void stop_gpu_encoding_thread(struct obs_core_video_mix *video)
{
	if (video->gpu_encode_thread_initialized) {
		os_atomic_set_bool(&video->gpu_encode_stop, true);
		os_sem_post(video->gpu_encode_semaphore);
		pthread_join(video->gpu_encode_thread, NULL);
		video->gpu_encode_thread_initialized = false;
	}
}

void free_gpu_encoding(struct obs_core_video_mix *video)
{
	if (video->gpu_encode_semaphore) {
		os_sem_destroy(video->gpu_encode_semaphore);
		video->gpu_encode_semaphore = NULL;
	}
	if (video->gpu_encode_inactive) {
		os_event_destroy(video->gpu_encode_inactive);
		video->gpu_encode_inactive = NULL;
	}

#define free_deque(x)                                               \
	do {                                                        \
		while (x.size) {                                    \
			struct obs_tex_frame frame;                 \
			deque_pop_front(&x, &frame, sizeof(frame)); \
			gs_texture_destroy(frame.tex);              \
			gs_texture_destroy(frame.tex_uv);           \
		}                                                   \
		deque_free(&x);                                     \
	} while (false)

	free_deque(video->gpu_encoder_queue);
	free_deque(video->gpu_encoder_avail_queue);
	free_deque(video->gpu_encoder_retired_queue);
#undef free_deque
}
