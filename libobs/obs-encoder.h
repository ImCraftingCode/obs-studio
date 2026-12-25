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

#pragma once

/**
 * @file
 * @brief header for modules implementing encoders.
 *
 * Encoders are modules that implement some codec that can be used by libobs
 * to process output data.
 */

#ifdef __cplusplus
extern "C" {
#endif

struct obs_encoder;
typedef struct obs_encoder obs_encoder_t;

#define OBS_ENCODER_CAP_DEPRECATED (1 << 0)
#define OBS_ENCODER_CAP_PASS_TEXTURE (1 << 1)
#define OBS_ENCODER_CAP_DYN_BITRATE (1 << 2)
#define OBS_ENCODER_CAP_INTERNAL (1 << 3)
#define OBS_ENCODER_CAP_ROI (1 << 4)
#define OBS_ENCODER_CAP_SCALING (1 << 5)
#define OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE (1 << 6)

/** Specifies the encoder type */
enum obs_encoder_type {
	OBS_ENCODER_AUDIO, /**< The encoder provides an audio codec */
	OBS_ENCODER_VIDEO  /**< The encoder provides a video codec */
};
/** Cumulative measurements for the generic libobs audio-encoder path. Time values are nanoseconds. */
struct obs_encoder_audio_stats {
	uint64_t input_callbacks, input_samples, paused_samples;
	uint64_t sync_wait_callbacks, sync_wait_samples;
	uint64_t buffered_samples, peak_buffered_samples, trailing_samples_on_stop;
	uint64_t encode_calls, encode_samples, encode_failures;
	uint64_t encode_time_ns_total, encode_time_ns_max;
	uint64_t packets_produced, bytes_produced, packet_dispatches, packet_callback_invocations;
	uint64_t packet_dispatch_time_ns_total, packet_dispatch_time_ns_max;
	uint64_t receive_callback_time_ns_total, receive_callback_time_ns_max;
	uint64_t flush_calls, flush_packets, flush_failures, flush_drained;
	uint64_t flush_time_ns_total, flush_time_ns_max;
};

/* Live queue and latency snapshot for asynchronous video encoders. */
enum obs_encoder_video_pipeline_bottleneck {
	OBS_ENCODER_VIDEO_PIPELINE_NO_PRESSURE,
	OBS_ENCODER_VIDEO_PIPELINE_WORKER_FAILED,
	OBS_ENCODER_VIDEO_PIPELINE_INPUT_RETENTION_FULL,
	OBS_ENCODER_VIDEO_PIPELINE_NVENC_RING_FULL,
	OBS_ENCODER_VIDEO_PIPELINE_SUBMISSION_QUEUE_BACKED_UP,
	OBS_ENCODER_VIDEO_PIPELINE_INPUT_SURFACES_OCCUPIED,
	OBS_ENCODER_VIDEO_PIPELINE_COMPLETION_QUEUE_BACKED_UP,
	OBS_ENCODER_VIDEO_PIPELINE_SHARED_GPU_POOL_EXHAUSTED,
	OBS_ENCODER_VIDEO_PIPELINE_SHARED_GPU_QUEUE_BACKED_UP,
	OBS_ENCODER_VIDEO_PIPELINE_ENCODER_LANE_POOL_EXHAUSTED,
	OBS_ENCODER_VIDEO_PIPELINE_ENCODER_LANE_QUEUE_BACKED_UP,
};

struct obs_encoder_video_pipeline_stats {
	bool worker_active;
	bool output_failed;
	bool async_completion_enabled;
	bool iterative;
	uint32_t input_slots_used, input_slots_capacity;
	uint32_t deferred_slots_used, deferred_slots_capacity;
	uint32_t submission_queue_used, submission_queue_capacity;
	uint32_t nvenc_in_flight, nvenc_capacity, completion_pending;
	bool completion_processing;
	uint64_t requests_queued, submissions_accepted;
	uint64_t packets_produced, bytes_produced;
	uint64_t callback_failures, submission_errors, completion_timeouts;
	uint64_t queue_dispatch_avg_us, queue_dispatch_max_us;
	uint64_t encode_call_avg_us, encode_call_max_us;
	uint64_t submit_completion_avg_us, submit_completion_max_us;
	uint64_t bitstream_lock_avg_us, bitstream_lock_max_us;
	enum obs_encoder_video_pipeline_bottleneck bottleneck;

	/* Mix-wide shared texture pool; repeated on each encoder using this mix. */
	bool shared_gpu_snapshot_valid;
	bool shared_gpu_pool_present;
	bool shared_gpu_overflowed;
	bool shared_gpu_active_sequence;
	uint32_t shared_gpu_queue_depth, shared_gpu_surface_capacity;
	uint32_t shared_gpu_surfaces_in_use, shared_gpu_surfaces_available;
	uint32_t shared_gpu_surfaces_retired, shared_gpu_producers, shared_gpu_active_encoders;
	uint64_t shared_gpu_sequence_backlog;
	uint64_t shared_gpu_fanout_avg_us, shared_gpu_fanout_max_us;
	uint64_t shared_gpu_fanout_failures;
	bool shared_gpu_memory_budget_valid;
	uint64_t shared_gpu_pool_allocated_bytes, shared_gpu_pool_peak_allocated_bytes;
	uint64_t shared_gpu_pool_budget_bytes;
	uint64_t shared_gpu_adapter_budget_bytes, shared_gpu_adapter_usage_bytes, shared_gpu_adapter_headroom_bytes;
	uint64_t shared_gpu_pool_allocation_count, shared_gpu_pool_release_count;
	uint64_t shared_gpu_pool_growth_requests, shared_gpu_pool_growth_successes;
	uint64_t shared_gpu_pool_growth_failures, shared_gpu_pool_growth_budget_denials;

	/* Per-encoder isolation lane; the shared source pool is reported separately. */
	bool lane_snapshot_valid;
	bool lane_present;
	bool lane_worker_active;
	bool lane_worker_processing;
	bool lane_overflowed;
	bool lane_failed;
	uint32_t lane_queue_depth, lane_queue_peak;
	uint32_t lane_surface_capacity, lane_surfaces_in_use;
	uint32_t lane_surfaces_available, lane_surfaces_retired;
	uint32_t lane_dispatch_references;
	uint64_t lane_dispatched_sequence, lane_completed_sequence;
	uint64_t lane_callback_avg_us, lane_callback_max_us;
	uint64_t lane_dispatch_failures, lane_queue_saturations, lane_callback_failures;

	/* Core packet handoff, after NVENC has produced the packet. */
	bool core_video_snapshot_valid;
	uint64_t core_video_packets_received, core_video_bytes_received;
	uint64_t core_video_packet_dispatches, core_video_callback_invocations;
	uint64_t core_video_dispatch_avg_us, core_video_dispatch_max_us;
};

typedef bool (*obs_encoder_video_pipeline_stats_cb)(void *data,
						    struct obs_encoder_video_pipeline_stats *stats);

/* encoder_packet_time is used for timestamping events associated
 * with each video frame. This is useful for deriving absolute
 * timestamps (i.e. wall-clock based formats) and measuring latency.
 *
 * For each frame, there are four events of interest, described in
 * the encoder_packet_time struct, namely cts, fer, ferc, and pir.
 * The timebase of these four events is os_gettime_ns(), which provides
 * very high resolution timestamping, and the ability to convert the
 * timing to any other time format.
 *
 * Each frame follows a timeline in the following temporal order:
 *   CTS, FER, FERC, PIR
 *
 * PTS is the integer-based monotonically increasing value that is used
 * to associate an encoder_packet_time entry with a specific encoder_packet.
 */
struct encoder_packet_time {
	/* PTS used to associate uncompressed frames with encoded packets. */
	int64_t pts;

	/* Composition timestamp is when the frame was rendered,
	 * captured via os_gettime_ns().
	 */
	uint64_t cts;

	/* FERC (Frame Encode Request) is when the frame was
	 * submitted to the encoder for encoding via the encode
	 * callback (e.g. encode_texture2()), captured via os_gettime_ns().
	 */
	uint64_t fer;

	/* FERC (Frame Encode Request Complete) is when
	 * the associated FER event completed. If the encode
	 * is synchronous with the call, this means FERC - FEC
	 * measures the actual encode time, otherwise if the
	 * encode is asynchronous, it measures the pipeline
	 * delay between encode request and encode complete.
	 * FERC is also captured via os_gettime_ns().
	 */
	uint64_t ferc;

	/* PIR (Packet Interleave Request) is when the encoded packet
	 * is interleaved with the stream. PIR is captured via
	 * os_gettime_ns(). The difference between PIR and CTS gives
	 * the total latency between frame rendering
	 * and packet interleaving.
	 */
	uint64_t pir;
};

/** Encoder output packet */
struct encoder_packet {
	uint8_t *data; /**< Packet data */
	size_t size;   /**< Packet size */

	int64_t pts; /**< Presentation timestamp */
	int64_t dts; /**< Decode timestamp */

	int32_t timebase_num; /**< Timebase numerator */
	int32_t timebase_den; /**< Timebase denominator */

	enum obs_encoder_type type; /**< Encoder type */

	bool keyframe; /**< Is a keyframe */

	/* ---------------------------------------------------------------- */
	/* Internal video variables (will be parsed automatically) */

	/* DTS in microseconds */
	int64_t dts_usec;

	/* System DTS in microseconds */
	int64_t sys_dts_usec;

	/**
	 * Packet priority
	 *
	 * This is generally use by video encoders to specify the priority
	 * of the packet.
	 */
	int priority;

	/**
	 * Dropped packet priority
	 *
	 * If this packet needs to be dropped, the next packet must be of this
	 * priority or higher to continue transmission.
	 */
	int drop_priority;

	/** Audio track index (used with outputs) */
	size_t track_idx;

	/** Encoder from which the track originated from */
	obs_encoder_t *encoder;

};

/** Encoder input frame */
struct encoder_frame {
	/** Data for the frame/audio */
	uint8_t *data[MAX_AV_PLANES];

	/** size of each plane */
	uint32_t linesize[MAX_AV_PLANES];

	/** Number of frames (audio only) */
	uint32_t frames;

	/** Presentation timestamp */
	int64_t pts;
};

/** Encoder region of interest */
struct obs_encoder_roi {
	/* The rectangle edges of the region are specified as number of pixels
	 * from the input video's top and left edges (i.e. row/column 0). */
	uint32_t top;
	uint32_t bottom;
	uint32_t left;
	uint32_t right;

	/* Priority is specified as a float value between -1 and 1.
	 * These are converted to encoder-specific values by the encoder.
	 * Values above 0 tell the encoder to increase quality for that region,
	 * values below tell it to worsen it.
	 * Not all encoders support negative values and they may be ignored. */
	float priority;
};

struct gs_texture;

/** Encoder input texture */
struct encoder_texture {
	/** Shared texture handle, only set on Windows */
	uint32_t handle;
	/** Textures, length determined by format */
	struct gs_texture *tex[4];
	/**
	 * Core-issued token for asynchronous GPU input ownership. An encoder that
	 * opts into async_texture_release returns this token with
	 * obs_encoder_release_gpu_texture() only after the device no longer reads
	 * the input texture.
	 */
	uint64_t lease_id;
	/**
	 * Borrowed native D3D11 interfaces for the same opened resource used by
	 * libobs's GPU dispatcher. They are valid for the lifetime of this input
	 * lease. A plugin retaining either interface beyond the callback must
	 * AddRef it and Release that reference after its registration is removed.
	 * These are NULL outside the Windows D3D11 GPU-texture path.
	 */
	void *d3d11_texture;
	void *d3d11_keyed_mutex;
};

/**
 * Encoder interface
 *
 * Encoders have a limited usage with OBS.  You are not generally supposed to
 * implement every encoder out there.  Generally, these are limited or specific
 * encoders for h264/aac for streaming and recording.  It doesn't have to be
 * *just* h264 or aac of course, but generally those are the expected encoders.
 *
 * That being said, other encoders will be kept in mind for future use.
 */
struct obs_encoder_info {
	/* ----------------------------------------------------------------- */
	/* Required implementation*/

	/** Specifies the named identifier of this encoder */
	const char *id;

	/** Specifies the encoder type (video or audio) */
	enum obs_encoder_type type;

	/** Specifies the codec */
	const char *codec;

	/**
	 * Gets the full translated name of this encoder
	 *
	 * @param  type_data  The type_data variable of this structure
	 * @return            Translated name of the encoder
	 */
	const char *(*get_name)(void *type_data);

	/**
	 * Creates the encoder with the specified settings
	 *
	 * @param  settings  Settings for the encoder
	 * @param  encoder   OBS encoder context
	 * @return           Data associated with this encoder context, or
	 *                   NULL if initialization failed.
	 */
	void *(*create)(obs_data_t *settings, obs_encoder_t *encoder);

	/**
	 * Destroys the encoder data
	 *
	 * @param  data  Data associated with this encoder context
	 */
	void (*destroy)(void *data);

	/**
	 * Encodes frame(s), and outputs encoded packets as they become
	 * available.
	 *
	 * @param       data             Data associated with this encoder
	 *                               context
	 * @param[in]   frame            Raw audio/video data to encode
	 * @param[out]  packet           Encoder packet output, if any
	 * @param[out]  received_packet  Set to true if a packet was received,
	 *                               false otherwise
	 * @return                       true if successful, false otherwise.
	 */
	bool (*encode)(void *data, struct encoder_frame *frame, struct encoder_packet *packet, bool *received_packet);

	/** Audio encoder only:  Returns the frame size for this encoder */
	size_t (*get_frame_size)(void *data);

	/* ----------------------------------------------------------------- */
	/* Optional implementation */

	/**
	 * Gets the default settings for this encoder
	 *
	 * @param[out]  settings  Data to assign default settings to
	 */
	void (*get_defaults)(obs_data_t *settings);

	/**
	 * Gets the property information of this encoder
	 *
	 * @return         The properties data
	 */
	obs_properties_t *(*get_properties)(void *data);

	/**
	 * Updates the settings for this encoder (usually used for things like
	 * changing bitrate while active)
	 *
	 * @param  data      Data associated with this encoder context
	 * @param  settings  New settings for this encoder
	 * @return           true if successful, false otherwise
	 */
	bool (*update)(void *data, obs_data_t *settings);

	/**
	 * Returns extra data associated with this encoder (usually header)
	 *
	 * @param  data             Data associated with this encoder context
	 * @param[out]  extra_data  Pointer to receive the extra data
	 * @param[out]  size        Pointer to receive the size of the extra
	 *                          data
	 * @return                  true if extra data available, false
	 *                          otherwise
	 */
	bool (*get_extra_data)(void *data, uint8_t **extra_data, size_t *size);

	/**
	 * Gets the SEI data, if any
	 *
	 * @param       data      Data associated with this encoder context
	 * @param[out]  sei_data  Pointer to receive the SEI data
	 * @param[out]  size      Pointer to receive the SEI data size
	 * @return                true if SEI data available, false otherwise
	 */
	bool (*get_sei_data)(void *data, uint8_t **sei_data, size_t *size);

	/**
	 * Returns desired audio format and sample information
	 *
	 * @param          data  Data associated with this encoder context
	 * @param[in/out]  info  Audio format information
	 */
	void (*get_audio_info)(void *data, struct audio_convert_info *info);

	/**
	 * Returns desired video format information
	 *
	 * @param          data  Data associated with this encoder context
	 * @param[in/out]  info  Video format information
	 */
	void (*get_video_info)(void *data, struct video_scale_info *info);

	void *type_data;
	void (*free_type_data)(void *type_data);

	uint32_t caps;

	/**
	 * Gets the default settings for this encoder
	 *
	 * If get_defaults is also defined both will be called, and the first
	 * call will be to get_defaults, then to get_defaults2.
	 *
	 * @param[out]  settings  Data to assign default settings to
	 * @param[in]   typedata  Type Data
	 */
	void (*get_defaults2)(obs_data_t *settings, void *type_data);

	/**
	 * Gets the property information of this encoder
	 *
	 * @param[in]   data      Pointer from create (or null)
	 * @param[in]   typedata  Type Data
	 * @return                The properties data
	 */
	obs_properties_t *(*get_properties2)(void *data, void *type_data);

	/**
	 * Encodes a shared texture. texture_returned is set only after the
	 * encoder has completed the input-texture handoff and the producer may
	 * safely acquire the next key. It is independent of encode success:
	 * encoding may fail after the texture has been returned.
	 */
	bool (*encode_texture)(void *data, uint32_t handle, int64_t pts, uint64_t lock_key, uint64_t *next_key,
			       struct encoder_packet *packet, bool *received_packet, bool *texture_returned);

	/* Legacy shared-texture callback with the same ownership contract. */
	bool (*encode_texture2)(void *data, struct encoder_texture *texture, int64_t pts, uint64_t lock_key,
				uint64_t *next_key, struct encoder_packet *packet, bool *received_packet,
				bool *texture_returned);

	/** Audio encoder only: Returns padding, in samples, that must be skipped at the start of the stream. */
	uint32_t (*get_priming_samples)(void *data);

	/**
	 * Flushes delayed output after the input stream has been disconnected.
	 * The core calls this repeatedly until received_packet is false. Any
	 * returned packet is delivered through the encoder's normal callbacks.
	 *
	 * @param       data             Data associated with this encoder context
	 * @param[out]  packet           Delayed encoder packet output, if any
	 * @param[out]  received_packet  Set to true when a packet was received,
	 *                               false when the encoder is fully drained
	 * @return                       true on success, false on failure.
	 */
	bool (*flush)(void *data, struct encoder_packet *packet, bool *received_packet);

	/**
	 * Called after this encoder has stopped receiving shared-texture callbacks,
	 * before libobs can destroy the producer texture pool. Release any external
	 * API registrations that still reference those textures.
	 */
	bool (*stop_texture_encode)(void *data);

	/**
	 * Extended shared-texture callback. frame_submitted is true only when
	 * the current input was accepted into the encoder's bounded input queue.
	 * A successful callback may return texture ownership without submitting
	 * a frame when temporary backpressure prevents accepting more input.
	 * This extension is appended to preserve existing encoder-info layouts.
	 */
	bool (*encode_texture3)(void *data, struct encoder_texture *texture, int64_t pts, uint64_t lock_key,
				uint64_t *next_key, struct encoder_packet *packet, bool *received_packet,
				bool *texture_returned, bool *frame_submitted);

	/**
	 * The encoder consumes only encoder_texture.handle and does not require
	 * encoder_texture.tex[] wrappers. This permits the core to create and
	 * retain native shared D3D11 lane textures without allocating GS wrappers
	 * on the output-start thread. Appended for encoder-info ABI compatibility.
	 */
	bool texture_handle_only;

	/**
	 * The encoder may retain a shared GPU input texture after encode_texture3
	 * returns. It must complete or retire every accepted lease through
	 * obs_encoder_release_gpu_texture() before the backend is destroyed.
	 * Appended to preserve older encoder-info layouts.
	 */
	bool async_texture_release;

	/**
	 * Called after a GPU lane stops accepting input and drains its queued
	 * callbacks, but before libobs joins the lane worker. Encoders retaining
	 * input textures can submit EOS and wait for completion here so the lane
	 * leases are returned before the worker is joined.
	 */
	bool (*drain_texture_encode)(void *data);

};

EXPORT void obs_register_encoder_s(const struct obs_encoder_info *info, size_t size);

/**
 * Register an encoder definition to the current obs context.  This should be
 * used in obs_module_load.
 *
 * @param  info  Pointer to the source definition structure.
 */
#define obs_register_encoder(info) obs_register_encoder_s(info, sizeof(struct obs_encoder_info))

#ifdef __cplusplus
}
#endif
