#include "nvenc-internal.h"
#include "nvenc-helpers.h"
#include <util/platform.h>

/*
 * NVENC implementation using CUDA context and OpenGL textures
 */

bool cuda_opengl_free(struct nvenc_data *enc)
{
	if (!enc)
		return false;
	if (!enc->input_textures.num)
		return true;
	if (!enc->cu_ctx)
		return false;

	bool has_registrations = false;
	for (size_t i = 0; i < enc->input_textures.num; i++) {
		const struct handle_tex *texture = &enc->input_textures.array[i];
		has_registrations = has_registrations || texture->res_y || texture->res_uv;
	}
	if (!has_registrations)
		return true;

	/* Drain CUDA interop work before unregistering resources or allowing
	 * libobs to destroy the producer textures. This wait is on a stop path,
	 * after the shared GPU worker has stopped invoking this encoder. */
	if (!cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__, "cuCtxPushCurrent"))
		return false;
	bool success = true;
	for (size_t i = 0; i < enc->surfaces.num; i++) {
		CUstream stream = enc->surfaces.array[i].stream;
		if (stream && !cuda_error_check(enc, cu->cuStreamSynchronize(stream), __FUNCTION__,
					       "cuStreamSynchronize(OpenGL source release)")) {
			success = false;
			break;
		}
	}
	/* Deferred OpenGL frames are copied on their staging streams, not the
	 * registered NVENC input-surface streams. Drain those source reads too
	 * before unregistering the shared GL textures. The submission worker may
	 * continue using the device-local staging arrays after this point, but
	 * that promotion no longer accesses the producer's GL resources. */
	for (size_t i = 0; success && i < enc->staging_surfaces.num; i++) {
		CUstream stream = enc->staging_surfaces.array[i].stream;
		if (stream && !cuda_error_check(enc, cu->cuStreamSynchronize(stream), __FUNCTION__,
					       "cuStreamSynchronize(OpenGL staging source release)"))
			success = false;
	}
	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;
	if (!success)
		return false;

	/* CUDA/OpenGL registration operations require the producer graphics
	 * context. The stream wait above deliberately happens before taking it. */
	obs_enter_graphics();
	if (!cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__,
			      "cuCtxPushCurrent(unregister)")) {
		obs_leave_graphics();
		return false;
	}

	for (size_t i = 0; i < enc->input_textures.num; i++) {
		struct handle_tex *texture = &enc->input_textures.array[i];
		if (texture->res_y) {
			if (cuda_error_check(enc, cu->cuGraphicsUnregisterResource(texture->res_y), __FUNCTION__,
					     "cuGraphicsUnregisterResource(Y)"))
				texture->res_y = NULL;
			else
				success = false;
		}
		if (texture->res_uv) {
			if (cuda_error_check(enc, cu->cuGraphicsUnregisterResource(texture->res_uv), __FUNCTION__,
					     "cuGraphicsUnregisterResource(UV)"))
				texture->res_uv = NULL;
			else
				success = false;
		}
	}

	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;
	obs_leave_graphics();
	/* input_textures storage remains owned by nvenc_destroy(). */
	return success;
}

/* ------------------------------------------------------------------------- */
/* Actual encoding stuff                                                     */

static inline bool get_res_for_tex_ids(struct nvenc_data *enc, GLuint tex_id_y, GLuint tex_id_uv,
				       CUgraphicsResource *tex_y, CUgraphicsResource *tex_uv)
{
	if (!enc || !tex_y || !tex_uv || !tex_id_y || !tex_id_uv)
		return false;

	for (size_t idx = 0; idx < enc->input_textures.num; idx++) {
		struct handle_tex *ht = &enc->input_textures.array[idx];
		if (ht->tex_id != tex_id_y)
			continue;

		if (!ht->res_y || !ht->res_uv)
			return false;
		*tex_y = ht->res_y;
		*tex_uv = ht->res_uv;
		return true;
	}

	*tex_y = NULL;
	*tex_uv = NULL;
	if (!cuda_error_check(enc, cu->cuGraphicsGLRegisterImage(tex_y, tex_id_y, GL_TEXTURE_2D,
									 CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY),
			      __FUNCTION__, "cuGraphicsGLRegisterImage(Y)"))
		return false;

	if (!cuda_error_check(enc, cu->cuGraphicsGLRegisterImage(tex_uv, tex_id_uv, GL_TEXTURE_2D,
									 CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY),
			      __FUNCTION__, "cuGraphicsGLRegisterImage(UV)")) {
		/*
		 * Keep the successful Y registration visible to cuda_opengl_free().
		 * A failed best-effort unregister here used to lose the handle and
		 * leave teardown unable to retry it. tex_id zero is reserved for this
		 * cleanup-only entry and cannot match a valid GL texture name.
		 */
		struct handle_tex partial = {0};
		partial.res_y = *tex_y;
		da_push_back(enc->input_textures, &partial);
		*tex_y = NULL;
		*tex_uv = NULL;
		return false;
	}

	struct handle_tex ht = {tex_id_y, *tex_y, *tex_uv};
	da_push_back(enc->input_textures, &ht);
	return true;
}

static inline bool copy_tex_data(struct nvenc_data *enc, const bool p010, GLuint tex[2],
				   CUarray destination, CUstream stream)
{
	bool success = true;
	CUgraphicsResource mapped_tex[2] = {0};
	CUarray mapped_cuda;
	if (!destination || !stream || !get_res_for_tex_ids(enc, tex[0], tex[1], &mapped_tex[0], &mapped_tex[1]))
		return false;
	if (!cuda_error_check(enc, cu->cuGraphicsMapResources(2, mapped_tex, stream), __FUNCTION__,
			      "cuGraphicsMapResources"))
		return false;
	CUDA_MEMCPY2D m = {0};
	m.dstMemoryType = CU_MEMORYTYPE_ARRAY;
	m.srcMemoryType = CU_MEMORYTYPE_ARRAY;
	m.dstArray = destination;
	m.WidthInBytes = p010 ? enc->cx * 2 : enc->cx;
	m.Height = enc->cy;
	/* Copies and unmap share one stream, preserving source ownership ordering. */
	if (!cuda_error_check(enc, cu->cuGraphicsSubResourceGetMappedArray(&mapped_cuda, mapped_tex[0], 0, 0),
			      __FUNCTION__, "cuGraphicsSubResourceGetMappedArray(Y)")) {
		success = false;
		goto unmap;
	}
	m.srcArray = mapped_cuda;
	if (!cuda_error_check(enc, cu->cuMemcpy2DAsync(&m, stream), __FUNCTION__, "cuMemcpy2DAsync(Y)")) {
		success = false;
		goto unmap;
	}
	if (!cuda_error_check(enc, cu->cuGraphicsSubResourceGetMappedArray(&mapped_cuda, mapped_tex[1], 0, 0),
			      __FUNCTION__, "cuGraphicsSubResourceGetMappedArray(UV)")) {
		success = false;
		goto unmap;
	}
	m.srcArray = mapped_cuda;
	m.dstY += enc->cy;
	m.Height = enc->cy / 2;
	if (!cuda_error_check(enc, cu->cuMemcpy2DAsync(&m, stream), __FUNCTION__, "cuMemcpy2DAsync(UV)"))
		success = false;
unmap:
	if (!cuda_error_check(enc, cu->cuGraphicsUnmapResources(2, mapped_tex, stream), __FUNCTION__,
			      "cuGraphicsUnmapResources")) {
		success = false;
		pthread_mutex_lock(&enc->output_mutex);
		enc->output_failed = true;
		pthread_cond_broadcast(&enc->output_cond);
		pthread_mutex_unlock(&enc->output_mutex);
		error("CUDA/OpenGL resource unmap failed; stopping further NVENC submissions.");
	}
	return success;
}

bool cuda_opengl_encode(void *data, struct encoder_texture *tex, int64_t pts, uint64_t lock_key,
			  uint64_t *next_key, struct encoder_packet *packet, bool *received_packet,
			  bool *texture_returned, bool *frame_submitted)
{
	struct nvenc_data *enc = data;
	const bool p010 = obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010);
	GLuint input_tex[2];
	size_t input_surface_index = SIZE_MAX;
	size_t staging_surface_index = SIZE_MAX;
	bool deferred = false;
	struct nvenc_frame_telemetry frame_telemetry = {0};
	frame_telemetry.pts = pts;
	frame_telemetry.callback_start_ns = os_gettime_ns();
	*texture_returned = false;
	*frame_submitted = false;
	if (!tex || !tex->tex[0]) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		error("Encode failed: bad texture handle");
		*next_key = lock_key;
		return false;
	}
	if (!nvenc_acquire_input_slot(enc, &input_surface_index)) {
		/* Do not hold OBS's shared GPU worker while waiting for NVENC ownership.
		 * Retain this frame in a bounded device-local staging slot instead. */
		if (!nvenc_acquire_staging_slot(enc, &staging_surface_index)) {
			nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
			obs_encoder_set_last_error(enc->encoder,
				"CUDA/OpenGL deferred staging capacity was exhausted before the current frame could be retained. Recording was stopped rather than silently dropping it.");
			*next_key = lock_key;
			*texture_returned = true;
			return false;
		}
		deferred = true;
	}
	frame_telemetry.input_route = deferred ? 4 : 3;
	CUarray destination = deferred ? enc->staging_surfaces.array[staging_surface_index].device_array
				       : enc->surfaces.array[input_surface_index].tex;
	CUstream stream = deferred ? enc->staging_surfaces.array[staging_surface_index].stream
				   : enc->surfaces.array[input_surface_index].stream;
	if (!destination || !stream ||
	    !cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__, "cuCtxPushCurrent")) {
		if (deferred)
			nvenc_release_staging_slot(enc, staging_surface_index);
		else
			nvenc_release_input_slot(enc, input_surface_index);
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		obs_encoder_set_last_error(enc->encoder, "Unable to prepare CUDA/OpenGL input staging resources.");
		*next_key = lock_key;
		*texture_returned = true;
		return false;
	}
	obs_enter_graphics();
	input_tex[0] = *(GLuint *)gs_texture_get_obj(tex->tex[0]);
	input_tex[1] = *(GLuint *)gs_texture_get_obj(tex->tex[1]);
	const uint64_t source_copy_start_ns = os_gettime_ns();
	bool success = copy_tex_data(enc, p010, input_tex, destination, stream);
	frame_telemetry.source_copy_call_ns = os_gettime_ns() - source_copy_start_ns;
	obs_leave_graphics();
	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;
	if (!success) {
		/* A failed asynchronous copy must drain before its slot is reusable. */
		const bool drained = deferred ? cuda_wait_for_staging(enc, staging_surface_index)
					      : cuda_wait_for_surface(enc, input_surface_index);
		if (drained) {
			if (deferred)
				nvenc_release_staging_slot(enc, staging_surface_index);
			else
				nvenc_release_input_slot(enc, input_surface_index);
		} else {
			pthread_mutex_lock(&enc->output_mutex);
			enc->output_failed = true;
			pthread_cond_broadcast(&enc->output_cond);
			pthread_mutex_unlock(&enc->output_mutex);
		}
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		return false;
	}
	*texture_returned = true;
	const bool queued = deferred
			    ? nvenc_queue_input_staged_deferred(enc, staging_surface_index, pts, &frame_telemetry,
							 packet, received_packet)
			    : nvenc_queue_input_staged(enc, input_surface_index, staging_surface_index, pts,
							 &frame_telemetry, packet, received_packet);
	*frame_submitted = queued;
	if (!queued)
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
	return queued;
}
