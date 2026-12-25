#pragma once

#include "cuda-helpers.h"
#include "nvenc-helpers.h"
#include "nvenc-iterative-selection.h"

#include <util/deque.h>
#include <util/threading.h>
#include <util/dstr.h>
#include <opts-parser.h>

#ifdef _WIN32
#define INITGUID
#include <dxgi.h>
#include <d3d11.h>
#include <d3d11_1.h>
#else
#include <glad/glad.h>
#endif

#define do_log(level, format, ...) \
	blog(level, "[obs-nvenc: '%s'] " format, obs_encoder_get_name(enc->encoder), ##__VA_ARGS__)

#define error(format, ...) do_log(LOG_ERROR, format, ##__VA_ARGS__)
#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)
#define debug(format, ...) do_log(LOG_DEBUG, format, ##__VA_ARGS__)

#define error_hr(msg) error("%s: %s: 0x%08lX", __FUNCTION__, msg, (uint32_t)hr)

#define NV_FAIL(format, ...) nv_fail(enc->encoder, format, ##__VA_ARGS__)
#define NV_FAILED(x) nv_failed(enc->encoder, x, __FUNCTION__, #x)

/* ------------------------------------------------------------------------- */
/* Main Implementation Structure                                             */

enum nvenc_aq_mode {
	NVENC_AQ_DISABLED,
	NVENC_AQ_SPATIAL,
	NVENC_AQ_TEMPORAL,
};

struct nvenc_properties {
	double bitrate_mibs;
	double max_bitrate_mibs;
	int64_t keyint_sec;
	int64_t cqp;
	int64_t device;
	int64_t bf;
	int64_t frame_interval_p_override;
	int64_t bframe_ref_mode;
	int64_t split_encode;
	int64_t target_quality;
	int64_t lookahead_depth;
	int64_t lookahead_level;
	int64_t aq_mode;
	int64_t aq_strength;
	int64_t iterative_max_iterations;
	double iterative_target_psnr;

	const char *rate_control;
	const char *preset;
	const char *profile;
	const char *tune;
	const char *multipass;
	const char *opts_str;

	bool lookahead;
	bool temporal_filter;
	bool disable_scenecut;
	bool repeat_headers;
	bool force_cuda_tex;
	bool iterative_encoding;

	struct obs_options opts;
	obs_data_t *data;
};

struct nvenc_packet {
	uint8_t *data;
	size_t size;
	int64_t pts;
	int64_t dts;
	bool keyframe;
	int priority;
};

struct nvenc_iterative_frame {
	size_t input_surface_idx;
	uint32_t frame_idx;
	int64_t pts;
	uint64_t duration;
	uint8_t *source_luma;
	uint32_t source_luma_pitch;
	uint32_t candidate_submitted;
	uint32_t candidate_completed;
	uint32_t candidate_processing;
	uint32_t candidate_state_idx[NVENC_ITERATIVE_MAX_CANDIDATES];
	size_t candidate_recon_index[NVENC_ITERATIVE_MAX_CANDIDATES];
	int32_t candidate_qp_delta[NVENC_ITERATIVE_MAX_CANDIDATES];
	struct nvenc_iterative_measurement measurements[NVENC_ITERATIVE_MAX_CANDIDATES];
	struct nvenc_iterative_measurement best_measurement;
	struct nvenc_packet best_packet;
	bool seed;
	bool frame_idx_assigned;
	bool encode_submitted;
	bool state_restored;
	bool deferred;
	bool needs_overlay;
	bool overlay_pending;
};

struct nvenc_iterative_work {
	uint32_t frame_idx;
	uint32_t candidate_index;
	size_t recon_index;
	uint8_t *source_luma;
	uint32_t source_luma_pitch;
	int32_t qp_delta;
	uint32_t state_buffer_idx;
	struct nvenc_packet output;
	bool skipped_output;
	bool success;
	double psnr;
};

struct nvenc_external_lease {
	size_t index;
	uint64_t lease_id;
	uint64_t next_key;
	bool copy_path;
};

/* Bounded per-frame telemetry. Wall times are ns; cycle counts are CPU cycles. */
#define NVENC_SLOW_FRAME_SAMPLE_COUNT 8
/* Includes the active head request and at most three waiting requests. */
#define NVENC_SUBMIT_QUEUE_MAX 4
struct nvenc_frame_telemetry {
	bool valid;
	int64_t pts, output_pts;
	size_t output_slot, input_surface_index, external_texture_index, submit_queue_depth;
	int32_t encoder_in_flight, nvenc_status;
	uint32_t input_route, picture_type; /* 1/2=D3D11; 3/4=OpenGL staging; 5/6=CPU staging. */
	uint64_t callback_start_ns, queued_ns, callback_to_queue_ns, texture_slot_wait_ns;
	uint64_t submit_queue_admission_wait_ns;
	uint64_t queue_wait_ns, worker_wall_ns, worker_cpu_cycles, input_slot_wait_ns;
	uint64_t staging_copy_ns, staging_sync_ns, d3d11_copy_ns, source_copy_call_ns, surface_wait_ns, input_map_ns;
	uint64_t external_input_map_ns, texture_lookup_ns, keyed_mutex_wait_ns, external_registration_ns;
	uint64_t encode_pre_api_ns, encode_pre_api_cycles, encode_api_ns, encode_api_cycles;
	uint64_t encode_post_api_ns, output_mutex_wait_ns, submitted_ns;
	uint64_t submit_to_event_wait_start_ns, completion_event_wait_ns, completion_event_wait_cpu_ns;
	uint64_t submit_to_completion_ns;
	bool completion_event_wait_cpu_valid;
	uint64_t bitstream_lock_ns, bitstream_lock_cpu_ns, bitstream_copy_ns, bitstream_unlock_ns, input_release_ns;
	bool bitstream_lock_cpu_valid;
	uint64_t d3d11_input_unmap_ns, keyed_mutex_release_ns, gpu_texture_lease_release_ns;
	uint64_t output_processing_ns, completed_ns, end_to_end_ns, bytes;
};

struct nvenc_input_request {
	size_t input_surface_index; /* SIZE_MAX while a deferred D3D11 frame awaits a registered surface. */
	size_t staging_surface_index; /* SIZE_MAX when input comes from a shared texture. */
	size_t pending_texture_index; /* D3D11-only retained input; SIZE_MAX when not deferred. */
	size_t external_texture_index; /* Registered shared D3D11 input; SIZE_MAX otherwise. */
	int64_t pts;
	int32_t timebase_num;
	int32_t timebase_den;
	uint64_t queued_ns;
	uint64_t worker_start_ns;
	bool queue_idle_when_enqueued;
	struct nvenc_frame_telemetry telemetry;
};

struct nvenc_staging_surface {
	uint8_t *host_buffer;
	size_t host_buffer_size;
	CUarray device_array; /* Device-local retained source for deferred OpenGL input. */
	size_t plane_offset[3];
	size_t plane_pitch[3];
	size_t plane_row_bytes[3];
	size_t plane_rows[3];
	uint32_t plane_count;
	CUstream stream;
	bool host_registered;
	bool busy; /* Protected by output_mutex. */
};

#define NVENC_LATENCY_HISTOGRAM_BUCKETS 15

struct nvenc_pipeline_stats {
	struct nvenc_frame_telemetry slow_frames[NVENC_SLOW_FRAME_SAMPLE_COUNT];
	uint32_t slow_frame_count;
	uint64_t direct_input_requests, copy_fallback_requests, direct_registration_fallbacks;
	uint64_t opengl_staged_immediate_requests, opengl_staged_deferred_requests;
	uint64_t cpu_staged_immediate_requests, cpu_staged_deferred_requests;
	uint64_t external_input_map_failures, input_release_failures;
	uint64_t bitstream_lock_failures, bitstream_unlock_failures;
	uint64_t submit_queue_depth_peak;
	uint64_t submit_queue_admission_waits;
	uint64_t submit_queue_admission_wait_ns_total;
	uint64_t submit_queue_admission_wait_ns_max;
	uint64_t buffers_queued_peak;
	uint64_t queue_dispatch_ns_total;
	uint64_t queue_dispatch_ns_max;
	uint64_t queue_dispatch_samples;
	uint64_t queue_wait_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t worker_to_submit_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t encode_base_pre_api_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t encode_picture_call_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t external_input_map_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t external_texture_lookup_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t keyed_mutex_wait_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t external_registration_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t submit_to_completion_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t submit_to_event_wait_start_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t completion_event_wait_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t output_processing_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t input_slot_wait_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t staging_copy_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t staging_sync_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t d3d11_copy_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t source_copy_call_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t surface_wait_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t input_map_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t bitstream_lock_call_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t d3d11_input_unmap_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t keyed_mutex_release_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t gpu_texture_lease_release_histogram[NVENC_LATENCY_HISTOGRAM_BUCKETS];
	uint64_t input_slot_wait_histogram_samples;
	uint64_t staging_copy_histogram_samples;
	uint64_t staging_sync_histogram_samples;
	uint64_t d3d11_copy_histogram_samples;
	uint64_t source_copy_call_histogram_samples;
	uint64_t surface_wait_histogram_samples;
	uint64_t input_map_histogram_samples;
	uint64_t bitstream_lock_histogram_samples;
	uint64_t d3d11_input_unmap_histogram_samples;
	uint64_t keyed_mutex_release_histogram_samples;
	uint64_t gpu_texture_lease_release_histogram_samples;
	uint64_t queue_wait_idle_ns_total;
	uint64_t queue_wait_idle_ns_max;
	uint64_t queue_wait_idle_samples;
	uint64_t queue_wait_busy_ns_total;
	uint64_t queue_wait_busy_ns_max;
	uint64_t queue_wait_busy_samples;
	uint64_t submit_capacity_wait_ns_total;
	uint64_t submit_capacity_wait_ns_max;
	uint64_t submit_capacity_wait_samples;
	uint64_t input_surface_wait_ns_total;
	uint64_t input_surface_wait_ns_max;
	uint64_t input_surface_wait_samples;
	uint64_t iterative_progress_ns_total;
	uint64_t iterative_progress_ns_max;
	uint64_t iterative_progress_samples;
	uint64_t external_input_map_call_ns_total;
	uint64_t external_input_map_call_ns_max;
	uint64_t external_input_map_call_samples;
	uint64_t external_texture_lookup_ns_total;
	uint64_t external_texture_lookup_ns_max;
	uint64_t external_texture_lookup_ns_samples;
	uint64_t keyed_mutex_wait_ns_total;
	uint64_t keyed_mutex_wait_ns_max;
	uint64_t keyed_mutex_wait_ns_samples;
	uint64_t external_registration_ns_total;
	uint64_t external_registration_ns_max;
	uint64_t external_registration_ns_samples;
	uint64_t worker_to_submit_ns_total;
	uint64_t worker_to_submit_ns_max;
	uint64_t worker_to_submit_samples;
	uint64_t worker_to_submit_cycles_at_max_wall;
	int64_t worker_to_submit_pts_at_max;
	size_t worker_to_submit_external_texture_at_max;
	size_t worker_to_submit_output_slot_at_max;
	size_t worker_to_submit_queue_depth_at_max;
	int worker_to_submit_buffers_queued_at_max;
	uint64_t encode_base_pre_api_ns_total;
	uint64_t encode_base_pre_api_ns_max;
	uint64_t encode_base_pre_api_ns_samples;
	uint64_t encode_base_pre_api_cycles_total;
	uint64_t encode_base_pre_api_cycles_max;
	uint64_t encode_base_pre_api_cycles_samples;
	uint64_t encode_base_pre_api_cycles_at_max_wall;
	uint64_t encode_base_post_api_ns_total;
	uint64_t encode_base_post_api_ns_max;
	uint64_t encode_base_post_api_ns_samples;
	uint64_t encode_base_output_mutex_wait_ns_total;
	uint64_t encode_base_output_mutex_wait_ns_max;
	uint64_t encode_base_output_mutex_wait_ns_samples;
	uint64_t submission_worker_cycles_total;
	uint64_t submission_worker_cycles_max;
	uint64_t submission_worker_cycles_samples;
	uint64_t surface_wait_call_ns_total;
	uint64_t surface_wait_call_ns_max;
	uint64_t surface_wait_call_samples;
	uint64_t input_map_call_ns_total;
	uint64_t input_map_call_ns_max;
	uint64_t input_map_call_samples;
	uint64_t d3d11_copy_call_ns_total;
	uint64_t d3d11_copy_call_ns_max;
	uint64_t d3d11_copy_call_samples;
	uint64_t queue_to_submit_ns_total;
	uint64_t queue_to_submit_ns_max;
	uint64_t queue_to_submit_samples;
	uint64_t encode_picture_call_ns_total;
	uint64_t encode_picture_call_ns_max;
	uint64_t encode_picture_call_samples;
	uint64_t submit_to_completion_ns_total;
	uint64_t submit_to_completion_ns_max;
	uint64_t submit_to_completion_samples;
	uint64_t submit_to_event_wait_start_ns_total;
	uint64_t submit_to_event_wait_start_ns_max;
	uint64_t submit_to_event_wait_start_ns_samples;
	uint64_t completion_event_wait_ns_total;
	uint64_t completion_event_wait_ns_max;
	uint64_t completion_event_wait_ns_samples;
	uint64_t completion_event_wait_cpu_ns_total;
	uint64_t completion_event_wait_cpu_ns_max;
	uint64_t completion_event_wait_cpu_ns_samples;
	uint64_t bitstream_lock_call_ns_total;
	uint64_t bitstream_lock_call_ns_max;
	uint64_t bitstream_lock_call_samples;
	uint64_t bitstream_lock_cpu_ns_total;
	uint64_t bitstream_lock_cpu_ns_max;
	uint64_t bitstream_lock_cpu_ns_samples;
	uint64_t output_processing_ns_total;
	uint64_t output_processing_ns_max;
	uint64_t output_processing_samples;
	uint64_t input_callbacks;
	uint64_t texture_callback_failures;
	uint64_t input_slots_unavailable;
	uint64_t deferred_frames_queued;
	uint64_t deferred_frames_promoted;
	uint64_t deferred_frame_queue_exhausted;
	uint64_t keyed_mutex_timeouts;
	uint64_t keyed_mutex_failures;
	uint64_t requests_queued;
	uint64_t submission_requests_started;
	uint64_t submission_requests_abandoned;
	uint64_t encode_picture_attempts;
	uint64_t submissions_accepted;
	uint64_t submissions_need_more_input;
	uint64_t submissions_busy;
	uint64_t submission_errors;
	uint64_t input_pipeline_errors;
	uint64_t completion_event_waits;
	uint64_t completion_events_signalled;
	uint64_t completion_timeouts;
	uint64_t completion_errors;
	uint64_t bitstream_locks;
	uint64_t empty_outputs;
	uint64_t packets_produced;
	uint64_t bytes_produced;
	uint64_t packets_delivered;
	uint64_t bytes_delivered;
	uint64_t retention_wait_ns_total;
	uint64_t retention_wait_ns_max;
	uint64_t retention_wait_samples;
	uint64_t retention_wait_timeouts;
	uint64_t retention_drain_timeouts;
};

struct nvenc_data {
	obs_encoder_t *encoder;
	enum codec_type codec;
	GUID codec_guid;

	void *session;
	NV_ENC_INITIALIZE_PARAMS params;
	NV_ENC_CONFIG config;
	uint32_t buf_count;
	uint32_t input_surface_count;
	int buffers_queued;
	bool submit_thread_started;
	bool submit_thread_exited; /* Protected by output_mutex. */
	bool submit_stop;
	bool submit_processing;
	bool submit_eos_requested;
	pthread_t submit_thread;
	DARRAY(struct nvenc_input_request) submit_queue;
	size_t next_bitstream;
	size_t cur_bitstream;
	bool encode_started;
	bool first_packet;
	bool can_change_bitrate;
	bool non_texture;
	bool uhq_tuning;
	bool iterative_enabled;
	bool iterative_reconfigure_pending;
	bool iterative_flushing;
	bool iterative_work_sync_initialized;
	bool iterative_work_thread_started;
	bool iterative_work_thread_exited; /* Protected by iterative_work_mutex. */
	bool iterative_work_stop;
	bool iterative_encode_requested;
	bool iterative_encode_in_progress;
	bool iterative_encode_complete;
	NV_ENC_PIC_PARAMS *iterative_encode_params;
	NVENCSTATUS iterative_encode_status;
	uint32_t iterative_work_inflight;
	uint8_t *iterative_recon_readback;
	size_t iterative_recon_readback_size;
	pthread_mutex_t iterative_work_mutex;
	pthread_cond_t iterative_work_cond;
	pthread_t iterative_work_thread;
	DARRAY(struct nvenc_iterative_work *) iterative_work_queue;
	DARRAY(struct nvenc_iterative_work *) iterative_result_queue;
	uint32_t iterative_frame_idx;
	uint32_t iterative_max_iterations;
	bool eos_sent;
	bool async_enabled;
	bool async_event_failed;
	bool output_sync_initialized;
	bool output_thread_started;
	bool output_thread_exited; /* Protected by output_mutex. */
	bool output_stop;
	bool output_failed;
	bool retention_failed; /* Protected by output_mutex; closes the lane to new source frames. */
	uint64_t retention_stall_started_ns; /* Protected by output_mutex; one continuous pressure episode. */
	uint64_t retention_drain_started_ns; /* Protected by output_mutex; drains already accepted lane frames. */
	bool retention_drain_closed; /* Protected by output_mutex; stop repeating a failed drain wait. */
	bool output_processing;
	uint32_t output_pending;
	pthread_mutex_t output_mutex;
	/* Dedicated worker conditions: only the matching worker waits on each. */
	pthread_cond_t submit_cond;
	pthread_cond_t completion_cond;
	/*
	 * Shared packet/state condition for packet consumers and lifecycle/drain waiters.
	 * Never use pthread_cond_signal here: multiple unrelated waiter classes share it.
	 */
	pthread_cond_t output_cond;
	struct nvenc_pipeline_stats pipeline_stats; /* Protected by output_mutex. */
	pthread_t output_thread;
#ifdef _WIN32
	HANDLE output_stop_event;
	/* Diagnostic override: use the private NVENC copy path instead of direct shared input. */
	bool force_copy_shared_input;
#endif
	int64_t packet_timebase_num;

	/* Frames retained until their selected NVENC state has been restored. */
	DARRAY(struct nvenc_iterative_frame *) iterative_frames;
	bool iterative_state_slots[NVENC_ITERATIVE_MAX_CANDIDATES];
	bool iterative_ring_in_use[NVENC_ITERATIVE_MAX_RING_SLOTS]; /* true while NVENC owns the slot */
	uint32_t iterative_state_buffer_count;
	int8_t *iterative_candidate_map;
	size_t iterative_candidate_map_size;
	uint32_t iterative_ready_outputs;
	uint32_t iterative_deferred_count;
	uint32_t iterative_lookahead_ready_count;
	int64_t iterative_last_dts;
	bool iterative_has_last_dts;
	bool iterative_lookahead_started;
	bool iterative_lookahead_eos_sent;
	bool iterative_external_lookahead;

	DARRAY(struct handle_tex) input_textures;
	DARRAY(struct nv_bitstream) bitstreams;
	DARRAY(struct nvenc_packet) packets;
	struct nvenc_packet current_packet;
	bool current_packet_valid;
	DARRAY(struct nv_cuda_surface) surfaces;
	DARRAY(struct nv_cuda_recon_surface) recon_surfaces;
	DARRAY(struct nvenc_staging_surface) staging_surfaces;
	uint32_t staging_surface_count;
	bool iterative_progress_requested;
	bool texture_cleanup_failed;
	/* Detached retry worker owns backend context until texture cleanup completes. */
	bool texture_cleanup_retry_started; /* Protected by output_mutex. */
	NV_ENC_BUFFER_FORMAT surface_format;
	struct deque dts_list;


#ifdef _WIN32
	DARRAY(struct nv_texture) textures;
	DARRAY(struct nv_pending_texture) pending_textures;
	uint32_t pending_texture_count;
	ID3D11Device *device;
	ID3D11DeviceContext *context;
#endif

	uint32_t cx;
	uint32_t cy;
	enum video_format in_format;

	uint8_t *header;
	size_t header_size;

	uint8_t *sei;
	size_t sei_size;

	int8_t *roi_map;
	size_t roi_map_size;
	uint32_t roi_increment;

#ifdef NVENC_13_0_OR_LATER
	CONTENT_LIGHT_LEVEL *cll;
	MASTERING_DISPLAY_INFO *mdi;
#endif

	struct nvenc_properties props;

	CUcontext cu_ctx;
};

/* ------------------------------------------------------------------------- */
/* Resource data structures                                                  */

/* Input texture handles */
struct handle_tex {
#ifdef _WIN32
	uint32_t handle;
	ID3D11Texture2D *tex;
	IDXGIKeyedMutex *km;
	NV_ENC_REGISTERED_PTR res;
	NV_ENC_INPUT_PTR mapped_res;
	uint64_t lease_id;
	uint64_t pending_lease_id; /* Copy-path source lease not returned after a keyed-mutex failure. */
	uint64_t pending_lease_next_key;
	uint64_t next_key;
	uint32_t diagnostic_callbacks;
	bool registration_diagnostic_logged;
	bool keyed_mutex_acquired;
	bool busy;
#else
	GLuint tex_id;
	/* CUDA mappings */
	CUgraphicsResource res_y;
	CUgraphicsResource res_uv;
#endif
};

/* Bitstream buffer */
struct nv_bitstream {
	void *ptr;
	size_t input_surface_index;
	size_t external_texture_index; /* SIZE_MAX unless an OBS shared D3D11 texture is retained. */
	uint64_t submitted_ns;
	struct nvenc_frame_telemetry telemetry;
#ifdef _WIN32
	HANDLE completion_event;
	bool event_registered;
#endif
};

/** Mapped resources **/
/* CUDA Arrays */
struct nv_cuda_surface {
	CUarray tex;
	CUstream stream; /* OpenGL interop stream; CPU staging uses its own stream. */
	NV_ENC_REGISTERED_PTR res;
	NV_ENC_INPUT_PTR mapped_res;
	bool iterative_busy;
	bool busy;
};

struct nv_cuda_recon_surface {
	CUdeviceptr ptr;
	size_t pitch;
	NV_ENC_REGISTERED_PTR res;
	NV_ENC_INPUT_PTR mapped_res;
	bool readback_pending;
};

#ifdef _WIN32
/* DX11 textures */
struct nv_texture {
	void *res;
	ID3D11Texture2D *tex;
	void *mapped_res;
	bool busy;
};

/* A copied frame held here no longer depends on OBS's shared-texture lifetime. */
struct nv_pending_texture {
	ID3D11Texture2D *tex;
	bool busy; /* Protected by output_mutex. */
};
#endif

/* ------------------------------------------------------------------------- */
/* Shared functions                                                          */

void nvenc_stat_increment(struct nvenc_data *enc, uint64_t *counter);
void nvenc_record_latency_histogram(uint64_t *histogram, uint64_t elapsed_ns);

bool nvenc_encode_base(struct nvenc_data *enc, struct nv_bitstream *bs, void *pic, int64_t pts,
		       struct nvenc_iterative_frame *iterative_seed, size_t input_surface_index,
		       struct encoder_packet *packet, bool *received_packet, bool *submitted, bool take_packet,
		       struct nvenc_frame_telemetry *telemetry);
bool nvenc_acquire_input_slot(struct nvenc_data *enc, size_t *input_surface_index);
bool nvenc_wait_acquire_input_slot(struct nvenc_data *enc, size_t *input_surface_index);
void nvenc_release_input_slot(struct nvenc_data *enc, size_t input_surface_index);
#ifdef _WIN32
bool nvenc_acquire_pending_texture_slot(struct nvenc_data *enc, size_t *pending_texture_index);
void nvenc_release_pending_texture_slot(struct nvenc_data *enc, size_t pending_texture_index);
bool nvenc_wait_acquire_texture_slot(struct nvenc_data *enc, size_t *input_surface_index,
				     size_t *pending_texture_index, bool *retention_failed);
bool nvenc_queue_input_deferred(struct nvenc_data *enc, size_t pending_texture_index, int64_t pts,
				const struct nvenc_frame_telemetry *telemetry, struct encoder_packet *packet,
				bool *received_packet);
bool nvenc_queue_input_external(struct nvenc_data *enc, size_t external_texture_index, int64_t pts,
				const struct nvenc_frame_telemetry *telemetry, struct encoder_packet *packet,
				bool *received_packet);
bool d3d11_register_external_input(struct nvenc_data *enc, size_t external_texture_index);
bool d3d11_map_external_input(struct nvenc_data *enc, size_t external_texture_index);
bool d3d11_complete_external_input(struct nvenc_data *enc, size_t external_texture_index,
				   struct nvenc_frame_telemetry *telemetry);
void d3d11_retire_external_inputs(struct nvenc_data *enc);
bool d3d11_cancel_external_input(struct nvenc_data *enc, size_t external_texture_index, bool reusable,
				 struct nvenc_frame_telemetry *telemetry);
#endif
bool nvenc_acquire_staging_slot(struct nvenc_data *enc, size_t *staging_surface_index);
void nvenc_release_staging_slot(struct nvenc_data *enc, size_t staging_surface_index);
bool nvenc_queue_input(struct nvenc_data *enc, size_t input_surface_index, int64_t pts,
		       uint64_t d3d11_copy_call_ns, const struct nvenc_frame_telemetry *telemetry,
		       struct encoder_packet *packet, bool *received_packet);
bool nvenc_queue_input_staged(struct nvenc_data *enc, size_t input_surface_index, size_t staging_surface_index,
			      int64_t pts, const struct nvenc_frame_telemetry *telemetry, struct encoder_packet *packet,
			      bool *received_packet);
bool nvenc_queue_input_staged_deferred(struct nvenc_data *enc, size_t staging_surface_index, int64_t pts,
				       const struct nvenc_frame_telemetry *telemetry, struct encoder_packet *packet,
				       bool *received_packet);
void nvenc_poll_packet(struct nvenc_data *enc, struct encoder_packet *packet, bool *received_packet);
bool nvenc_encode_iterative(struct nvenc_data *enc, struct encoder_frame *frame, struct nv_cuda_surface *surface,
			     struct encoder_packet *packet, bool *received_packet);
bool cuda_copy_recon_luma(struct nvenc_data *enc, struct nv_cuda_recon_surface *surface, uint8_t *destination,
			  size_t destination_pitch);
bool cuda_wait_for_surface(struct nvenc_data *enc, size_t input_surface_index);

/* ------------------------------------------------------------------------- */
/* Backend-specific functions                                                */

#ifdef _WIN32
/** D3D11 **/
bool d3d11_init(struct nvenc_data *enc, obs_data_t *settings);
bool d3d11_free(struct nvenc_data *enc);
bool d3d11_release_input_textures(struct nvenc_data *enc);

bool d3d11_init_textures(struct nvenc_data *enc);
bool d3d11_free_textures(struct nvenc_data *enc);

bool d3d11_encode(void *data, struct encoder_texture *texture, int64_t pts, uint64_t lock_key, uint64_t *next_key,
		  struct encoder_packet *packet, bool *received_packet, bool *texture_returned, bool *frame_submitted);
#endif

/** CUDA **/
bool cuda_ctx_init(struct nvenc_data *enc, obs_data_t *settings, bool texture);
bool cuda_ctx_free(struct nvenc_data *enc);

bool cuda_init_surfaces(struct nvenc_data *enc);
bool cuda_free_surfaces(struct nvenc_data *enc);
bool cuda_init_recon_surfaces(struct nvenc_data *enc);
bool cuda_free_recon_surfaces(struct nvenc_data *enc);
bool cuda_map_recon_surface(struct nvenc_data *enc, struct nv_cuda_recon_surface *surface);
bool cuda_unmap_recon_surface(struct nvenc_data *enc, struct nv_cuda_recon_surface *surface);

bool cuda_stage_frame(struct nvenc_data *enc, const struct encoder_frame *frame, size_t staging_index);
bool cuda_copy_staged_frame(struct nvenc_data *enc, size_t input_surface_index, size_t staging_index);
bool cuda_wait_for_staging(struct nvenc_data *enc, size_t staging_index);
bool cuda_encode(void *data, struct encoder_frame *frame, struct encoder_packet *packet, bool *received_packet);

#ifndef _WIN32
/** CUDA OpenGL **/
bool cuda_opengl_free(struct nvenc_data *enc);
bool cuda_opengl_encode(void *data, struct encoder_texture *tex, int64_t pts, uint64_t lock_key, uint64_t *next_key,
			struct encoder_packet *packet, bool *received_packet, bool *texture_returned, bool *frame_submitted);
#endif

/* ------------------------------------------------------------------------- */
/* Properties crap                                                           */

void nvenc_properties_read(struct nvenc_properties *enc, obs_data_t *settings);

void h264_nvenc_defaults(obs_data_t *settings);
void hevc_nvenc_defaults(obs_data_t *settings);
void av1_nvenc_defaults(obs_data_t *settings);

obs_properties_t *h264_nvenc_properties(void *);
obs_properties_t *hevc_nvenc_properties(void *);
obs_properties_t *av1_nvenc_properties(void *);

/* Custom argument parsing */
bool apply_user_args(struct nvenc_data *enc);
bool get_user_arg_int(struct nvenc_data *enc, const char *name, int *val);
