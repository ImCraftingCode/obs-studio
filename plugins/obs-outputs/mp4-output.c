/******************************************************************************
    Copyright (C) 2024 by Dennis Sädtler <dennis@obsproject.com>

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

#include "mp4-mux.h"
#include "mp4-record-budget.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <obs-module.h>
#include <util/platform.h>
#include <util/deque.h>
#include <util/dstr.h>
#include <util/threading.h>
#include <util/buffered-file-serializer.h>
#include <bpm.h>

#include <opts-parser.h>

#define do_log(level, format, ...)                                                                 \
	blog(level, "[%s output: '%s'] " format, out->muxer_flavor == FLAVOR_MOV ? "mov" : "mp4", \
	     obs_output_get_name(out->output), ##__VA_ARGS__)

#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)

#define MP4_MAX_PENDING_CHAPTERS 1024
#define MP4_MAX_CHAPTER_NAME_LENGTH 512
#define MP4_RECORD_LATENCY_BUCKETS 15

struct chapter {
	uint64_t ts;
	char *name;
};

struct mp4_record_item {
	size_t byte_size;
	bool queue_accounted;
	bool packet_ref_owned;
	bool packet_muxed;
	bool has_chapter_tick;
	uint64_t chapter_cts;
	uint64_t queued_ns;
	struct encoder_packet packet;
};

enum mp4_record_queue_result {
	MP4_RECORD_QUEUE_ACCEPTED,
	MP4_RECORD_QUEUE_CLOSED,
	MP4_RECORD_QUEUE_OVERFLOW,
};

struct mp4_output {
	obs_output_t *output;
	struct dstr path;

	/* File serializer configuration */
	size_t buffer_size;
	size_t chunk_size;
	enum buffered_file_storage_profile storage_profile;
	struct serializer serializer;

	bool enable_bpm;
	bool received_first_keyframe;
	uint64_t start_cts_ns;
	bool start_cts_valid;

	volatile bool active;
	volatile bool stopping;
	uint64_t stop_ts;

	bool allow_overwrite;
	uint64_t total_bytes;

	/* Protects chapter metadata and the total-byte counter. */
	pthread_mutex_t mutex;

	/* Encoder callbacks only enqueue packet references; the worker owns the muxer. */
	pthread_mutex_t record_queue_mutex;
	pthread_mutex_t serializer_stats_mutex;
	os_event_t *record_queue_event;
	pthread_t record_worker_thread;
	struct mp4_record_item *record_queue;
	size_t record_queue_head;
	size_t record_queue_tail;
	size_t record_queue_count;
	size_t record_queue_bytes;
	size_t record_queue_in_flight_count;
	size_t record_queue_in_flight_bytes;
	size_t record_queue_peak_count;
	size_t record_queue_peak_bytes;
	size_t record_retained_peak_bytes;
	uint64_t record_queue_wait_ns_total;
	uint64_t record_queue_wait_ns_max;
	uint64_t record_queue_wait_samples;
	uint64_t record_queue_wait_over_1ms;
	uint64_t record_queue_wait_over_4ms;
	uint64_t record_queue_wait_over_16ms;
	uint64_t record_queue_wait_histogram[MP4_RECORD_LATENCY_BUCKETS];
	uint64_t record_worker_process_ns_total;
	uint64_t record_worker_process_ns_max;
	uint64_t record_worker_process_samples;
	uint64_t record_worker_process_histogram[MP4_RECORD_LATENCY_BUCKETS];
	uint64_t mux_submit_ns_total;
	uint64_t mux_submit_ns_max;
	uint64_t mux_submit_samples;
	uint64_t mux_submit_histogram[MP4_RECORD_LATENCY_BUCKETS];
	uint64_t mux_submit_failures;
	size_t audio_queue_packets, audio_queue_bytes;
	size_t audio_in_flight_packets, audio_in_flight_bytes;
	uint64_t audio_packets_queued, audio_bytes_queued;
	uint64_t audio_packets_submitted_to_muxer, audio_bytes_submitted_to_muxer;
	uint64_t audio_packets_discarded, audio_bytes_discarded;
	uint64_t audio_packets_rejected, audio_bytes_rejected;
	size_t video_queue_packets, video_queue_bytes;
	size_t video_in_flight_packets, video_in_flight_bytes;
	uint64_t video_packets_queued, video_bytes_queued;
	uint64_t video_packets_submitted_to_muxer, video_bytes_submitted_to_muxer;
	uint64_t video_packets_discarded, video_bytes_discarded;
	uint64_t video_packets_rejected, video_bytes_rejected;
	bool record_queue_limit_reached;
	bool record_retained_limit_reached;
	bool record_queue_accepting;
	bool record_shutdown_pending;
	bool record_stop_requested;
	bool record_discard_pending;
	bool record_capture_drained;
	bool capture_shutdown_started;
	bool record_worker_done;
	bool record_worker_started;
	bool record_startup_complete;
	bool destroying;
	bool start_failed;
	bool stop_signal_sent;
	int record_stop_code;

	struct mp4_mux *muxer;
	enum mp4_flavor muxer_flavor;
	int flags;

	size_t chapter_ctr;
	struct deque chapters;

	/* File splitting state is owned by the recording worker. */
	bool split_file_enabled;
	bool split_file_ready;
	bool split_video_required[MAX_OUTPUT_VIDEO_ENCODERS];
	bool split_video_seen[MAX_OUTPUT_VIDEO_ENCODERS];
	size_t split_video_required_count;
	size_t split_video_seen_count;
	bool split_audio_required[MAX_OUTPUT_AUDIO_ENCODERS];
	bool split_audio_seen[MAX_OUTPUT_AUDIO_ENCODERS];
	size_t split_audio_required_count;
	size_t split_audio_seen_count;
	volatile bool manual_split;

	size_t cur_size;
	size_t max_size;

	int64_t start_time;
	int64_t max_time;

	/* Packets held across a file split are owned by the recording worker. */
	DARRAY(struct mp4_record_item) split_buffer;
};

static const uint64_t mp4_record_latency_bucket_upper_us[MP4_RECORD_LATENCY_BUCKETS - 1] = {
	100, 250, 500, 1000, 2000, 4000, 8000, 16000, 32000, 64000, 128000, 256000, 512000, 1024000,
};

static void mp4_record_latency_sample(uint64_t *histogram, uint64_t elapsed_ns)
{
	for (size_t i = 0; i < MP4_RECORD_LATENCY_BUCKETS - 1; i++) {
		if (elapsed_ns <= mp4_record_latency_bucket_upper_us[i] * 1000) {
			histogram[i]++;
			return;
		}
	}
	histogram[MP4_RECORD_LATENCY_BUCKETS - 1]++;
}

/* 1,024,001 denotes the open-ended >1,024,000 us tail bucket. */
static uint64_t mp4_record_latency_percentile_us(const uint64_t *histogram, uint64_t samples,
						  uint64_t percentile_permille)
{
	if (!samples)
		return 0;

	const uint64_t target = (samples * percentile_permille + 999) / 1000;
	uint64_t cumulative = 0;
	for (size_t i = 0; i < MP4_RECORD_LATENCY_BUCKETS; i++) {
		cumulative += histogram[i];
		if (cumulative >= target) {
			if (i == MP4_RECORD_LATENCY_BUCKETS - 1)
				return mp4_record_latency_bucket_upper_us[i - 1] + 1;
			return mp4_record_latency_bucket_upper_us[i];
		}
	}
	return mp4_record_latency_bucket_upper_us[MP4_RECORD_LATENCY_BUCKETS - 2] + 1;
}

static inline bool stopping(struct mp4_output *out)
{
	return os_atomic_load_bool(&out->stopping);
}

static inline bool active(struct mp4_output *out)
{
	return os_atomic_load_bool(&out->active);
}

static inline size_t size_add_saturating(size_t left, size_t right)
{
	return right > SIZE_MAX - left ? SIZE_MAX : left + right;
}

/* Caller holds record_queue_mutex. */
static size_t mp4_record_total_retained_bytes_locked(const struct mp4_output *out)
{
	return size_add_saturating(out->record_queue_bytes, out->record_queue_in_flight_bytes);
}

static void mp4_get_storage_stats(void *data, calldata_t *cd);

static bool mp4_serializer_init(struct mp4_output *out)
{
	pthread_mutex_lock(&out->serializer_stats_mutex);
	bool success = buffered_file_serializer_init_profile(
		&out->serializer, out->path.array, out->buffer_size, out->chunk_size, out->storage_profile);
	pthread_mutex_unlock(&out->serializer_stats_mutex);
	return success;
}

static bool mp4_serializer_finish(struct mp4_output *out)
{
	pthread_mutex_lock(&out->serializer_stats_mutex);
	bool success = buffered_file_serializer_finish(&out->serializer);
	pthread_mutex_unlock(&out->serializer_stats_mutex);
	return success;
}

static bool mp4_serializer_get_stats(struct mp4_output *out,
				     struct buffered_file_serializer_stats *stats)
{
	if (pthread_mutex_trylock(&out->serializer_stats_mutex) != 0)
		return false;

	bool available = active(out) && buffered_file_serializer_get_stats(&out->serializer, stats);
	pthread_mutex_unlock(&out->serializer_stats_mutex);
	return available;
}

static enum mp4_record_queue_result mp4_record_queue_push(struct mp4_output *out,
							  const struct mp4_record_item *item)
{
	enum mp4_record_queue_result result = MP4_RECORD_QUEUE_CLOSED;
	enum mp4_record_admission_result admission = MP4_RECORD_ADMISSION_ACCEPTED;
	size_t queue_bytes = 0, queue_packets = 0;
	size_t in_flight_bytes = 0, in_flight_packets = 0;
	size_t retained_bytes = 0;
	bool log_overflow = false;

	pthread_mutex_lock(&out->record_queue_mutex);
	if (out->record_queue_accepting) {
		retained_bytes = mp4_record_total_retained_bytes_locked(out);
		admission = mp4_record_check_admission(out->record_queue_count, out->record_queue_bytes,
						       retained_bytes, item->byte_size);
		if (admission != MP4_RECORD_ADMISSION_ACCEPTED) {
			out->record_queue_accepting = false;
			out->record_shutdown_pending = true;
			out->record_discard_pending = false;
			out->record_queue_limit_reached = admission == MP4_RECORD_ADMISSION_QUEUE_COUNT_LIMIT ||
						 admission == MP4_RECORD_ADMISSION_QUEUE_BYTES_LIMIT;
			out->record_retained_limit_reached = admission == MP4_RECORD_ADMISSION_RETAINED_BYTES_LIMIT;
			if (!out->record_stop_code)
				out->record_stop_code = OBS_OUTPUT_ERROR;
			result = MP4_RECORD_QUEUE_OVERFLOW;
			log_overflow = true;
			queue_bytes = out->record_queue_bytes;
			queue_packets = out->record_queue_count;
			in_flight_bytes = out->record_queue_in_flight_bytes;
			in_flight_packets = out->record_queue_in_flight_count;
		} else {
			out->record_queue[out->record_queue_tail] = *item;
			out->record_queue_tail = (out->record_queue_tail + 1) % MP4_RECORD_QUEUE_CAPACITY;
			out->record_queue_count++;
			out->record_queue_bytes += item->byte_size;
			if (item->packet.type == OBS_ENCODER_AUDIO) {
				out->audio_queue_packets++;
				out->audio_queue_bytes += item->packet.size;
				out->audio_packets_queued++;
				out->audio_bytes_queued += item->packet.size;
			} else if (item->packet.type == OBS_ENCODER_VIDEO) {
				out->video_queue_packets++;
				out->video_queue_bytes += item->packet.size;
				out->video_packets_queued++;
				out->video_bytes_queued += item->packet.size;
			}
			if (out->record_queue_count > out->record_queue_peak_count)
				out->record_queue_peak_count = out->record_queue_count;
			if (out->record_queue_bytes > out->record_queue_peak_bytes)
				out->record_queue_peak_bytes = out->record_queue_bytes;
			retained_bytes = mp4_record_total_retained_bytes_locked(out);
			if (retained_bytes > out->record_retained_peak_bytes)
				out->record_retained_peak_bytes = retained_bytes;
			result = MP4_RECORD_QUEUE_ACCEPTED;
		}
	}
	if (result != MP4_RECORD_QUEUE_CLOSED)
		os_event_signal(out->record_queue_event);
	pthread_mutex_unlock(&out->record_queue_mutex);

	if (log_overflow) {
		const char *reason = admission == MP4_RECORD_ADMISSION_RETAINED_BYTES_LIMIT
				     ? "total retained-packet budget reached"
				     : admission == MP4_RECORD_ADMISSION_QUEUE_COUNT_LIMIT
					       ? "worker queue packet-count limit reached"
					       : "worker queue byte limit reached";
		blog(LOG_WARNING,
		     "[%s output: '%s'] Packet admission stopped: %s. "
		     "Worker queue: %zu/%zu bytes, %zu/%zu packets; worker-owned (processing/split hold): "
		     "%zu bytes, %zu packets; total retained packet references: %zu/%zu bytes; "
		     "rejected packet: %zu bytes. Finalising accepted packets.",
		     out->muxer_flavor == FLAVOR_MOV ? "mov" : "mp4", obs_output_get_name(out->output), reason,
		     queue_bytes, (size_t)MP4_RECORD_QUEUE_MAX_BYTES, queue_packets,
		     (size_t)MP4_RECORD_QUEUE_CAPACITY, in_flight_bytes, in_flight_packets,
		     retained_bytes, (size_t)MP4_RECORD_RETAINED_MAX_BYTES, item->byte_size);
	}
	return result;
}

static enum mp4_record_queue_result mp4_record_queue_packet(struct mp4_output *out,
							    struct encoder_packet *packet,
							    bool has_chapter_tick, uint64_t chapter_cts)
{
	struct mp4_record_item item = {0};
	item.byte_size = packet->size > SIZE_MAX - sizeof(*packet) ? SIZE_MAX : packet->size + sizeof(*packet);
	item.queue_accounted = true;
	item.packet_ref_owned = true;
	item.has_chapter_tick = has_chapter_tick;
	item.queued_ns = os_gettime_ns();
	item.chapter_cts = chapter_cts;
	obs_encoder_packet_ref(&item.packet, packet);

	enum mp4_record_queue_result result = mp4_record_queue_push(out, &item);
	if (result != MP4_RECORD_QUEUE_ACCEPTED) {
		if (packet->type == OBS_ENCODER_AUDIO || packet->type == OBS_ENCODER_VIDEO) {
			pthread_mutex_lock(&out->record_queue_mutex);
			if (packet->type == OBS_ENCODER_AUDIO) {
				out->audio_packets_rejected++;
				out->audio_bytes_rejected += packet->size;
			} else {
				out->video_packets_rejected++;
				out->video_bytes_rejected += packet->size;
			}
			pthread_mutex_unlock(&out->record_queue_mutex);
		}
		obs_encoder_packet_release(&item.packet);
		item.queue_accounted = false;
		item.packet_ref_owned = false;
	}
	return result;
}

/* Caller holds record_queue_mutex. */
static void mp4_record_queue_complete_locked(struct mp4_output *out, struct mp4_record_item *item)
{
	if (!item->queue_accounted)
		return;
	if (out->record_queue_in_flight_count)
		out->record_queue_in_flight_count--;
	if (item->byte_size <= out->record_queue_in_flight_bytes)
		out->record_queue_in_flight_bytes -= item->byte_size;
	else
		out->record_queue_in_flight_bytes = 0;
	if (item->packet.type == OBS_ENCODER_AUDIO) {
		if (out->audio_in_flight_packets)
			out->audio_in_flight_packets--;
		if (item->packet.size <= out->audio_in_flight_bytes)
			out->audio_in_flight_bytes -= item->packet.size;
		else
			out->audio_in_flight_bytes = 0;
	} else if (item->packet.type == OBS_ENCODER_VIDEO) {
		if (out->video_in_flight_packets)
			out->video_in_flight_packets--;
		if (item->packet.size <= out->video_in_flight_bytes)
			out->video_in_flight_bytes -= item->packet.size;
		else
			out->video_in_flight_bytes = 0;
	}
	item->queue_accounted = false;
}

static void mp4_record_item_release(struct mp4_output *out, struct mp4_record_item *item)
{
	const bool discarded_audio = item->packet_ref_owned && !item->packet_muxed &&
		item->packet.type == OBS_ENCODER_AUDIO;
	const bool discarded_video = item->packet_ref_owned && !item->packet_muxed &&
		item->packet.type == OBS_ENCODER_VIDEO;
	const size_t packet_bytes = item->packet.size;

	/*
	 * Keep discard and in-flight accounting in one critical section so the
	 * dock cannot observe a transient double-counted packet.
	 * Complete accounting before releasing the reference because that may
	 * invalidate the packet's type and size fields.
	 */
	pthread_mutex_lock(&out->record_queue_mutex);
	if (discarded_audio) {
		out->audio_packets_discarded++;
		out->audio_bytes_discarded += packet_bytes;
	} else if (discarded_video) {
		out->video_packets_discarded++;
		out->video_bytes_discarded += packet_bytes;
	}
	mp4_record_queue_complete_locked(out, item);
	pthread_mutex_unlock(&out->record_queue_mutex);

	if (item->packet_ref_owned) {
		obs_encoder_packet_release(&item->packet);
		item->packet_ref_owned = false;
	}
}

static void mp4_record_schedule_shutdown(struct mp4_output *out, int code)
{
	pthread_mutex_lock(&out->record_queue_mutex);
	if (!out->record_worker_done && !out->destroying) {
		if (code && (!out->record_stop_code || code == OBS_OUTPUT_ENCODE_ERROR))
			out->record_stop_code = code;
		out->record_shutdown_pending = true;
		os_event_signal(out->record_queue_event);
	}
	pthread_mutex_unlock(&out->record_queue_mutex);
}

static void mp4_record_on_deactivate(void *data, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	struct mp4_output *out = data;

	pthread_mutex_lock(&out->record_queue_mutex);
	out->record_capture_drained = true;
	out->record_queue_accepting = false;
	out->record_stop_requested = true;
	os_event_signal(out->record_queue_event);
	pthread_mutex_unlock(&out->record_queue_mutex);
}

static void mp4_record_begin_shutdown(struct mp4_output *out, int code, bool discard_pending)
{
	bool begin_capture_shutdown = false;
	bool signal_error = false;

	pthread_mutex_lock(&out->record_queue_mutex);
	if (code) {
		/* Preserve and report an encoder failure even if another error started the drain. */
		const int previous_stop_code = out->record_stop_code;
		if (!previous_stop_code || code == OBS_OUTPUT_ENCODE_ERROR)
			out->record_stop_code = code;

		const bool upgraded_to_encode_error =
			code == OBS_OUTPUT_ENCODE_ERROR && previous_stop_code != OBS_OUTPUT_ENCODE_ERROR;
		if (!out->stop_signal_sent || upgraded_to_encode_error) {
			out->stop_signal_sent = true;
			signal_error = true;
		}
	}

	if (discard_pending) {
		out->record_queue_accepting = false;
		out->record_discard_pending = true;
	}

	if (!out->capture_shutdown_started && !out->record_capture_drained) {
		out->capture_shutdown_started = true;
		begin_capture_shutdown = true;
	}
	pthread_mutex_unlock(&out->record_queue_mutex);

	/*
	 * OBS keeps data_active set while its encoder drain runs. The worker must
	 * continue accepting packets until the deactivate signal confirms that
	 * all video/audio encoders have been flushed and disconnected.
	 */
	if (begin_capture_shutdown) {
		if (code)
			obs_output_signal_stop(out->output, code);
		else
			obs_output_end_data_capture(out->output);
	} else if (signal_error) {
		/* Upgrade a normal stop to an error without stopping the drain again. */
		obs_output_signal_stop(out->output, code);
	}
}

static void mp4_record_request_failure(struct mp4_output *out, int code)
{
	mp4_record_begin_shutdown(out, code, true);
}

static void mp4_pkt_callback(obs_output_t *output, struct encoder_packet *packet,
		      struct encoder_packet_time *packet_time, void *param)
{
	UNUSED_PARAMETER(output);
	struct mp4_output *out = param;

	if (!packet || !active(out))
		return;
	if (stopping(out) && out->stop_ts && packet->sys_dts_usec >= (int64_t)out->stop_ts)
		return;

	const bool has_chapter_tick = packet->type == OBS_ENCODER_VIDEO && packet->track_idx == 0 &&
				      packet_time != NULL;
	const uint64_t chapter_cts = has_chapter_tick ? packet_time->cts : 0;
	(void)mp4_record_queue_packet(out, packet, has_chapter_tick, chapter_cts);
}

static void mp4_record_process_chapter_tick(struct mp4_output *out,
						      const struct mp4_record_item *item, bool include_equal)
{
	if (!item->has_chapter_tick || !out->start_cts_valid)
		return;

	pthread_mutex_lock(&out->mutex);
	while (out->muxer && out->chapters.size) {
		struct chapter *chap = deque_data(&out->chapters, 0);
		if (include_equal ? chap->ts > item->chapter_cts : chap->ts >= item->chapter_cts)
			break;

		/* Both timestamps are monotonic nanoseconds from the video clock. */
		uint64_t chapter_offset_ns = chap->ts > out->start_cts_ns ? chap->ts - out->start_cts_ns : 0;
		int64_t chapter_dts_usec = (int64_t)(chapter_offset_ns / 1000ULL);
		int64_t chapter_dts_msec = chapter_dts_usec / 1000;
		int64_t chapter_dts_sec = chapter_dts_msec / 1000;

		int milliseconds = (int)(chapter_dts_msec % 1000);
		int seconds = (int)chapter_dts_sec % 60;
		int minutes = (int)(chapter_dts_sec / 60) % 60;
		int hours = (int)(chapter_dts_sec / 3600);
		info("Adding chapter \"%s\" at %02d:%02d:%02d.%03d", chap->name, hours, minutes, seconds,
		     milliseconds);

		if (!mp4_mux_add_chapter(out->muxer, chapter_dts_usec, chap->name))
			warn("Unable to add chapter marker \"%s\" to the current recording segment.", chap->name);
		bfree(chap->name);
		deque_pop_front(&out->chapters, NULL, sizeof(struct chapter));
	}
	pthread_mutex_unlock(&out->mutex);
}

static void mp4_prune_chapters_before(struct mp4_output *out, uint64_t split_cts_ns)
{
	struct deque retained;
	deque_init(&retained);

	pthread_mutex_lock(&out->mutex);
	while (out->chapters.size) {
		struct chapter chap;
		deque_pop_front(&out->chapters, &chap, sizeof(chap));
		if (chap.ts >= split_cts_ns)
			deque_push_back(&retained, &chap, sizeof(chap));
		else
			bfree(chap.name);
	}
	deque_free(&out->chapters);
	out->chapters = retained;
	pthread_mutex_unlock(&out->mutex);
}

static void *mp4_record_worker_thread(void *data);
static const char *mp4_output_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("MP4Output");
}

static const char *mov_output_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("MOVOutput");
}

static void mp4_clear_chapters(struct mp4_output *out)
{
	pthread_mutex_lock(&out->mutex);
	while (out->chapters.size) {
		struct chapter *chap = deque_data(&out->chapters, 0);
		bfree(chap->name);
		deque_pop_front(&out->chapters, NULL, sizeof(struct chapter));
	}
	out->chapter_ctr = 0;
	pthread_mutex_unlock(&out->mutex);
}

static void mp4_output_destroy(void *data)
{
	struct mp4_output *out = data;

	signal_handler_disconnect(obs_output_get_signal_handler(out->output), "deactivate",
				  mp4_record_on_deactivate, out);

	if (out->record_worker_started) {
		pthread_mutex_lock(&out->record_queue_mutex);
		bool worker_done = out->record_worker_done;
		out->destroying = true;
		if (!worker_done) {
			/* obs_output_destroy has already completed its own output drain. */
			out->record_queue_accepting = false;
			out->record_shutdown_pending = false;
			out->record_capture_drained = true;
			out->record_stop_requested = true;
			os_event_signal(out->record_queue_event);
		}
		pthread_mutex_unlock(&out->record_queue_mutex);

		int ret = pthread_join(out->record_worker_thread, NULL);
		if (ret != 0) {
			blog(LOG_ERROR, "Unable to join Hybrid MP4/MOV recording worker: %d", ret);
			return;
		}
	}

	if (out->muxer)
		mp4_mux_destroy(out->muxer);
	if (out->serializer.data) {
		const bool writer_success = mp4_serializer_finish(out);
		/*
		 * An I/O error still joins and frees the serializer, with its error
		 * reported by writer_success=false and serializer.data cleared. If
		 * data remains, pthread_join did not prove that the writer exited.
		 * Keep the output and serializer state alive rather than freeing
		 * memory still reachable by the writer thread.
		 */
		if (!writer_success && out->serializer.data) {
			blog(LOG_ERROR,
			     "Retaining MP4/MOV output state because the buffered writer thread could not be joined safely.");
			return;
		}
	}

	for (size_t i = 0; i < out->split_buffer.num; i++)
		mp4_record_item_release(out, &out->split_buffer.array[i]);
	da_free(out->split_buffer);

	mp4_clear_chapters(out);
	deque_free(&out->chapters);
	dstr_free(&out->path);
	bfree(out->record_queue);
	os_event_destroy(out->record_queue_event);
	pthread_mutex_destroy(&out->serializer_stats_mutex);
	pthread_mutex_destroy(&out->record_queue_mutex);
	pthread_mutex_destroy(&out->mutex);
	bfree(out);
}

static void mp4_add_chapter_proc(void *data, calldata_t *cd)
{
	struct mp4_output *out = data;
	const char *chapter_name = calldata_string(cd, "chapter_name");
	size_t chapter_name_len = 0;

	while (chapter_name && chapter_name[chapter_name_len] &&
	       chapter_name_len <= MP4_MAX_CHAPTER_NAME_LENGTH)
		chapter_name_len++;

	if (chapter_name_len > MP4_MAX_CHAPTER_NAME_LENGTH) {
		warn("Chapter name exceeds the %u-byte limit; the new chapter was not added.",
		     MP4_MAX_CHAPTER_NAME_LENGTH);
		return;
	}

	struct dstr name = {0};
	dstr_copy(&name, chapter_name ? chapter_name : "");

	/*
	 * Lock in the same order as queue admission: queue state first, then
	 * chapter metadata. This prevents a chapter request racing deactivate
	 * and leaving stale metadata for the next recording.
	 */
	pthread_mutex_lock(&out->record_queue_mutex);
	if (!out->record_queue_accepting || !active(out) || stopping(out)) {
		pthread_mutex_unlock(&out->record_queue_mutex);
		dstr_free(&name);
		return;
	}

	pthread_mutex_lock(&out->mutex);
	if (out->chapters.size / sizeof(struct chapter) >= MP4_MAX_PENDING_CHAPTERS) {
		pthread_mutex_unlock(&out->mutex);
		pthread_mutex_unlock(&out->record_queue_mutex);
		dstr_free(&name);
		warn("Chapter queue is full (%u pending chapters); the new chapter was not added.",
		     MP4_MAX_PENDING_CHAPTERS);
		return;
	}

	if (name.len == 0)
		dstr_catf(&name, "%s %zu", obs_module_text("MP4Output.UnnamedChapter"), out->chapter_ctr + 1);

	struct chapter chap = {0};
	chap.ts = obs_get_video_frame_time();
	chap.name = name.array;
	deque_push_back(&out->chapters, &chap, sizeof(struct chapter));
	out->chapter_ctr++;
	pthread_mutex_unlock(&out->mutex);
	pthread_mutex_unlock(&out->record_queue_mutex);
}

static void split_file_proc(void *data, calldata_t *cd)
{
	struct mp4_output *out = data;

	calldata_set_bool(cd, "split_file_enabled", out->split_file_enabled);
	if (!out->split_file_enabled)
		return;

	os_atomic_set_bool(&out->manual_split, true);
}

static void mp4_get_storage_stats(void *data, calldata_t *cd)
{
	struct mp4_output *out = data;
	size_t queue_bytes, queue_packets, in_flight_bytes, in_flight_packets, retained_bytes;
	size_t queue_peak_bytes, queue_peak_packets, retained_peak_bytes;
	bool queue_accepting, queue_limit_reached, retained_limit_reached;
	size_t audio_queue_packets, audio_queue_bytes, audio_in_flight_packets, audio_in_flight_bytes;
	uint64_t audio_packets_queued, audio_bytes_queued, audio_packets_submitted_to_muxer, audio_bytes_submitted_to_muxer;
	uint64_t audio_packets_discarded, audio_bytes_discarded, audio_packets_rejected, audio_bytes_rejected;
	size_t video_queue_packets, video_queue_bytes, video_in_flight_packets, video_in_flight_bytes;
	uint64_t video_packets_queued, video_bytes_queued, video_packets_submitted_to_muxer, video_bytes_submitted_to_muxer;
	uint64_t video_packets_discarded, video_bytes_discarded, video_packets_rejected, video_bytes_rejected;

	if (pthread_mutex_trylock(&out->record_queue_mutex) != 0) {
		calldata_set_bool(cd, "snapshot_valid", false);
		return;
	}
	calldata_set_bool(cd, "snapshot_valid", true);
	queue_bytes = out->record_queue_bytes;
	queue_packets = out->record_queue_count;
	in_flight_bytes = out->record_queue_in_flight_bytes;
	in_flight_packets = out->record_queue_in_flight_count;
	retained_bytes = mp4_record_total_retained_bytes_locked(out);
	queue_peak_bytes = out->record_queue_peak_bytes;
	queue_peak_packets = out->record_queue_peak_count;
	retained_peak_bytes = out->record_retained_peak_bytes;
	queue_accepting = out->record_queue_accepting;
	queue_limit_reached = out->record_queue_limit_reached;
	retained_limit_reached = out->record_retained_limit_reached;
	audio_queue_packets = out->audio_queue_packets;
	audio_queue_bytes = out->audio_queue_bytes;
	audio_in_flight_packets = out->audio_in_flight_packets;
	audio_in_flight_bytes = out->audio_in_flight_bytes;
	audio_packets_queued = out->audio_packets_queued;
	audio_bytes_queued = out->audio_bytes_queued;
	audio_packets_submitted_to_muxer = out->audio_packets_submitted_to_muxer;
	audio_bytes_submitted_to_muxer = out->audio_bytes_submitted_to_muxer;
	audio_packets_discarded = out->audio_packets_discarded;
	audio_bytes_discarded = out->audio_bytes_discarded;
	audio_packets_rejected = out->audio_packets_rejected;
	audio_bytes_rejected = out->audio_bytes_rejected;
	video_queue_packets = out->video_queue_packets;
	video_queue_bytes = out->video_queue_bytes;
	video_in_flight_packets = out->video_in_flight_packets;
	video_in_flight_bytes = out->video_in_flight_bytes;
	video_packets_queued = out->video_packets_queued;
	video_bytes_queued = out->video_bytes_queued;
	video_packets_submitted_to_muxer = out->video_packets_submitted_to_muxer;
	video_bytes_submitted_to_muxer = out->video_bytes_submitted_to_muxer;
	video_packets_discarded = out->video_packets_discarded;
	video_bytes_discarded = out->video_bytes_discarded;
	video_packets_rejected = out->video_packets_rejected;
	video_bytes_rejected = out->video_bytes_rejected;
	pthread_mutex_unlock(&out->record_queue_mutex);

	struct buffered_file_serializer_stats writer = {0};
	const bool writer_available = mp4_serializer_get_stats(out, &writer);

	calldata_set_bool(cd, "active", active(out));
	calldata_set_int(cd, "profile", out->storage_profile);
	calldata_set_int(cd, "worker_queue_bytes", (long long)queue_bytes);
	calldata_set_int(cd, "worker_queue_limit_bytes", (long long)MP4_RECORD_QUEUE_MAX_BYTES);
	calldata_set_int(cd, "worker_queue_packets", (long long)queue_packets);
	calldata_set_int(cd, "worker_queue_limit_packets", (long long)MP4_RECORD_QUEUE_CAPACITY);
	calldata_set_int(cd, "worker_queue_peak_bytes", (long long)queue_peak_bytes);
	calldata_set_int(cd, "worker_queue_peak_packets", (long long)queue_peak_packets);
	calldata_set_int(cd, "worker_in_flight_bytes", (long long)in_flight_bytes);
	calldata_set_int(cd, "worker_in_flight_packets", (long long)in_flight_packets);
	calldata_set_int(cd, "mov_fragment_max_bytes", (long long)MP4_MOV_FRAGMENT_MAX_BYTES);
	calldata_set_int(cd, "mov_fragment_duration_us", (long long)MP4_MOV_FRAGMENT_DURATION_US);
	calldata_set_int(cd, "retained_total_bytes", (long long)retained_bytes);
	calldata_set_int(cd, "retained_total_limit_bytes", (long long)MP4_RECORD_RETAINED_MAX_BYTES);
	calldata_set_int(cd, "retained_total_peak_bytes", (long long)retained_peak_bytes);
	calldata_set_bool(cd, "worker_queue_accepting", queue_accepting);
	calldata_set_bool(cd, "worker_queue_limit_reached", queue_limit_reached);
	calldata_set_bool(cd, "retained_limit_reached", retained_limit_reached);
	calldata_set_bool(cd, "writer_available", writer_available);
	calldata_set_int(cd, "writer_buffer_capacity_bytes", (long long)writer.buffer_capacity_bytes);
	calldata_set_int(cd, "writer_allocated_bytes", (long long)writer.allocated_bytes);
	calldata_set_int(cd, "writer_queued_bytes", (long long)writer.queued_bytes);
	calldata_set_int(cd, "writer_in_flight_bytes", (long long)writer.in_flight_bytes);
	calldata_set_int(cd, "writer_peak_pending_bytes", (long long)writer.peak_pending_bytes);
	calldata_set_int(cd, "writer_bytes_written", (long long)writer.bytes_written);
	calldata_set_int(cd, "writer_time_ns", (long long)writer.write_time_ns);
	calldata_set_int(cd, "writer_count", (long long)writer.write_count);
	calldata_set_int(cd, "writer_max_time_ns", (long long)writer.max_write_time_ns);
	calldata_set_int(cd, "writer_flush_time_ns", (long long)writer.flush_time_ns);
	calldata_set_int(cd, "writer_flush_count", (long long)writer.flush_count);
	calldata_set_int(cd, "writer_max_flush_time_ns", (long long)writer.max_flush_time_ns);
	calldata_set_int(cd, "writer_producer_wait_ns", (long long)writer.producer_wait_time_ns);
	calldata_set_int(cd, "writer_producer_wait_count", (long long)writer.producer_wait_count);
	calldata_set_int(cd, "writer_max_producer_wait_ns", (long long)writer.max_producer_wait_ns);
	calldata_set_int(cd, "writer_current_producer_wait_ns", (long long)writer.current_producer_wait_ns);
	calldata_set_bool(cd, "writer_producer_waiting", writer.producer_waiting);
	calldata_set_bool(cd, "writer_error", writer.output_error);
	calldata_set_int(cd, "audio_queue_packets", (long long)audio_queue_packets);
	calldata_set_int(cd, "audio_queue_bytes", (long long)audio_queue_bytes);
	calldata_set_int(cd, "audio_in_flight_packets", (long long)audio_in_flight_packets);
	calldata_set_int(cd, "audio_in_flight_bytes", (long long)audio_in_flight_bytes);
	calldata_set_int(cd, "audio_packets_queued", (long long)audio_packets_queued);
	calldata_set_int(cd, "audio_bytes_queued", (long long)audio_bytes_queued);
	calldata_set_int(cd, "audio_packets_submitted_to_muxer", (long long)audio_packets_submitted_to_muxer);
	calldata_set_int(cd, "audio_bytes_submitted_to_muxer", (long long)audio_bytes_submitted_to_muxer);
	calldata_set_int(cd, "audio_packets_discarded", (long long)audio_packets_discarded);
	calldata_set_int(cd, "audio_bytes_discarded", (long long)audio_bytes_discarded);
	calldata_set_int(cd, "audio_packets_rejected", (long long)audio_packets_rejected);
	calldata_set_int(cd, "audio_bytes_rejected", (long long)audio_bytes_rejected);
	calldata_set_int(cd, "video_queue_packets", (long long)video_queue_packets);
	calldata_set_int(cd, "video_queue_bytes", (long long)video_queue_bytes);
	calldata_set_int(cd, "video_in_flight_packets", (long long)video_in_flight_packets);
	calldata_set_int(cd, "video_in_flight_bytes", (long long)video_in_flight_bytes);
	calldata_set_int(cd, "video_packets_queued", (long long)video_packets_queued);
	calldata_set_int(cd, "video_bytes_queued", (long long)video_bytes_queued);
	calldata_set_int(cd, "video_packets_submitted_to_muxer", (long long)video_packets_submitted_to_muxer);
	calldata_set_int(cd, "video_bytes_submitted_to_muxer", (long long)video_bytes_submitted_to_muxer);
	calldata_set_int(cd, "video_packets_discarded", (long long)video_packets_discarded);
	calldata_set_int(cd, "video_bytes_discarded", (long long)video_bytes_discarded);
	calldata_set_int(cd, "video_packets_rejected", (long long)video_packets_rejected);
	calldata_set_int(cd, "video_bytes_rejected", (long long)video_bytes_rejected);
}

static void *mp4_output_create_internal(obs_data_t *settings, obs_output_t *output, enum mp4_flavor flavor)
{
	struct mp4_output *out = bzalloc(sizeof(struct mp4_output));
	if (!out)
		return NULL;

	out->output = output;
	out->muxer_flavor = flavor;

	if (pthread_mutex_init(&out->mutex, NULL) != 0) {
		bfree(out);
		return NULL;
	}
	if (pthread_mutex_init(&out->record_queue_mutex, NULL) != 0) {
		pthread_mutex_destroy(&out->mutex);
		bfree(out);
		return NULL;
	}
	if (pthread_mutex_init(&out->serializer_stats_mutex, NULL) != 0) {
		pthread_mutex_destroy(&out->record_queue_mutex);
		pthread_mutex_destroy(&out->mutex);
		bfree(out);
		return NULL;
	}
	if (os_event_init(&out->record_queue_event, OS_EVENT_TYPE_AUTO) != 0) {
		pthread_mutex_destroy(&out->serializer_stats_mutex);
		pthread_mutex_destroy(&out->record_queue_mutex);
		pthread_mutex_destroy(&out->mutex);
		bfree(out);
		return NULL;
	}

	out->record_queue = bzalloc(sizeof(*out->record_queue) * MP4_RECORD_QUEUE_CAPACITY);
	if (!out->record_queue) {
		os_event_destroy(out->record_queue_event);
		pthread_mutex_destroy(&out->serializer_stats_mutex);
		pthread_mutex_destroy(&out->record_queue_mutex);
		pthread_mutex_destroy(&out->mutex);
		bfree(out);
		return NULL;
	}

	signal_handler_t *sh = obs_output_get_signal_handler(output);
	signal_handler_add(sh, "void file_changed(string next_file)");
	signal_handler_connect(sh, "deactivate", mp4_record_on_deactivate, out);

	proc_handler_t *ph = obs_output_get_proc_handler(output);
	proc_handler_add(ph, "void split_file(out bool split_file_enabled)", split_file_proc, out);
	proc_handler_add(ph, "void add_chapter(string chapter_name)", mp4_add_chapter_proc, out);
	proc_handler_add(ph,
			 "void get_storage_stats(out bool active, out int profile, "
			 "out int worker_queue_bytes, out int worker_queue_limit_bytes, "
			 "out int worker_queue_packets, out int worker_queue_limit_packets, "
			 "out int worker_queue_peak_bytes, out int worker_queue_peak_packets, "
			 "out int worker_in_flight_bytes, out int worker_in_flight_packets, "
			 "out int mov_fragment_max_bytes, out int mov_fragment_duration_us, "
			 "out int retained_total_bytes, out int retained_total_limit_bytes, out int retained_total_peak_bytes, "
			 "out bool worker_queue_accepting, out bool worker_queue_limit_reached, "
			 "out bool retained_limit_reached, out bool writer_available, "
			 "out int writer_buffer_capacity_bytes, out int writer_allocated_bytes, "
			 "out int writer_queued_bytes, out int writer_in_flight_bytes, "
			 "out int writer_peak_pending_bytes, out int writer_bytes_written, "
			 "out int writer_time_ns, out int writer_count, out int writer_max_time_ns, "
			 "out int writer_flush_time_ns, out int writer_flush_count, out int writer_max_flush_time_ns, "
			 "out int writer_producer_wait_ns, out int writer_producer_wait_count, "
			 "out int writer_max_producer_wait_ns, out int writer_current_producer_wait_ns, "
			 "out bool writer_producer_waiting, out bool writer_error, "
			 "out int audio_queue_packets, out int audio_queue_bytes, "
			 "out int audio_in_flight_packets, out int audio_in_flight_bytes, "
			 "out int audio_packets_queued, out int audio_bytes_queued, "
			 "out int audio_packets_submitted_to_muxer, out int audio_bytes_submitted_to_muxer, "
			 "out int audio_packets_discarded, out int audio_bytes_discarded, "
			 "out int audio_packets_rejected, out int audio_bytes_rejected)",
			 mp4_get_storage_stats, out);

	UNUSED_PARAMETER(settings);
	return out;
}

static void *mp4_output_create(obs_data_t *settings, obs_output_t *output)
{
	return mp4_output_create_internal(settings, output, FLAVOR_MP4);
}

static void *mov_output_create(obs_data_t *settings, obs_output_t *output)
{
	return mp4_output_create_internal(settings, output, FLAVOR_MOV);
}

static inline void apply_flag(int *flags, const char *value, int flag_value)
{
	if (atoi(value))
		*flags |= flag_value;
	else
		*flags &= ~flag_value;
}

static bool parse_mib_size(const char *value, size_t *size)
{
	if (!value || !*value || !size)
		return false;

	errno = 0;
	char *end = NULL;
	unsigned long long mib = strtoull(value, &end, 10);
	if (errno == ERANGE || end == value || *end != '\0' ||
	    mib > (unsigned long long)(SIZE_MAX / (1024ULL * 1024ULL)))
		return false;

	*size = (size_t)(mib * 1024ULL * 1024ULL);
	return true;
}

static void parse_custom_options(struct mp4_output *out, const char *opts_str)
{
	int flags = MP4_USE_NEGATIVE_CTS;
	out->buffer_size = 0;
	out->chunk_size = 0;
	out->enable_bpm = false;

	struct obs_options opts = obs_parse_options(opts_str);

	for (size_t i = 0; i < opts.count; i++) {
		struct obs_option opt = opts.options[i];

		if (strcmp(opt.name, "skip_soft_remux") == 0) {
			apply_flag(&flags, opt.value, MP4_SKIP_FINALISATION);
		} else if (strcmp(opt.name, "write_encoder_info") == 0) {
			apply_flag(&flags, opt.value, MP4_WRITE_ENCODER_INFO);
		} else if (strcmp(opt.name, "use_metadata_tags") == 0) {
			apply_flag(&flags, opt.value, MP4_USE_MDTA_KEY_VALUE);
		} else if (strcmp(opt.name, "use_negative_cts") == 0) {
			apply_flag(&flags, opt.value, MP4_USE_NEGATIVE_CTS);
		} else if (strcmp(opt.name, "buffer_size") == 0) {
			if (!parse_mib_size(opt.value, &out->buffer_size))
				blog(LOG_WARNING, "Invalid muxer buffer_size '%s'; using the default.",
				     opt.value ? opt.value : "");
		} else if (strcmp(opt.name, "chunk_size") == 0) {
			if (!parse_mib_size(opt.value, &out->chunk_size))
				blog(LOG_WARNING, "Invalid muxer chunk_size '%s'; using the default.",
				     opt.value ? opt.value : "");
		} else if (strcmp(opt.name, "bpm") == 0) {
			out->enable_bpm = !!atoi(opt.value);
		} else {
			blog(LOG_WARNING, "Unknown muxer option: %s = %s", opt.name, opt.value);
		}
	}

	obs_free_options(opts);

	out->flags = flags;
}

static const char *storage_profile_name(enum buffered_file_storage_profile profile)
{
	switch (profile) {
	case BUFFERED_FILE_STORAGE_HDD:
		return "HDD";
	case BUFFERED_FILE_STORAGE_SATA_SSD:
		return "SATA SSD";
	case BUFFERED_FILE_STORAGE_NVME:
		return "NVMe SSD";
	case BUFFERED_FILE_STORAGE_BALANCED:
	default:
		return "Balanced";
	}
}

static void generate_filename(struct mp4_output *out, struct dstr *dst, bool overwrite);

static bool mp4_output_start(void *data)
{
	struct mp4_output *out = data;

	if (out->record_worker_started) {
		pthread_mutex_lock(&out->record_queue_mutex);
		bool worker_done = out->record_worker_done;
		pthread_mutex_unlock(&out->record_queue_mutex);
		if (!worker_done) {
			warn("The previous recording is still finalising; refusing to start another file.");
			return false;
		}
		int join_ret = pthread_join(out->record_worker_thread, NULL);
		if (join_ret != 0) {
			warn("Unable to join the previous recording worker: %d", join_ret);
			return false;
		}
		out->record_worker_started = false;
	}

	if (!obs_output_can_begin_data_capture(out->output, 0))
		return false;
	if (!obs_output_initialize_encoders(out->output, 0))
		return false;

	os_atomic_set_bool(&out->stopping, false);
	os_atomic_set_bool(&out->active, false);
	out->stop_ts = 0;
	out->received_first_keyframe = false;
	out->start_cts_ns = 0;
	out->start_cts_valid = false;
	out->split_file_ready = false;
	memset(out->split_video_required, 0, sizeof(out->split_video_required));
	memset(out->split_video_seen, 0, sizeof(out->split_video_seen));
	out->split_video_required_count = 0;
	out->split_video_seen_count = 0;
	memset(out->split_audio_required, 0, sizeof(out->split_audio_required));
	memset(out->split_audio_seen, 0, sizeof(out->split_audio_seen));
	out->split_audio_required_count = 0;
	out->split_audio_seen_count = 0;
	for (size_t i = 0; i < MAX_OUTPUT_VIDEO_ENCODERS; i++) {
		if (obs_output_get_video_encoder2(out->output, i)) {
			out->split_video_required[i] = true;
			out->split_video_required_count++;
		}
	}
	for (size_t i = 0; i < MAX_OUTPUT_AUDIO_ENCODERS; i++) {
		if (obs_output_get_audio_encoder(out->output, i)) {
			out->split_audio_required[i] = true;
			out->split_audio_required_count++;
		}
	}
	os_atomic_set_bool(&out->manual_split, false);

	obs_data_t *settings = obs_output_get_settings(out->output);
	out->max_time = obs_data_get_int(settings, "max_time_sec") * 1000000LL;
	out->max_size = obs_data_get_int(settings, "max_size_mb") * 1024 * 1024;
	out->split_file_enabled = obs_data_get_bool(settings, "split_file");
	out->allow_overwrite = obs_data_get_bool(settings, "allow_overwrite");
	out->cur_size = 0;
	out->start_time = 0;
	out->total_bytes = 0;

	const char *path = obs_data_get_string(settings, "path");
	if (path && *path) {
		dstr_copy(&out->path, path);
	} else {
		generate_filename(out, &out->path, out->allow_overwrite);
		info("Output path not specified. Using generated path '%s'", out->path.array);
	}

	const char *muxer_settings = obs_data_get_string(settings, "muxer_settings");
	parse_custom_options(out, muxer_settings);

	int storage_profile = (int)obs_data_get_int(settings, "storage_profile");
	if (storage_profile < BUFFERED_FILE_STORAGE_BALANCED || storage_profile > BUFFERED_FILE_STORAGE_NVME)
		storage_profile = BUFFERED_FILE_STORAGE_BALANCED;
	out->storage_profile = (enum buffered_file_storage_profile)storage_profile;
	info("Using %s recording storage profile", storage_profile_name(out->storage_profile));

	obs_data_release(settings);

	if (!mp4_serializer_init(out)) {
		warn("Unable to open file '%s'", out->path.array);
		return false;
	}

	out->muxer = mp4_mux_create(out->output, &out->serializer, out->flags, out->muxer_flavor);
	if (!out->muxer) {
		(void)mp4_serializer_finish(out);
		warn("Unable to initialise the MP4/MOV muxer.");
		return false;
	}

	pthread_mutex_lock(&out->record_queue_mutex);
	out->record_queue_head = 0;
	out->record_queue_tail = 0;
	out->record_queue_count = 0;
	out->record_queue_bytes = 0;
	out->record_queue_in_flight_count = 0;
	out->record_queue_in_flight_bytes = 0;
	out->record_queue_peak_count = 0;
	out->record_queue_peak_bytes = 0;
	out->record_retained_peak_bytes = 0;
	out->record_queue_wait_ns_total = 0;
	out->record_queue_wait_ns_max = 0;
	out->record_queue_wait_samples = 0;
	out->record_queue_wait_over_1ms = 0;
	out->record_queue_wait_over_4ms = 0;
	out->record_queue_wait_over_16ms = 0;
	memset(out->record_queue_wait_histogram, 0, sizeof(out->record_queue_wait_histogram));
	out->record_worker_process_ns_total = 0;
	out->record_worker_process_ns_max = 0;
	out->record_worker_process_samples = 0;
	memset(out->record_worker_process_histogram, 0, sizeof(out->record_worker_process_histogram));
	out->mux_submit_ns_total = 0;
	out->mux_submit_ns_max = 0;
	out->mux_submit_samples = 0;
	memset(out->mux_submit_histogram, 0, sizeof(out->mux_submit_histogram));
	out->mux_submit_failures = 0;
	out->video_queue_packets = 0;
	out->video_queue_bytes = 0;
	out->video_in_flight_packets = 0;
	out->video_in_flight_bytes = 0;
	out->video_packets_queued = 0;
	out->video_bytes_queued = 0;
	out->video_packets_submitted_to_muxer = 0;
	out->video_bytes_submitted_to_muxer = 0;
	out->video_packets_discarded = 0;
	out->video_bytes_discarded = 0;
	out->video_packets_rejected = 0;
	out->video_bytes_rejected = 0;
	out->audio_queue_packets = 0;
	out->audio_queue_bytes = 0;
	out->audio_in_flight_packets = 0;
	out->audio_in_flight_bytes = 0;
	out->audio_packets_queued = 0;
	out->audio_bytes_queued = 0;
	out->audio_packets_submitted_to_muxer = 0;
	out->audio_bytes_submitted_to_muxer = 0;
	out->audio_packets_discarded = 0;
	out->audio_bytes_discarded = 0;
	out->audio_packets_rejected = 0;
	out->audio_bytes_rejected = 0;
	out->record_queue_limit_reached = false;
	out->record_retained_limit_reached = false;
	out->record_queue_accepting = true;
	out->record_shutdown_pending = false;
	out->record_stop_requested = false;
	out->record_discard_pending = false;
	out->record_capture_drained = false;
	out->capture_shutdown_started = false;
	out->record_worker_done = false;
	out->record_startup_complete = false;
	out->start_failed = false;
	out->stop_signal_sent = false;
	out->record_stop_code = 0;
	pthread_mutex_unlock(&out->record_queue_mutex);

	os_atomic_set_bool(&out->active, true);
	int thread_ret = pthread_create(&out->record_worker_thread, NULL, mp4_record_worker_thread, out);
	if (thread_ret != 0) {
		os_atomic_set_bool(&out->active, false);
		mp4_mux_destroy(out->muxer);
		out->muxer = NULL;
		(void)mp4_serializer_finish(out);
		warn("Unable to start the recording worker: %d", thread_ret);
		return false;
	}
	out->record_worker_started = true;

	/* add_packet_callback inserts at the front: BPM must run before packet capture. */
	obs_output_add_packet_callback(out->output, mp4_pkt_callback, out);
	if (out->enable_bpm) {
		info("Enabling BPM");
		obs_output_add_packet_callback(out->output, bpm_inject, NULL);
	}

	if (!obs_output_begin_data_capture(out->output, 0)) {
		pthread_mutex_lock(&out->record_queue_mutex);
		out->start_failed = true;
		out->record_queue_accepting = false;
		out->record_shutdown_pending = false;
		out->record_discard_pending = true;
		out->record_capture_drained = true;
		out->record_stop_requested = true;
		os_event_signal(out->record_queue_event);
		pthread_mutex_unlock(&out->record_queue_mutex);
		int join_ret = pthread_join(out->record_worker_thread, NULL);
		if (join_ret != 0) {
			warn("Unable to join the recording worker after data capture failed to start: %d", join_ret);
			return false;
		}

		out->record_worker_started = false;
		pthread_mutex_lock(&out->record_queue_mutex);
		out->start_failed = false;
		pthread_mutex_unlock(&out->record_queue_mutex);
		warn("OBS refused to begin data capture for the Hybrid MP4/MOV output.");
		return false;
	}

	pthread_mutex_lock(&out->record_queue_mutex);
	out->record_startup_complete = true;
	os_event_signal(out->record_queue_event);
	pthread_mutex_unlock(&out->record_queue_mutex);

	info("Writing Hybrid MP4/MOV file '%s'...", out->path.array);
	return true;
}

static inline bool should_split(struct mp4_output *out, struct encoder_packet *packet)
{
	/* split at video frame on primary track */
	if (packet->type != OBS_ENCODER_VIDEO || packet->track_idx > 0)
		return false;

	/* don't split group of pictures */
	if (!packet->keyframe)
		return false;

	if (os_atomic_load_bool(&out->manual_split))
		return true;

	/* reached maximum file size */
	if (out->max_size > 0 && out->cur_size + (int64_t)packet->size >= out->max_size)
		return true;

	/* reached maximum duration */
	if (out->max_time > 0) {
		const int64_t current_runtime = packet->dts_usec - out->start_time;
		/* Allow a small error in timestamps (up to 1 ms). */
		return out->max_time - current_runtime < 1000LL;
	}

	return false;
}

static void find_best_filename(struct dstr *path, bool space)
{
	int num = 2;

	if (!os_file_exists(path->array))
		return;

	const char *ext = strrchr(path->array, '.');
	if (!ext)
		return;

	size_t extstart = ext - path->array;
	struct dstr testpath;
	dstr_init_copy_dstr(&testpath, path);
	for (;;) {
		dstr_resize(&testpath, extstart);
		dstr_catf(&testpath, space ? " (%d)" : "_%d", num++);
		dstr_cat(&testpath, ext);

		if (!os_file_exists(testpath.array)) {
			dstr_free(path);
			dstr_init_move(path, &testpath);
			break;
		}
	}
}

static void generate_filename(struct mp4_output *out, struct dstr *dst, bool overwrite)
{
	obs_data_t *settings = obs_output_get_settings(out->output);
	const char *dir = obs_data_get_string(settings, "directory");
	const char *fmt = obs_data_get_string(settings, "format");
	const char *ext = obs_data_get_string(settings, "extension");
	bool space = obs_data_get_bool(settings, "allow_spaces");

	char *filename = os_generate_formatted_filename(ext, space, fmt);

	dstr_copy(dst, dir);
	dstr_replace(dst, "\\", "/");
	if (dstr_end(dst) != '/')
		dstr_cat_ch(dst, '/');
	dstr_cat(dst, filename);

	char *slash = strrchr(dst->array, '/');
	if (slash) {
		*slash = 0;
		os_mkdirs(dst->array);
		*slash = '/';
	}

	if (!overwrite)
		find_best_filename(dst, space);

	bfree(filename);
	obs_data_release(settings);
}

static bool change_file(struct mp4_output *out, struct mp4_record_item *start_item)
{
	uint64_t start_time = os_gettime_ns();

	bool mux_success = mp4_mux_finalise(out->muxer);
	if (serializer_get_pos(&out->serializer) == -1)
		mux_success = false;

	info("Waiting for file writer to finish...");
	bool writer_success = mp4_serializer_finish(out);
	mp4_mux_destroy(out->muxer);
	out->muxer = NULL;


	/* Keep chapter requests at/after the new segment boundary. */
	if (start_item->has_chapter_tick)
		mp4_prune_chapters_before(out, start_item->chapter_cts);

	info("File split complete. Finalization took %" PRIu64 " ms.", (os_gettime_ns() - start_time) / 1000000);
	if (!mux_success || !writer_success) {
		warn("Unable to finalise the previous recording file.");
		return false;
	}

	generate_filename(out, &out->path, out->allow_overwrite);
	info("Changing output file to '%s'", out->path.array);

	if (!mp4_serializer_init(out)) {
		warn("Unable to open file '%s'", out->path.array);
		return false;
	}

	out->muxer = mp4_mux_create(out->output, &out->serializer, out->flags, out->muxer_flavor);
	if (!out->muxer) {
		(void)mp4_serializer_finish(out);
		warn("Unable to initialise the next MP4/MOV muxer.");
		return false;
	}

	/* This runs on the recording worker, so the next file's empty_moov
	 * header can be committed before any split-buffer packet is submitted. */
	if (!mp4_mux_commit_header(out->muxer)) {
		warn("Unable to commit the initial recovery header for the next MP4/MOV segment.");
		return false;
	}

	calldata_t cd = {0};
	signal_handler_t *sh = obs_output_get_signal_handler(out->output);
	calldata_set_string(&cd, "next_file", out->path.array);
	signal_handler_signal(sh, "file_changed", &cd);
	calldata_free(&cd);

	out->cur_size = 0;
	out->start_time = start_item->packet.dts_usec;
	out->start_cts_ns = start_item->has_chapter_tick ? start_item->chapter_cts : 0;
	out->start_cts_valid = start_item->has_chapter_tick;
	out->received_first_keyframe = true;
	return true;
}

static void push_back_packet(struct mp4_output *out, struct mp4_record_item *item)
{
	/* Transfer the queue-owned reference and in-flight budget to split_buffer. */
	da_push_back(out->split_buffer, item);
	memset(item, 0, sizeof(*item));
}

static inline bool submit_packet(struct mp4_output *out, struct mp4_record_item *item)
{
	struct encoder_packet *pkt = &item->packet;
	const uint64_t mux_submit_start_ns = os_gettime_ns();
	const bool mux_submit_success = mp4_mux_submit_packet(out->muxer, pkt) == MP4_MUX_SUBMIT_SUCCESS;
	const uint64_t mux_submit_ns = os_gettime_ns() - mux_submit_start_ns;
	if (!mux_submit_success) {
		pthread_mutex_lock(&out->record_queue_mutex);
		out->mux_submit_ns_total += mux_submit_ns;
		if (mux_submit_ns > out->mux_submit_ns_max)
			out->mux_submit_ns_max = mux_submit_ns;
		out->mux_submit_samples++;
		mp4_record_latency_sample(out->mux_submit_histogram, mux_submit_ns);
		out->mux_submit_failures++;
		pthread_mutex_unlock(&out->record_queue_mutex);
		return false;
	}

	pthread_mutex_lock(&out->mutex);
	out->total_bytes += pkt->size;
	pthread_mutex_unlock(&out->mutex);
	out->cur_size += pkt->size;

	pthread_mutex_lock(&out->record_queue_mutex);
	out->mux_submit_ns_total += mux_submit_ns;
	if (mux_submit_ns > out->mux_submit_ns_max)
		out->mux_submit_ns_max = mux_submit_ns;
	out->mux_submit_samples++;
	mp4_record_latency_sample(out->mux_submit_histogram, mux_submit_ns);
	if (pkt->type == OBS_ENCODER_AUDIO) {
		item->packet_muxed = true;
		out->audio_packets_submitted_to_muxer++;
		out->audio_bytes_submitted_to_muxer += pkt->size;
	} else if (pkt->type == OBS_ENCODER_VIDEO) {
		item->packet_muxed = true;
		out->video_packets_submitted_to_muxer++;
		out->video_bytes_submitted_to_muxer += pkt->size;
	}
	mp4_record_queue_complete_locked(out, item);
	const size_t retained_bytes = mp4_record_total_retained_bytes_locked(out);
	if (retained_bytes > out->record_retained_peak_bytes)
		out->record_retained_peak_bytes = retained_bytes;
	pthread_mutex_unlock(&out->record_queue_mutex);
	return true;
}

static bool mp4_record_split_mark_track_seen(struct mp4_output *out, const struct encoder_packet *packet)
{
	if (packet->type == OBS_ENCODER_VIDEO && packet->keyframe &&
	    packet->track_idx < MAX_OUTPUT_VIDEO_ENCODERS &&
	    out->split_video_required[packet->track_idx] && !out->split_video_seen[packet->track_idx]) {
		out->split_video_seen[packet->track_idx] = true;
		out->split_video_seen_count++;
		return true;
	}

	if (packet->type == OBS_ENCODER_AUDIO && packet->track_idx < MAX_OUTPUT_AUDIO_ENCODERS &&
	    out->split_audio_required[packet->track_idx] && !out->split_audio_seen[packet->track_idx]) {
		out->split_audio_seen[packet->track_idx] = true;
		out->split_audio_seen_count++;
		return true;
	}

	return false;
}

static bool mp4_record_split_boundary_ready(const struct mp4_output *out)
{
	return out->split_video_seen_count == out->split_video_required_count &&
	       out->split_audio_seen_count == out->split_audio_required_count;
}

static bool mp4_record_process_packet(struct mp4_output *out, struct mp4_record_item *item)
{
	struct encoder_packet *packet = &item->packet;
	if (!out->muxer)
		return false;

	if (!out->received_first_keyframe && packet->type == OBS_ENCODER_VIDEO && packet->track_idx == 0 &&
	    packet->keyframe) {
		out->start_time = packet->dts_usec;
		out->received_first_keyframe = true;
	}
	if (!out->start_cts_valid && packet->type == OBS_ENCODER_VIDEO && packet->track_idx == 0 &&
	    item->has_chapter_tick) {
		out->start_cts_ns = item->chapter_cts;
		out->start_cts_valid = true;
	}

	if (out->split_file_enabled) {
		if (out->split_buffer.num) {
			/*
			 * The output's interleaver calls this worker queue in decode-time
			 * order. Once the primary video keyframe establishes the boundary,
			 * keep each secondary video track in the old segment until its
			 * first keyframe at/after that boundary. Moving its preceding
			 * non-keyframes would carry references across the segment boundary.
			 */
			const int64_t boundary_dts_usec = out->split_buffer.array[0].packet.dts_usec;
			if (packet->dts_usec >= boundary_dts_usec) {
				switch (packet->type) {
				case OBS_ENCODER_VIDEO:
					if (packet->track_idx >= MAX_OUTPUT_VIDEO_ENCODERS ||
					    !out->split_video_required[packet->track_idx])
						return false;

					if (!out->split_video_seen[packet->track_idx]) {
						if (!packet->keyframe) {
							/* Complete this track's old GOP in the previous file. */
							mp4_record_process_chapter_tick(out, item, true);
							if (!submit_packet(out, item))
								return false;
							return serializer_get_pos(&out->serializer) != -1;
						}

						if (!mp4_record_split_mark_track_seen(out, packet))
							return false;
					}
					break;

				case OBS_ENCODER_AUDIO:
					if (packet->track_idx >= MAX_OUTPUT_AUDIO_ENCODERS ||
					    !out->split_audio_required[packet->track_idx])
						return false;

					if (!out->split_audio_seen[packet->track_idx] &&
					    !mp4_record_split_mark_track_seen(out, packet))
						return false;
					break;

				default:
					return false;
				}

				/*
				 * The triggering packet belongs to the new segment. Retain
				 * it with the queue's existing byte/count accounting until
				 * every configured track has reached a valid boundary.
				 */
				push_back_packet(out, item);
				if (!mp4_record_split_boundary_ready(out))
					return true;

				struct mp4_record_item *first_item = &out->split_buffer.array[0];
				mp4_record_process_chapter_tick(out, first_item, false);
				if (!change_file(out, first_item))
					return false;
				out->split_file_ready = true;
			}
		} else if (should_split(out, packet)) {
			/* The primary video keyframe begins the new segment boundary. */
			if (!mp4_record_split_mark_track_seen(out, packet))
				return false;
			push_back_packet(out, item);
			return true;
		}
	}
	if (out->split_file_ready) {
		bool success = true;
		for (size_t i = 0; i < out->split_buffer.num; i++) {
			struct mp4_record_item *split_item = &out->split_buffer.array[i];
			mp4_record_process_chapter_tick(out, split_item, true);
			if (!submit_packet(out, split_item))
				success = false;
			mp4_record_item_release(out, split_item);
		}

		da_free(out->split_buffer);
		out->split_file_ready = false;
		memset(out->split_video_seen, 0, sizeof(out->split_video_seen));
		out->split_video_seen_count = 0;
		memset(out->split_audio_seen, 0, sizeof(out->split_audio_seen));
		out->split_audio_seen_count = 0;
		os_atomic_set_bool(&out->manual_split, false);
		if (!success)
			return false;

		/*
		 * The boundary packet was transferred into split_buffer above.
		 * It has now been submitted with the rest of that buffer; do not
		 * read or submit the cleared worker item a second time.
		 */
		return serializer_get_pos(&out->serializer) != -1;
	}

	/* The triggering packet may be the first packet in a video-only segment. */
	mp4_record_process_chapter_tick(out, item, true);

	if (!submit_packet(out, item))
		return false;
	return serializer_get_pos(&out->serializer) != -1;
}

static void mp4_record_finish(struct mp4_output *out, int stop_code)
{
	uint64_t start_time = os_gettime_ns();

	os_atomic_set_bool(&out->active, false);
	pthread_mutex_lock(&out->record_queue_mutex);
	out->record_queue_accepting = false;
	pthread_mutex_unlock(&out->record_queue_mutex);

	bool mux_success = true;
	if (out->muxer && out->split_buffer.num) {
		/* If stop arrives while waiting for a split boundary, keep accepted
		 * packets in the current file instead of silently dropping them. */
		for (size_t i = 0; i < out->split_buffer.num; i++) {
			struct mp4_record_item *item = &out->split_buffer.array[i];
			mp4_record_process_chapter_tick(out, item, true);
			if (!submit_packet(out, item))
				mux_success = false;
		}
	}

	for (size_t i = 0; i < out->split_buffer.num; i++)
		mp4_record_item_release(out, &out->split_buffer.array[i]);
	da_free(out->split_buffer);
	out->split_file_ready = false;
	memset(out->split_video_seen, 0, sizeof(out->split_video_seen));
	out->split_video_seen_count = 0;
	memset(out->split_audio_seen, 0, sizeof(out->split_audio_seen));
	out->split_audio_seen_count = 0;

	uint64_t audio_queued, audio_queued_bytes, audio_muxed, audio_muxed_bytes;
	uint64_t audio_discarded, audio_discarded_bytes, audio_rejected, audio_rejected_bytes;
	size_t audio_queue_pending, audio_queue_pending_bytes, audio_in_flight, audio_in_flight_bytes;
	uint64_t video_queued, video_queued_bytes, video_muxed, video_muxed_bytes;
	uint64_t video_discarded, video_discarded_bytes, video_rejected, video_rejected_bytes;
	size_t video_queue_pending, video_queue_pending_bytes, video_in_flight, video_in_flight_bytes;
	uint64_t queue_wait_ns_total, queue_wait_ns_max, queue_wait_samples;
	uint64_t queue_wait_over_1ms, queue_wait_over_4ms, queue_wait_over_16ms;
	uint64_t worker_process_ns_total, worker_process_ns_max, worker_process_samples;
	uint64_t mux_submit_ns_total, mux_submit_ns_max, mux_submit_samples, mux_submit_failures;
	uint64_t queue_wait_histogram[MP4_RECORD_LATENCY_BUCKETS];
	uint64_t worker_process_histogram[MP4_RECORD_LATENCY_BUCKETS];
	uint64_t mux_submit_histogram[MP4_RECORD_LATENCY_BUCKETS];
	size_t record_queue_peak_packets, record_queue_peak_bytes, retained_peak_bytes;
	pthread_mutex_lock(&out->record_queue_mutex);
	audio_queued = out->audio_packets_queued;
	audio_queued_bytes = out->audio_bytes_queued;
	audio_muxed = out->audio_packets_submitted_to_muxer;
	audio_muxed_bytes = out->audio_bytes_submitted_to_muxer;
	audio_discarded = out->audio_packets_discarded;
	audio_discarded_bytes = out->audio_bytes_discarded;
	audio_rejected = out->audio_packets_rejected;
	audio_rejected_bytes = out->audio_bytes_rejected;
	audio_queue_pending = out->audio_queue_packets;
	audio_queue_pending_bytes = out->audio_queue_bytes;
	audio_in_flight = out->audio_in_flight_packets;
	audio_in_flight_bytes = out->audio_in_flight_bytes;
	video_queued = out->video_packets_queued;
	video_queued_bytes = out->video_bytes_queued;
	video_muxed = out->video_packets_submitted_to_muxer;
	video_muxed_bytes = out->video_bytes_submitted_to_muxer;
	video_discarded = out->video_packets_discarded;
	video_discarded_bytes = out->video_bytes_discarded;
	video_rejected = out->video_packets_rejected;
	video_rejected_bytes = out->video_bytes_rejected;
	video_queue_pending = out->video_queue_packets;
	video_queue_pending_bytes = out->video_queue_bytes;
	video_in_flight = out->video_in_flight_packets;
	video_in_flight_bytes = out->video_in_flight_bytes;
	queue_wait_ns_total = out->record_queue_wait_ns_total;
	queue_wait_ns_max = out->record_queue_wait_ns_max;
	queue_wait_samples = out->record_queue_wait_samples;
	queue_wait_over_1ms = out->record_queue_wait_over_1ms;
	queue_wait_over_4ms = out->record_queue_wait_over_4ms;
	queue_wait_over_16ms = out->record_queue_wait_over_16ms;
	worker_process_ns_total = out->record_worker_process_ns_total;
	worker_process_ns_max = out->record_worker_process_ns_max;
	worker_process_samples = out->record_worker_process_samples;
	mux_submit_ns_total = out->mux_submit_ns_total;
	mux_submit_ns_max = out->mux_submit_ns_max;
	mux_submit_samples = out->mux_submit_samples;
	mux_submit_failures = out->mux_submit_failures;
	memcpy(queue_wait_histogram, out->record_queue_wait_histogram, sizeof(queue_wait_histogram));
	memcpy(worker_process_histogram, out->record_worker_process_histogram, sizeof(worker_process_histogram));
	memcpy(mux_submit_histogram, out->mux_submit_histogram, sizeof(mux_submit_histogram));
	record_queue_peak_packets = out->record_queue_peak_count;
	record_queue_peak_bytes = out->record_queue_peak_bytes;
	retained_peak_bytes = out->record_retained_peak_bytes;
	pthread_mutex_unlock(&out->record_queue_mutex);
	blog(LOG_INFO,
	     "[%s output: '%s'] Audio packet summary: queued=%" PRIu64 " queued_bytes=%" PRIu64
	     " submitted_to_muxer=%" PRIu64 " submitted_bytes=%" PRIu64
	     " discarded=%" PRIu64 " discarded_bytes=%" PRIu64
	     " rejected=%" PRIu64 " rejected_bytes=%" PRIu64
	     " queue_pending=%zu queue_pending_bytes=%zu in_flight=%zu in_flight_bytes=%zu.",
	     out->muxer_flavor == FLAVOR_MOV ? "mov" : "mp4", obs_output_get_name(out->output),
	     audio_queued, audio_queued_bytes, audio_muxed, audio_muxed_bytes,
	     audio_discarded, audio_discarded_bytes, audio_rejected, audio_rejected_bytes,
	     audio_queue_pending, audio_queue_pending_bytes, audio_in_flight, audio_in_flight_bytes);
	info("Video packet summary: queued=%" PRIu64 " queued_bytes=%" PRIu64
	     " submitted_to_muxer=%" PRIu64 " submitted_bytes=%" PRIu64
	     " discarded=%" PRIu64 " discarded_bytes=%" PRIu64
	     " rejected=%" PRIu64 " rejected_bytes=%" PRIu64
	     " queue_pending=%zu queue_pending_bytes=%zu in_flight=%zu in_flight_bytes=%zu.",
	     video_queued, video_queued_bytes, video_muxed, video_muxed_bytes,
	     video_discarded, video_discarded_bytes, video_rejected, video_rejected_bytes,
	     video_queue_pending, video_queue_pending_bytes, video_in_flight, video_in_flight_bytes);
	info("Recording worker timing_us(avg/max): queue_wait=%llu/%llu samples=%llu over_1ms=%llu over_4ms=%llu "
	     "over_16ms=%llu packet_process=%llu/%llu(%llu) mux_submit=%llu/%llu(%llu) mux_failures=%llu "
	     "queue_peak=%zu packets/%zu bytes retained_peak=%zu bytes.",
	     (unsigned long long)(queue_wait_samples ? queue_wait_ns_total / queue_wait_samples / 1000 : 0),
	     (unsigned long long)(queue_wait_ns_max / 1000), (unsigned long long)queue_wait_samples,
	     (unsigned long long)queue_wait_over_1ms, (unsigned long long)queue_wait_over_4ms,
	     (unsigned long long)queue_wait_over_16ms,
	     (unsigned long long)(worker_process_samples ? worker_process_ns_total / worker_process_samples / 1000 : 0),
	     (unsigned long long)(worker_process_ns_max / 1000), (unsigned long long)worker_process_samples,
	     (unsigned long long)(mux_submit_samples ? mux_submit_ns_total / mux_submit_samples / 1000 : 0),
	     (unsigned long long)(mux_submit_ns_max / 1000), (unsigned long long)mux_submit_samples,
	     (unsigned long long)mux_submit_failures, record_queue_peak_packets, record_queue_peak_bytes,
	     retained_peak_bytes);
	info("Recording worker latency buckets_us(p50/p95/p99; 1,024,001 means >1,024,000): "
	     "queue_wait=%llu/%llu/%llu packet_process=%llu/%llu/%llu mux_submit=%llu/%llu/%llu.",
	     (unsigned long long)mp4_record_latency_percentile_us(queue_wait_histogram, queue_wait_samples, 500),
	     (unsigned long long)mp4_record_latency_percentile_us(queue_wait_histogram, queue_wait_samples, 950),
	     (unsigned long long)mp4_record_latency_percentile_us(queue_wait_histogram, queue_wait_samples, 990),
	     (unsigned long long)mp4_record_latency_percentile_us(worker_process_histogram, worker_process_samples, 500),
	     (unsigned long long)mp4_record_latency_percentile_us(worker_process_histogram, worker_process_samples, 950),
	     (unsigned long long)mp4_record_latency_percentile_us(worker_process_histogram, worker_process_samples, 990),
	     (unsigned long long)mp4_record_latency_percentile_us(mux_submit_histogram, mux_submit_samples, 500),
	     (unsigned long long)mp4_record_latency_percentile_us(mux_submit_histogram, mux_submit_samples, 950),
	     (unsigned long long)mp4_record_latency_percentile_us(mux_submit_histogram, mux_submit_samples, 990));

	uint64_t mux_finalise_ns = 0;
	if (out->muxer) {
		const uint64_t mux_finalise_start_ns = os_gettime_ns();
		bool finalise_success = mp4_mux_finalise(out->muxer);
		mux_finalise_ns = os_gettime_ns() - mux_finalise_start_ns;
		if (serializer_get_pos(&out->serializer) == -1)
			finalise_success = false;
		mux_success = mux_success && finalise_success;
		mp4_mux_destroy(out->muxer);
		out->muxer = NULL;
	}

	/* deactivate is emitted after all encoder packet callbacks have drained. */
	obs_output_remove_packet_callback(out->output, mp4_pkt_callback, out);
	if (out->enable_bpm) {
		obs_output_remove_packet_callback(out->output, bpm_inject, NULL);
		bpm_destroy(out->output);
	}

	struct buffered_file_serializer_stats writer_stats = {0};
	pthread_mutex_lock(&out->serializer_stats_mutex);
	const bool writer_stats_available = out->serializer.data &&
		buffered_file_serializer_get_stats(&out->serializer, &writer_stats);
	pthread_mutex_unlock(&out->serializer_stats_mutex);

	const uint64_t writer_finish_start_ns = os_gettime_ns();
	bool writer_success = mp4_serializer_finish(out);
	const uint64_t writer_finish_ns = os_gettime_ns() - writer_finish_start_ns;
	info("Mux finalisation=%llu us; writer drain/close=%llu us.",
	     (unsigned long long)(mux_finalise_ns / 1000), (unsigned long long)(writer_finish_ns / 1000));
	if (writer_stats_available) {
		info("File writer snapshot before final drain: queued=%zu bytes in_flight=%zu bytes peak_pending=%zu bytes "
		     "bytes_written=%llu fwrite_us(avg/max)=%llu/%llu count=%llu "
		     "flush_us(avg/max)=%llu/%llu count=%llu "
		     "producer_wait_us(total/max/count)=%llu/%llu/%llu current_wait=%llu us waiting=%s "
		     "allocated=%zu/%zu bytes output_error=%s.",
		     writer_stats.queued_bytes, writer_stats.in_flight_bytes, writer_stats.peak_pending_bytes,
		     (unsigned long long)writer_stats.bytes_written,
		     (unsigned long long)(writer_stats.write_count
					      ? writer_stats.write_time_ns / writer_stats.write_count / 1000
					      : 0),
		     (unsigned long long)(writer_stats.max_write_time_ns / 1000),
		     (unsigned long long)writer_stats.write_count,
		     (unsigned long long)(writer_stats.flush_count
					      ? writer_stats.flush_time_ns / writer_stats.flush_count / 1000
					      : 0),
		     (unsigned long long)(writer_stats.max_flush_time_ns / 1000),
		     (unsigned long long)writer_stats.flush_count,
		     (unsigned long long)(writer_stats.producer_wait_time_ns / 1000),
		     (unsigned long long)(writer_stats.max_producer_wait_ns / 1000),
		     (unsigned long long)writer_stats.producer_wait_count,
		     (unsigned long long)(writer_stats.current_producer_wait_ns / 1000),
		     writer_stats.producer_waiting ? "true" : "false", writer_stats.allocated_bytes,
		     writer_stats.buffer_capacity_bytes, writer_stats.output_error ? "true" : "false");
	} else {
		info("File writer statistics were unavailable before final drain.");
	}
	mp4_clear_chapters(out);

	if (!mux_success || !writer_success) {
		warn("Recording finalisation or storage I/O failed.");
		stop_code = OBS_OUTPUT_ERROR;
	}

	info("File output complete. Finalization took %" PRIu64 " ms.",
	     (os_gettime_ns() - start_time) / 1000000);

	bool notify_final_error = false;
	pthread_mutex_lock(&out->record_queue_mutex);
	bool suppress_stop_signal = out->destroying || out->start_failed;
	if (out->record_stop_code)
		stop_code = out->record_stop_code;
	if (!suppress_stop_signal && stop_code && !out->stop_signal_sent) {
		out->stop_signal_sent = true;
		notify_final_error = true;
	}
	out->record_worker_done = true;
	pthread_mutex_unlock(&out->record_queue_mutex);

	/* Capture is already deactivated; only report a failure discovered during
	 * mux finalisation or writer close. */
	if (notify_final_error)
		obs_output_signal_stop(out->output, stop_code);
}

static void *mp4_record_worker_thread(void *data)
{
	struct mp4_output *out = data;
	os_set_thread_name("Hybrid MP4/MOV recording worker");

	/*
	 * Commit empty_moov from the recording worker, not mp4_output_start().
	 * The header is already enqueued by muxer creation; this barrier ensures
	 * it reaches the OS file cache before the worker starts consuming media.
	 */
	if (!mp4_mux_commit_header(out->muxer)) {
		warn("Unable to commit the initial MP4/MOV recovery header.");
		pthread_mutex_lock(&out->record_queue_mutex);
		out->record_queue_accepting = false;
		out->record_discard_pending = true;
		out->record_stop_code = OBS_OUTPUT_ERROR;
		while (!out->record_startup_complete && !out->start_failed && !out->destroying) {
			os_event_reset(out->record_queue_event);
			pthread_mutex_unlock(&out->record_queue_mutex);
			os_event_wait(out->record_queue_event);
			pthread_mutex_lock(&out->record_queue_mutex);
		}
		const bool capture_started = out->record_startup_complete && !out->start_failed && !out->destroying;
		pthread_mutex_unlock(&out->record_queue_mutex);
		if (capture_started)
			mp4_record_begin_shutdown(out, OBS_OUTPUT_ERROR, true);
	}

	for (;;) {
		struct mp4_record_item item = {0};
		bool have_item = false;
		bool discard_item = false;
		bool finish = false;
		bool request_shutdown = false;
		int stop_code = 0;

		pthread_mutex_lock(&out->record_queue_mutex);
		if (out->record_shutdown_pending) {
			out->record_shutdown_pending = false;
			/*
			 * Always pass the pending code through begin_shutdown. A late
			 * encoder error must upgrade a stop that has already started or
			 * even completed its capture drain; begin_shutdown handles that
			 * without initiating a second drain.
			 */
			request_shutdown = !out->destroying && !out->start_failed && !out->record_worker_done;
			stop_code = out->record_stop_code;
		}
		if (out->record_queue_count) {
			item = out->record_queue[out->record_queue_head];
			memset(&out->record_queue[out->record_queue_head], 0,
			       sizeof(out->record_queue[out->record_queue_head]));
			out->record_queue_head = (out->record_queue_head + 1) % MP4_RECORD_QUEUE_CAPACITY;
			out->record_queue_count--;
			out->record_queue_bytes -= item.byte_size;
			out->record_queue_in_flight_count++;
			out->record_queue_in_flight_bytes += item.byte_size;
			if (item.queued_ns) {
				const uint64_t dequeue_ns = os_gettime_ns();
				const uint64_t queue_wait_ns = dequeue_ns >= item.queued_ns ? dequeue_ns - item.queued_ns : 0;
				out->record_queue_wait_ns_total += queue_wait_ns;
				if (queue_wait_ns > out->record_queue_wait_ns_max)
					out->record_queue_wait_ns_max = queue_wait_ns;
				out->record_queue_wait_samples++;
				mp4_record_latency_sample(out->record_queue_wait_histogram, queue_wait_ns);
				if (queue_wait_ns > 1000000ULL)
					out->record_queue_wait_over_1ms++;
				if (queue_wait_ns > 4000000ULL)
					out->record_queue_wait_over_4ms++;
				if (queue_wait_ns > 16000000ULL)
					out->record_queue_wait_over_16ms++;
			}
			if (item.packet.type == OBS_ENCODER_AUDIO) {
				if (out->audio_queue_packets)
					out->audio_queue_packets--;
				if (item.packet.size <= out->audio_queue_bytes)
					out->audio_queue_bytes -= item.packet.size;
				else
					out->audio_queue_bytes = 0;
				out->audio_in_flight_packets++;
				out->audio_in_flight_bytes += item.packet.size;
			} else if (item.packet.type == OBS_ENCODER_VIDEO) {
				if (out->video_queue_packets)
					out->video_queue_packets--;
				if (item.packet.size <= out->video_queue_bytes)
					out->video_queue_bytes -= item.packet.size;
				else
					out->video_queue_bytes = 0;
				out->video_in_flight_packets++;
				out->video_in_flight_bytes += item.packet.size;
			}
			have_item = true;
			discard_item = out->record_discard_pending;
		} else if (out->record_stop_requested) {
			finish = true;
			stop_code = out->record_stop_code;
		} else {
			os_event_reset(out->record_queue_event);
		}
		pthread_mutex_unlock(&out->record_queue_mutex);

		/*
		 * Overflow and encoder NULL sentinels arrive inside libobs callback
		 * dispatch. Start capture shutdown here, outside pkt_callbacks_mutex,
		 * so a synchronous drain fallback cannot deadlock that dispatcher.
		 */
		if (request_shutdown)
			mp4_record_begin_shutdown(out, stop_code, false);

		if (have_item) {
			if (!discard_item) {
				const uint64_t process_start_ns = os_gettime_ns();
				const bool process_success = mp4_record_process_packet(out, &item);
				const uint64_t process_ns = os_gettime_ns() - process_start_ns;
				/* The recording worker is the sole writer and reads these counters
				 * itself after the queue has drained; no queue lock is needed. */
				out->record_worker_process_ns_total += process_ns;
				if (process_ns > out->record_worker_process_ns_max)
					out->record_worker_process_ns_max = process_ns;
				out->record_worker_process_samples++;
				mp4_record_latency_sample(out->record_worker_process_histogram, process_ns);
				if (!process_success) {
					warn("The recording worker could not submit a packet to the MP4/MOV muxer.");
					mp4_record_request_failure(out, OBS_OUTPUT_ERROR);
				}
			}

			mp4_record_item_release(out, &item);
			continue;
		}

		if (finish) {
			mp4_record_finish(out, stop_code);
			return NULL;
		}

		os_event_wait(out->record_queue_event);
	}
}

static void mp4_output_stop(void *data, uint64_t ts)
{
	struct mp4_output *out = data;
	out->stop_ts = ts / 1000;
	os_atomic_set_bool(&out->stopping, true);

	mp4_record_begin_shutdown(out, 0, false);
}

static void mp4_output_packet(void *data, struct encoder_packet *packet)
{
	struct mp4_output *out = data;

	/*
	 * Normal packets are queued by mp4_pkt_callback(), which also receives
	 * the matching encoder_packet_time. libobs calls this output callback
	 * directly for the NULL error sentinel from full_stop().
	 */
	if (!packet)
		mp4_record_schedule_shutdown(out, OBS_OUTPUT_ENCODE_ERROR);
}


static obs_properties_t *mp4_output_properties(void *unused)
{
	UNUSED_PARAMETER(unused);

	obs_properties_t *props = obs_properties_create();

	obs_properties_add_text(props, "path", obs_module_text("MP4Output.FilePath"), OBS_TEXT_DEFAULT);

	obs_property_t *storage_profile =
		obs_properties_add_list(props, "storage_profile", obs_module_text("MP4Output.StorageProfile"),
					OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(storage_profile, obs_module_text("MP4Output.StorageProfile.Balanced"),
				  BUFFERED_FILE_STORAGE_BALANCED);
	obs_property_list_add_int(storage_profile, obs_module_text("MP4Output.StorageProfile.HDD"),
				  BUFFERED_FILE_STORAGE_HDD);
	obs_property_list_add_int(storage_profile, obs_module_text("MP4Output.StorageProfile.SATA"),
				  BUFFERED_FILE_STORAGE_SATA_SSD);
	obs_property_list_add_int(storage_profile, obs_module_text("MP4Output.StorageProfile.NVMe"),
				  BUFFERED_FILE_STORAGE_NVME);
	obs_properties_add_text(props, "storage_profile_info", obs_module_text("MP4Output.StorageProfile.Info"),
			 OBS_TEXT_INFO);

	obs_properties_add_text(props, "muxer_settings", "muxer_settings", OBS_TEXT_DEFAULT);
	return props;
}

uint64_t mp4_output_total_bytes(void *data)
{
	struct mp4_output *out = data;
	pthread_mutex_lock(&out->mutex);
	uint64_t total_bytes = out->total_bytes;
	pthread_mutex_unlock(&out->mutex);
	return total_bytes;
}

struct obs_output_info mp4_output_info = {
	.id = "mp4_output",
	.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK_AV | OBS_OUTPUT_CAN_PAUSE,
	.encoded_video_codecs = "h264;hevc;av1",
	.encoded_audio_codecs = "aac;alac;flac;opus",
	.get_name = mp4_output_name,
	.create = mp4_output_create,
	.destroy = mp4_output_destroy,
	.start = mp4_output_start,
	.stop = mp4_output_stop,
	.encoded_packet = mp4_output_packet,
	.get_properties = mp4_output_properties,
	.get_total_bytes = mp4_output_total_bytes,
};

struct obs_output_info mov_output_info = {
	.id = "mov_output",
	.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK_AV | OBS_OUTPUT_CAN_PAUSE,
	.encoded_video_codecs = "h264;hevc;prores",
	.encoded_audio_codecs = "aac;alac",
	.get_name = mov_output_name,
	.create = mov_output_create,
	.destroy = mp4_output_destroy,
	.start = mp4_output_start,
	.stop = mp4_output_stop,
	.encoded_packet = mp4_output_packet,
	.get_properties = mp4_output_properties,
	.get_total_bytes = mp4_output_total_bytes,
};
