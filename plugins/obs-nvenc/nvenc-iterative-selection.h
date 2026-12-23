#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <math.h>
#include <media-io/video-io.h>

#ifndef NVENC_ITERATIVE_MAX_CANDIDATES
#define NVENC_ITERATIVE_MAX_CANDIDATES 32
#endif

#ifndef NVENC_ITERATIVE_MAX_RING_SLOTS
#define NVENC_ITERATIVE_MAX_RING_SLOTS 64
#endif

/*
 * Pure candidate-quality policy shared by the NVENC implementation and the
 * hardware-independent logic checks in obs-nvenc-test.
 */

/*
 * Pinned host staging layout shared by the CUDA backend and hardware-free
 * layout tests. The staging pool is deliberately independent of the much
 * larger NVENC input-surface ring so pinned RAM stays bounded.
 */
struct nvenc_frame_staging_layout {
	size_t plane_offset[3];
	size_t plane_pitch[3];
	size_t plane_row_bytes[3];
	size_t plane_rows[3];
	size_t total_size;
	uint32_t plane_count;
};

static inline uint32_t nvenc_frame_staging_slot_count(size_t frame_bytes, uint32_t input_surface_count,
					  size_t pinned_memory_budget)
{
	if (!frame_bytes || !input_surface_count || !pinned_memory_budget)
		return 0;

	/* Keep the pool small for queue latency, but bound locked RAM by bytes
	 * rather than multiplying large 4K/8K source frames by a fixed count. */
	size_t slots = pinned_memory_budget / frame_bytes;
	if (!slots)
		slots = 1; /* One frame is the irreducible minimum. */
	if (slots > 3)
		slots = 3;
	if (slots > input_surface_count)
		slots = input_surface_count;
	return (uint32_t)slots;
}

static inline bool nvenc_frame_staging_layout_init(uint32_t width, uint32_t height, size_t bytes_per_sample,
					   bool yuv444, struct nvenc_frame_staging_layout *layout)
{
	if (!width || !height || !bytes_per_sample || !layout ||
	    (!yuv444 && ((width & 1U) || (height & 1U))))
		return false;
	if ((size_t)width > SIZE_MAX / bytes_per_sample)
		return false;

	const size_t row_bytes = (size_t)width * bytes_per_sample;
	if (row_bytes > SIZE_MAX - 63U)
		return false;
	const size_t pitch = (row_bytes + 63U) & ~(size_t)63U;
	const uint32_t plane_count = yuv444 ? 3U : 2U;
	struct nvenc_frame_staging_layout result = {0};
	result.plane_count = plane_count;

	for (uint32_t plane = 0; plane < plane_count; plane++) {
		const size_t rows = yuv444 || plane == 0 ? (size_t)height : (size_t)height / 2U;
		if (!rows || pitch > SIZE_MAX / rows)
			return false;

		if (result.total_size > SIZE_MAX - 63U)
			return false;
		const size_t offset = (result.total_size + 63U) & ~(size_t)63U;
		const size_t plane_size = pitch * rows;
		if (offset > SIZE_MAX - plane_size)
			return false;

		result.plane_offset[plane] = offset;
		result.plane_pitch[plane] = pitch;
		result.plane_row_bytes[plane] = row_bytes;
		result.plane_rows[plane] = rows;
		result.total_size = offset + plane_size;
	}

	*layout = result;
	return true;
}


/*
 * State-buffer ownership is session-wide, not per-frame. Candidate states
 * remain occupied until a selected state is restored for that source frame.
 */
static inline bool nvenc_iterative_slots_clear(const bool *slots, uint32_t slot_count, uint32_t max_slot_count)
{
	if (!slots || !slot_count || slot_count > max_slot_count)
		return false;

	for (uint32_t i = 0; i < slot_count; i++) {
		if (slots[i])
			return false;
	}

	return true;
}

static inline bool nvenc_iterative_state_slot_acquire(bool slots[NVENC_ITERATIVE_MAX_CANDIDATES],
						      uint32_t slot_count, uint32_t *slot_index)
{
	if (!slots || !slot_index || slot_count == 0 || slot_count > NVENC_ITERATIVE_MAX_CANDIDATES)
		return false;

	for (uint32_t index = 0; index < slot_count; index++) {
		if (slots[index])
			continue;

		slots[index] = true;
		*slot_index = index;
		return true;
	}

	return false;
}

static inline bool nvenc_iterative_state_slot_release(bool slots[NVENC_ITERATIVE_MAX_CANDIDATES],
						      uint32_t slot_count, uint32_t slot_index)
{
	if (!slots || slot_count == 0 || slot_count > NVENC_ITERATIVE_MAX_CANDIDATES ||
	    slot_index >= slot_count || !slots[slot_index])
		return false;

	slots[slot_index] = false;
	return true;
}


/* PTD and drain-state helpers shared with the hardware-independent tests. */
static inline bool nvenc_iterative_take_frame_index(uint32_t *next_frame_idx, uint32_t *frame_idx)
{
	if (!next_frame_idx || !frame_idx || *next_frame_idx == UINT32_MAX)
		return false;

	*frame_idx = *next_frame_idx;
	(*next_frame_idx)++;
	return true;
}

static inline bool nvenc_iterative_frame_idx_matches(uint32_t retained_frame_idx, uint32_t frame_idx_display)
{
	return retained_frame_idx == frame_idx_display;
}

static inline bool nvenc_iterative_is_av1_non_displayable(uint32_t frame_idx, uint32_t older_frame_idx,
						   bool older_frame_deferred)
{
	return older_frame_deferred && older_frame_idx < frame_idx;
}

static inline bool nvenc_iterative_reconfigure_safe(const bool *state_slots, uint32_t state_slot_count,
						     uint32_t pending_frames, uint32_t buffers_queued,
						     uint32_t ready_outputs, uint32_t deferred_frames,
						     uint32_t pending_display_outputs)
{
	if (!state_slots || state_slot_count == 0 || state_slot_count > NVENC_ITERATIVE_MAX_CANDIDATES ||
	    pending_frames || buffers_queued || ready_outputs || deferred_frames || pending_display_outputs)
		return false;

	for (uint32_t i = 0; i < state_slot_count; i++) {
		if (state_slots[i])
			return false;
	}

	return true;
}

static inline bool nvenc_iterative_mark_deferred_submission(bool needs_more_input, bool *frame_deferred,
						     uint32_t *deferred_count)
{
	if (!frame_deferred || !deferred_count || *frame_deferred)
		return false;
	if (!needs_more_input)
		return true;
	if (*deferred_count == UINT32_MAX)
		return false;

	*frame_deferred = true;
	(*deferred_count)++;
	return true;
}

static inline bool nvenc_iterative_resolve_deferred_submission(bool *frame_deferred, uint32_t *deferred_count)
{
	if (!frame_deferred || !deferred_count)
		return false;
	if (!*frame_deferred)
		return true;
	if (!*deferred_count)
		return false;

	*frame_deferred = false;
	(*deferred_count)--;
	return true;
}

static inline uint32_t nvenc_iterative_outputs_ready_after_encode(bool encode_succeeded)
{
	return encode_succeeded ? 1U : 0U;
}

static inline uint32_t nvenc_iterative_outputs_ready_after_restore(bool deferred_frame,
							   bool overlay_pending)
{
	return deferred_frame || overlay_pending ? 1U : 0U;
}

static inline uint32_t nvenc_iterative_ready_frames_after_lookahead_eos(uint32_t unsubmitted_frames)
{
	return unsubmitted_frames;
}

static inline bool nvenc_iterative_lookahead_eos_status_supported(int status, int success_status,
								int need_more_input_status)
{
	return status == success_status || status == need_more_input_status;
}

static inline bool nvenc_iterative_encode_eos_succeeded(int status, int success_status)
{
	return status == success_status;
}

/* The SDK permits multiple EOS notifications in one session. Bound retries so
 * a driver that never releases delayed output cannot spin OBS's stop path. */
static inline bool nvenc_iterative_eos_should_retry(int status, int need_more_input_status,
						    uint32_t attempts, uint32_t max_attempts)
{
	return status == need_more_input_status && attempts < max_attempts;
}

/* Iterative PTD may submit another deferred frame after state restoration.
 * That submission requires another EOS notification to drain its output. */
static inline bool nvenc_iterative_eos_should_submit(bool eos_sent, bool encode_started,
						     bool has_unsubmitted_frame)
{
	return !eos_sent && encode_started && !has_unsubmitted_frame;
}

/* EOS can release one deferred PTD output or one pending AV1 overlay. */
static inline uint32_t nvenc_iterative_outputs_ready_after_eos(uint32_t deferred_frames,
							       bool overlay_pending)
{
	return deferred_frames || overlay_pending ? 1U : 0U;
}

/* OBS treats received_packet == false as the end of its flush loop. */
static inline bool nvenc_iterative_flush_is_drained(uint32_t queued_buffers, uint32_t ready_outputs,
						    uint32_t deferred_frames, uint32_t lookahead_ready_frames,
						    size_t retained_frames, size_t pending_packets, const bool *state_slots,
						    uint32_t state_slot_count, const bool *ring_slots,
						    uint32_t ring_slot_count, bool overlay_pending)
{
	return !queued_buffers && !ready_outputs && !deferred_frames && !lookahead_ready_frames &&
	       !retained_frames && !pending_packets && !overlay_pending &&
	       nvenc_iterative_slots_clear(state_slots, state_slot_count, NVENC_ITERATIVE_MAX_CANDIDATES) &&
	       nvenc_iterative_slots_clear(ring_slots, ring_slot_count, NVENC_ITERATIVE_MAX_RING_SLOTS);
}

static inline bool nvenc_iterative_initial_decode_dts(int64_t pts, bool av1, uint32_t bframes,
						    uint64_t duration, int64_t *dts)
{
	if (!dts || !duration || duration > (uint64_t)INT64_MAX)
		return false;

	uint64_t offset = 0;
	if (!av1) {
		if (bframes && duration > (uint64_t)INT64_MAX / bframes)
			return false;
		offset = (uint64_t)bframes * duration;
	}
	if (offset > (uint64_t)INT64_MAX || pts < INT64_MIN + (int64_t)offset)
		return false;

	*dts = pts - (int64_t)offset;
	return true;
}

static inline bool nvenc_iterative_next_decode_dts(int64_t last_dts, uint64_t duration, int64_t *overlay_dts)
{
	if (!overlay_dts || !duration || duration > (uint64_t)INT64_MAX ||
	    last_dts > INT64_MAX - (int64_t)duration)
		return false;

	*overlay_dts = last_dts + (int64_t)duration;
	return true;
}

static inline int8_t nvenc_iterative_roi_qp_delta(bool av1, double priority)
{
	if (!isfinite(priority))
		return 0;

	const int qp_min = av1 ? -128 : -51;
	const int qp_max = av1 ? 127 : 51;
	double delta = -(double)(av1 ? 128 : 51) * priority;
	if (delta < qp_min)
		delta = qp_min;
	else if (delta > qp_max)
		delta = qp_max;
	return (int8_t)delta;
}

static inline bool nvenc_iterative_recon_index(bool av1, const size_t *candidate_recon_indices,
					       uint32_t candidate_count, uint32_t candidate_index,
					       size_t output_buffer_index, size_t *recon_index)
{
	if (!recon_index || !candidate_count || candidate_count > NVENC_ITERATIVE_MAX_CANDIDATES ||
	    candidate_index >= candidate_count)
		return false;

	/*
	 * With NVENC PTD, H.264 and HEVC reorder the reconstructed-frame buffers
	 * with their output bitstream buffers. AV1 does not reorder recon buffers:
	 * its reconstruction belongs to the candidate's registered output surface.
	 */
	if (av1) {
		if (!candidate_recon_indices)
			return false;
		*recon_index = candidate_recon_indices[candidate_index];
	} else {
		*recon_index = output_buffer_index;
	}
	return true;
}

/* Any enabled B-frame reference mode can make at least some B pictures references. */
static inline bool nvenc_iterative_bframe_mode_may_reference(uint32_t mode)
{
	return mode != 0;
}

static inline bool nvenc_iterative_settings_valid(int64_t iterations, int64_t maximum_iterations,
						    double target_psnr)
{
	return iterations >= 2 && maximum_iterations >= 2 && iterations <= maximum_iterations &&
	       isfinite(target_psnr) && target_psnr >= 25.0 && target_psnr <= 55.0;
}

struct nvenc_iterative_measurement {
	double luma_psnr;
	uint64_t bitstream_size;
	int32_t qp_delta;
	uint32_t state_buffer_idx;
	bool valid;
	bool attempted;
};

static inline bool nvenc_iterative_candidate_better(const struct nvenc_iterative_measurement *candidate,
						     const struct nvenc_iterative_measurement *current,
						     double target_psnr)
{
	/* A zero-byte output represents an intentional rate-control skip, not a
	 * selectable candidate: it cannot satisfy a quality target. */
	if (!candidate || !candidate->valid || !candidate->bitstream_size ||
	    !isfinite(candidate->luma_psnr) || !isfinite(target_psnr))
		return false;
	if (!current || !current->valid || !current->bitstream_size || !isfinite(current->luma_psnr))
		return true;

	const bool candidate_meets_target = candidate->luma_psnr >= target_psnr;
	const bool current_meets_target = current->luma_psnr >= target_psnr;
	if (candidate_meets_target != current_meets_target)
		return candidate_meets_target;

	if (candidate_meets_target) {
		if (candidate->bitstream_size != current->bitstream_size)
			return candidate->bitstream_size < current->bitstream_size;
		if (candidate->luma_psnr != current->luma_psnr)
			return candidate->luma_psnr > current->luma_psnr;
	} else {
		if (candidate->luma_psnr != current->luma_psnr)
			return candidate->luma_psnr > current->luma_psnr;
		if (candidate->bitstream_size != current->bitstream_size)
			return candidate->bitstream_size < current->bitstream_size;
	}

	/* Stable final tie-break: do not let completion order choose the state. */
	return candidate->state_buffer_idx < current->state_buffer_idx;
}

/*
 * Choose a new QP-map delta from actual measurements. The proposal is only a
 * search heuristic: the final winner is always selected from measured PSNR
 * and bitstream size, so no monotonic quality assumption enters selection.
 */
static inline bool nvenc_iterative_next_qp_delta(const struct nvenc_iterative_measurement *measurements,
						 size_t count, double target_psnr, int32_t qp_min,
						 int32_t qp_max, int32_t *next_delta)
{
	if (!next_delta || (!measurements && count) || qp_min > qp_max || !isfinite(target_psnr))
		return false;

	/* Codec QP-map ranges are at most 255 steps (AV1: -128..127). */
	const int64_t qp_span = (int64_t)qp_max - (int64_t)qp_min;
	if (qp_span > 255)
		return false;

	bool have_below = false;
	bool have_at_or_above = false;
	const struct nvenc_iterative_measurement *closest_below = NULL;
	const struct nvenc_iterative_measurement *closest_above = NULL;
	const struct nvenc_iterative_measurement *closest = NULL;
	double closest_error = HUGE_VAL;

	for (size_t i = 0; i < count; i++) {
		const struct nvenc_iterative_measurement *item = &measurements[i];
		if (!item->valid || !item->bitstream_size)
			continue;

		if (!isfinite(item->luma_psnr))
			continue;

		const double error = fabs(item->luma_psnr - target_psnr);
		if (error < closest_error ||
		    (error == closest_error && (!closest || item->bitstream_size < closest->bitstream_size))) {
			closest = item;
			closest_error = error;
		}

		if (item->luma_psnr < target_psnr) {
			have_below = true;
			if (!closest_below || item->luma_psnr > closest_below->luma_psnr ||
			    (item->luma_psnr == closest_below->luma_psnr &&
			     item->bitstream_size < closest_below->bitstream_size))
				closest_below = item;
		} else {
			have_at_or_above = true;
			if (!closest_above || item->luma_psnr < closest_above->luma_psnr ||
			    (item->luma_psnr == closest_above->luma_psnr &&
			     item->bitstream_size < closest_above->bitstream_size))
				closest_above = item;
		}
	}

	if (!count) {
		*next_delta = 0;
		return 0 >= qp_min && 0 <= qp_max;
	}

	if (!closest) {
		/*
		 * No candidate has produced a measurable bitstream yet. Try larger
		 * quality improvements first, then enumerate remaining legal deltas.
		 * Attempted SKIPPED candidates stay in the used set.
		 */
		const int32_t initial_steps[] = {16, 32, 48, 64, 96, 128};
		for (size_t step = 0; step < sizeof(initial_steps) / sizeof(initial_steps[0]); step++) {
			const int32_t value = -initial_steps[step];
			if (value < qp_min || value > qp_max)
				continue;
			bool used = false;
			for (size_t i = 0; i < count; i++) {
				if ((measurements[i].attempted || measurements[i].valid) &&
				    measurements[i].qp_delta == value) {
					used = true;
					break;
				}
			}
			if (!used) {
				*next_delta = value;
				return true;
			}
		}
		for (int64_t value = qp_min; value <= (int64_t)qp_max; value++) {
			bool used = false;
			for (size_t i = 0; i < count; i++) {
				if ((measurements[i].attempted || measurements[i].valid) &&
				    measurements[i].qp_delta == value) {
					used = true;
					break;
				}
			}
			if (!used) {
				*next_delta = (int32_t)value;
				return true;
			}
		}
		return false;
	}

	int32_t proposal = closest->qp_delta;
	int32_t direction = closest->luma_psnr >= target_psnr ? 1 : -1;

	/*
	 * Once measurements exist on both sides of the target, sample the
	 * midpoint of the closest measured deltas where possible. This narrows
	 * the search without relying on this estimate for candidate acceptance.
	 */
	if (have_below && have_at_or_above && closest_below && closest_above &&
	    closest_below->qp_delta != closest_above->qp_delta) {
		const int64_t sum = (int64_t)closest_below->qp_delta + closest_above->qp_delta;
		const int32_t midpoint = (int32_t)(sum / 2);
		if (midpoint >= qp_min && midpoint <= qp_max) {
			bool used = false;
			for (size_t i = 0; i < count; i++) {
				if ((measurements[i].attempted || measurements[i].valid) &&
				    measurements[i].qp_delta == midpoint) {
					used = true;
					break;
				}
			}
			if (!used) {
				*next_delta = midpoint;
				return true;
			}
		}
	}

	double error = fabs(closest->luma_psnr - target_psnr);
	int32_t step = (int32_t)ceil(error * 2.0);
	if (step < 1)
		step = 1;
	if (step > 16)
		step = 16;

	int64_t desired = (int64_t)proposal + (int64_t)direction * step;
	if (desired < qp_min)
		desired = qp_min;
	if (desired > qp_max)
		desired = qp_max;

	/*
	 * If the estimate was already sampled or clamped, walk outwards from it
	 * deterministically and pick the nearest unused legal delta.
	 */
	for (int64_t distance = 0; distance <= qp_span; distance++) {
		const int64_t candidates[2] = {
			desired + (int64_t)direction * distance,
			desired - (int64_t)direction * (distance + 1),
		};
		for (size_t side = 0; side < 2; side++) {
			const int64_t value = candidates[side];
			if (value < qp_min || value > qp_max)
				continue;
			bool used = false;
			for (size_t i = 0; i < count; i++) {
				if ((measurements[i].attempted || measurements[i].valid) &&
				    measurements[i].qp_delta == (int32_t)value) {
					used = true;
					break;
				}
			}
			if (!used) {
				*next_delta = (int32_t)value;
				return true;
			}
		}
	}

	return false;
}

/* Output-ring reservation: a submission may only claim the next slot when
 * the number of outstanding buffers is strictly less than the ring size.
 * This guarantees the circular index cannot land on a buffer the SDK still
 * owns.
 */
static inline bool nvenc_iterative_ring_can_claim(uint32_t buffers_queued, uint32_t ring_size)
{
	return ring_size > 0 && buffers_queued < ring_size;
}

/* Bound the number of additional output buffers a single restore may request.
 * AV1 overlay restoration can return NEED_MORE_OUTPUT more than once; the
 * caller must refuse once this limit is reached so accounting cannot diverge.
 */
static inline uint32_t nvenc_iterative_max_restore_outputs(uint32_t ring_size)
{
	return ring_size > 1 ? ring_size - 1 : 1;
}

/* Per-slot ring ownership. A slot may be claimed only when it is not already
 * marked in-use. The counter check alone is not sufficient; the flag is the
 * authoritative owner.
 */
static inline bool nvenc_iterative_ring_claim(bool *in_use, uint32_t ring_size, uint32_t index)
{
	if (!in_use || index >= ring_size || ring_size > 64)
		return false;
	if (in_use[index])
		return false;
	in_use[index] = true;
	return true;
}

static inline bool nvenc_iterative_ring_release(bool *in_use, uint32_t ring_size, uint32_t index)
{
	if (!in_use || index >= ring_size || ring_size > 64 || !in_use[index])
		return false;
	in_use[index] = false;
	return true;
}


/* Production lookahead policy. Used by init and by the logic-only tests.
 * UHQ uses the preset's lookahead-enabled state. Ordinary iterative uses
 * the user lookahead or temporal-filter request. Non-iterative uses the
 * user lookahead (or UHQ preset state). Iterative never enables internal
 * lookahead; when lookahead is required it uses external lookahead. */
static inline bool nvenc_lookahead_requested(bool iterative, bool uhq, bool preset_lookahead_enabled,
					     bool user_lookahead, bool temporal_filter)
{
	if (iterative)
		return uhq ? preset_lookahead_enabled : (user_lookahead || temporal_filter);
	return uhq ? preset_lookahead_enabled : user_lookahead;
}

static inline bool nvenc_iterative_uses_external_lookahead(bool iterative, bool lookahead_requested)
{
	return iterative && lookahead_requested;
}

/* Single authoritative state-buffer budget. HEVC limit is 16, AV1 is 32.
 * Negative B-frame counts are rejected by the caller before conversion. */
static inline bool nvenc_iterative_state_budget_ok(uint32_t max_iterations, uint32_t bframes,
						   uint32_t state_buffer_limit)
{
	return max_iterations >= 2 && state_buffer_limit >= 2 &&
	       (uint64_t)max_iterations + (uint64_t)bframes <= (uint64_t)state_buffer_limit;
}


/* AV1 UHQ preserves the preset's reference counts. Non-UHQ uses the
 * documented single forward / single backward defaults. */
static inline void nvenc_av1_reference_counts(bool uhq, uint32_t preset_fwd, uint32_t preset_bwd,
					      uint32_t *fwd, uint32_t *bwd)
{
	if (!fwd || !bwd)
		return;
	if (uhq) {
		*fwd = preset_fwd;
		*bwd = preset_bwd;
	} else {
		*fwd = 1;
		*bwd = 1;
	}
}

/* AV1 Main is 4:2:0. An I444 preference is redirected to NV12 before
 * init_encoder_av1 configures chromaFormatIDC = 1. Other formats and
 * non-AV1 codecs are unchanged. */
static inline enum video_format nvenc_av1_input_format(enum codec_type codec, enum video_format preferred)
{
	if (codec == CODEC_AV1 && preferred == VIDEO_FORMAT_I444)
		return VIDEO_FORMAT_NV12;
	return preferred;
}

