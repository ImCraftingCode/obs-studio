#include "nvenc-internal.h"
#include "nvenc-helpers.h"

/*
 * NVENC implementation using CUDA context and OpenGL textures
 */

void cuda_opengl_free(struct nvenc_data *enc)
{
	if (!enc->cu_ctx)
		return;

	cu->cuCtxPushCurrent(enc->cu_ctx);
	for (size_t i = 0; i < enc->input_textures.num; i++) {
		CUgraphicsResource res_y = enc->input_textures.array[i].res_y;
		CUgraphicsResource res_uv = enc->input_textures.array[i].res_uv;
		cu->cuGraphicsUnregisterResource(res_y);
		cu->cuGraphicsUnregisterResource(res_uv);
	}
	cu->cuCtxPopCurrent(NULL);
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
			      "cuGraphicsUnmapResources"))
		success = false;

	if (!success) {
		/* A failed copy must not let the caller recycle this staging surface
		 * while earlier work from this request is still executing. */
		if (!cuda_error_check(enc, cu->cuStreamSynchronize(surf->stream), __FUNCTION__,
				      "cuStreamSynchronize(failed OpenGL copy)")) {
			pthread_mutex_lock(&enc->output_mutex);
			enc->output_failed = true;
			pthread_cond_broadcast(&enc->output_cond);
			pthread_mutex_unlock(&enc->output_mutex);
			error("Unable to drain a failed CUDA/OpenGL input copy; stopping further submissions.");
		}
	}

	return success;
}

bool cuda_opengl_encode(void *data, struct encoder_texture *tex, int64_t pts, uint64_t lock_key,
			  uint64_t *next_key, struct encoder_packet *packet, bool *received_packet,
			  bool *texture_returned)
{
	struct nvenc_data *enc = data;
	struct nv_cuda_surface *surf;
	const bool p010 = obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010);
	GLuint input_tex[2];
	size_t input_surface_index = 0;

	*texture_returned = false;
	if (!tex || !tex->tex[0]) {
		error("Encode failed: bad texture handle");
		*next_key = lock_key;
		return false;
	}
	if (!nvenc_acquire_input_slot(enc, &input_surface_index)) {
		*next_key = lock_key;
		*texture_returned = true;
		return true;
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
		nvenc_release_input_slot(enc, input_surface_index);
		return false;
	}

	*texture_returned = true;
	return nvenc_queue_input(enc, input_surface_index, pts, packet, received_packet);
}
