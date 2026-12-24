#include "nvenc-internal.h"
#include "nvenc-helpers.h"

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
	bool success = true;

	for (size_t idx = 0; idx < enc->input_textures.num; idx++) {
		struct handle_tex *ht = &enc->input_textures.array[idx];
		if (ht->tex_id != tex_id_y)
			continue;

		*tex_y = ht->res_y;
		*tex_uv = ht->res_uv;
		return success;
	}

	CU_CHECK(cu->cuGraphicsGLRegisterImage(tex_y, tex_id_y, GL_TEXTURE_2D, CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY))
	CU_CHECK(cu->cuGraphicsGLRegisterImage(tex_uv, tex_id_uv, GL_TEXTURE_2D, CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY))

	struct handle_tex ht = {tex_id_y, *tex_y, *tex_uv};
	da_push_back(enc->input_textures, &ht);

unmap:
	if (!success) {
		cu->cuGraphicsUnregisterResource(*tex_y);
		cu->cuGraphicsUnregisterResource(*tex_uv);
	}

	return success;
}

static inline bool copy_tex_data(struct nvenc_data *enc, const bool p010, GLuint tex[2], struct nv_cuda_surface *surf)
{
	bool success = true;
	CUgraphicsResource mapped_tex[2] = {0};
	CUarray mapped_cuda;

	if (!surf->stream || !get_res_for_tex_ids(enc, tex[0], tex[1], &mapped_tex[0], &mapped_tex[1]))
		return false;

	if (!cuda_error_check(enc, cu->cuGraphicsMapResources(2, mapped_tex, surf->stream), __FUNCTION__,
			      "cuGraphicsMapResources"))
		return false;

	CUDA_MEMCPY2D m = {0};
	m.dstMemoryType = CU_MEMORYTYPE_ARRAY;
	m.srcMemoryType = CU_MEMORYTYPE_ARRAY;
	m.dstArray = surf->tex;
	m.WidthInBytes = p010 ? enc->cx * 2 : enc->cx;
	m.Height = enc->cy;

	/* Both copies and the unmap share one stream. CUDA orders prior graphics
	 * work before these copies and later graphics access after the unmap. */
	if (!cuda_error_check(enc, cu->cuGraphicsSubResourceGetMappedArray(&mapped_cuda, mapped_tex[0], 0, 0),
			      __FUNCTION__, "cuGraphicsSubResourceGetMappedArray(Y)")) {
		success = false;
		goto unmap;
	}
	m.srcArray = mapped_cuda;
	if (!cuda_error_check(enc, cu->cuMemcpy2DAsync(&m, surf->stream), __FUNCTION__, "cuMemcpy2DAsync(Y)")) {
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
	if (!cuda_error_check(enc, cu->cuMemcpy2DAsync(&m, surf->stream), __FUNCTION__, "cuMemcpy2DAsync(UV)"))
		success = false;

unmap:
	if (!cuda_error_check(enc, cu->cuGraphicsUnmapResources(2, mapped_tex, surf->stream), __FUNCTION__,
			      "cuGraphicsUnmapResources")) {
		success = false;
		/* Unmap failure leaves source ownership uncertain. Do not reuse this
		 * CUDA/GL resource pair; teardown drains the stream off the graphics thread. */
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
	struct nv_cuda_surface *surf;
	const bool p010 = obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010);
	GLuint input_tex[2];
	size_t input_surface_index = 0;

	*texture_returned = false;
	*frame_submitted = false;
	if (!tex || !tex->tex[0]) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		error("Encode failed: bad texture handle");
		*next_key = lock_key;
		return false;
	}
	if (!nvenc_acquire_input_slot(enc, &input_surface_index)) {
		/*
		 * This callback runs on OBS's dedicated GPU-encode worker. Preserve
		 * the current shared GL frame until a CUDA/NVENC input surface is
		 * released; never claim it was accepted while silently omitting it.
		 * The render thread and UI do not wait here.
		 */
		if (!nvenc_wait_acquire_input_slot(enc, &input_surface_index)) {
			*next_key = lock_key;
			*texture_returned = true;
			return false;
		}
	}
	surf = &enc->surfaces.array[input_surface_index];

	CU_FAILED(cu->cuCtxPushCurrent(enc->cu_ctx))
	obs_enter_graphics();
	input_tex[0] = *(GLuint *)gs_texture_get_obj(tex->tex[0]);
	input_tex[1] = *(GLuint *)gs_texture_get_obj(tex->tex[1]);
	bool success = copy_tex_data(enc, p010, input_tex, surf);
	obs_leave_graphics();
	CU_FAILED(cu->cuCtxPopCurrent(NULL))

	if (!success) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		nvenc_release_input_slot(enc, input_surface_index);
		return false;
	}

	*texture_returned = true;
	const bool queued = nvenc_queue_input(enc, input_surface_index, pts, 0, packet,
					 received_packet);
	*frame_submitted = queued;
	if (!queued)
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
	return queued;
}
