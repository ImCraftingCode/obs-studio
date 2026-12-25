#include "nvenc-internal.h"
#include "nvenc-helpers.h"
#include <util/platform.h>

#include <string.h>

/*
 * NVENC implementation using CUDA context and arrays
 */

/* ------------------------------------------------------------------------- */
/* CUDA Context management                                                   */

bool cuda_ctx_init(struct nvenc_data *enc, obs_data_t *settings, const bool texture)
{
#ifdef _WIN32
	if (texture)
		return true;
#endif

	int count;
	CUdevice device;

	int gpu = (int)obs_data_get_int(settings, "device");
	/* The UI index addresses NVENC-capable devices, not raw CUDA ordinals. */
	if (gpu < -1 || gpu >= num_encoder_devices()) {
		info("Ignoring invalid NVENC device index %d; using the first supported device.", gpu);
		gpu = 0;
	}
#ifndef _WIN32
	/* CUDA can do fairly efficient cross-GPU OpenGL mappings, allow it as
	 * a hidden option for experimentation. */
	bool force_cuda_tex = obs_data_get_bool(settings, "force_cuda_tex");
#endif

	if (gpu == -1)
		gpu = 0;

	CU_FAILED(cu->cuInit(0))
	CU_FAILED(cu->cuDeviceGetCount(&count))
	if (!count) {
		NV_FAIL("No CUDA devices found");
		return false;
	}

	const int cuda_device_index = encoder_cuda_device_index(gpu);
	if (cuda_device_index < 0 || cuda_device_index >= count) {
		NV_FAIL("No CUDA device mapping found for NVENC device %d", gpu);
		return false;
	}

#ifdef _WIN32
	CU_FAILED(cu->cuDeviceGet(&device, cuda_device_index))
#else
	if (!texture || force_cuda_tex) {
		CU_FAILED(cu->cuDeviceGet(&device, cuda_device_index))
	} else {
		unsigned int ctx_count = 0;
		CUdevice devices[2];

		obs_enter_graphics();
		CUresult res = cu->cuGLGetDevices(&ctx_count, devices, 2, CU_GL_DEVICE_LIST_ALL);
		obs_leave_graphics();

		if (res != CUDA_SUCCESS || !ctx_count) {
			/* Probably running on iGPU, should just fall back to
			 * non-texture encoder. */
			if (res == CUDA_ERROR_INVALID_GRAPHICS_CONTEXT) {
				info("Not running on NVIDIA GPU, falling back "
				     "to non-texture encoder");
			} else {
				const char *name, *desc;
				if (cuda_get_error_desc(res, &name, &desc)) {
					error("Failed to get a CUDA device for "
					      "the current OpenGL context: "
					      "%s: %s",
					      name, desc);
				} else {
					error("Failed to get a CUDA device for "
					      "the current OpenGL context: %d",
					      res);
				}
			}
			return false;
		}

		/* Documentation indicates this should only ever happen with
		 * SLI, i.e. never for OBS. */
		if (ctx_count > 1) {
			warn("Got more than one CUDA devices for OpenGL context,"
			     " this is untested.");
		}

		device = devices[0];
		debug("Loading up CUDA on device %u", device);
	}
#endif
	CU_FAILED(cu->cuCtxCreate(&enc->cu_ctx, 0, device))
	CU_FAILED(cu->cuCtxPopCurrent(NULL))

	return true;
}

bool cuda_ctx_free(struct nvenc_data *enc)
{
	if (!enc)
		return false;
	if (!enc->cu_ctx)
		return true;
	if (!cuda_error_check(enc, cu->cuCtxDestroy(enc->cu_ctx), __FUNCTION__, "cuCtxDestroy"))
		return false;
	enc->cu_ctx = NULL;
	return true;
}

/* ------------------------------------------------------------------------- */
/* CUDA Surface management                                                   */

static bool cuda_surface_free(struct nvenc_data *enc, struct nv_cuda_surface *nvsurf);

static bool cuda_surface_init(struct nvenc_data *enc, struct nv_cuda_surface *nvsurf)
{
	const bool p010 = obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010);
	CUDA_ARRAY3D_DESCRIPTOR desc;
	desc.Width = enc->cx;
	desc.Height = enc->cy;
	desc.Depth = 0;
	desc.Flags = CUDA_ARRAY3D_SURFACE_LDST | CUDA_ARRAY3D_VIDEO_ENCODE_DECODE;
	desc.NumChannels = 1;

	if (!enc->non_texture) {
		desc.Format = p010 ? CU_AD_FORMAT_UNSIGNED_INT16 : CU_AD_FORMAT_UNSIGNED_INT8;
		desc.Height = enc->cy + enc->cy / 2;
	} else {
		switch (enc->surface_format) {
		case NV_ENC_BUFFER_FORMAT_NV12:
			desc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
			// Additional half-height plane for UV data
			desc.Height += enc->cy / 2;
			break;
		case NV_ENC_BUFFER_FORMAT_YUV420_10BIT:
			desc.Format = CU_AD_FORMAT_UNSIGNED_INT16; // 2 bytes per element
			desc.Height += enc->cy / 2;
			break;
		case NV_ENC_BUFFER_FORMAT_YUV444:
			desc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
			desc.Height *= 3; // 3 full-size planes
			break;
		default:
			error("Unknown input format: %d", enc->surface_format);
			return false;
		}
	}

	CU_FAILED(cu->cuArray3DCreate(&nvsurf->tex, &desc))

#ifndef _WIN32
	/* OpenGL texture copies are queued on a per-surface stream so the OBS GPU
	 * encode thread never waits for the CUDA transfer to complete. */
	if (!enc->non_texture &&
	    !cuda_error_check(enc, cu->cuStreamCreate(&nvsurf->stream, CU_STREAM_NON_BLOCKING), __FUNCTION__,
			      "cuStreamCreate(input surface)")) {
		if (!cuda_surface_free(enc, nvsurf))
			warn("Unable to clean a partially created CUDA input surface; retaining it for encoder teardown.");
		return false;
	}
#endif

	NV_ENC_REGISTER_RESOURCE res = {0};
	res.version = NV_ENC_REGISTER_RESOURCE_VER;
	res.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY;
	res.resourceToRegister = (void *)nvsurf->tex;
	res.width = enc->cx;
	res.height = enc->cy;
	res.pitch = (uint32_t)(desc.Width * desc.NumChannels);
	if (!enc->non_texture) {
		res.bufferFormat = p010 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;
	} else {
		res.bufferFormat = enc->surface_format;
	}

	NVENCSTATUS status = nv.nvEncRegisterResource(enc->session, &res);
	if (NV_FAILED(status)) {
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncRegisterResource(CUDA input surface)");
		if (!cuda_surface_free(enc, nvsurf))
			warn("Unable to clean a CUDA input surface after NVENC registration failed; retaining it for encoder teardown.");
		return false;
	}

	nvsurf->res = res.registeredResource;
	nvsurf->mapped_res = NULL;
	return true;
}

static bool cuda_staging_surface_free(struct nvenc_data *enc, struct nvenc_staging_surface *staging)
{
	if (!enc || !staging)
		return false;
	if (staging->stream &&
	    !cuda_error_check(enc, cu->cuStreamSynchronize(staging->stream), __FUNCTION__,
			      "cuStreamSynchronize(staging destroy)"))
		return false;
	if (staging->host_registered) {
		if (!cuda_error_check(enc, cu->cuMemHostUnregister(staging->host_buffer), __FUNCTION__,
				      "cuMemHostUnregister(staging buffer)"))
			return false;
		staging->host_registered = false;
	}
	if (staging->stream) {
		if (!cuda_error_check(enc, cu->cuStreamDestroy(staging->stream), __FUNCTION__,
				      "cuStreamDestroy(staging buffer)"))
			return false;
		staging->stream = NULL;
	}
	if (staging->device_array) {
		if (!cuda_error_check(enc, cu->cuArrayDestroy(staging->device_array), __FUNCTION__,
				      "cuArrayDestroy(deferred OpenGL staging)"))
			return false;
		staging->device_array = NULL;
	}
	bfree(staging->host_buffer);
	staging->host_buffer = NULL;
	staging->host_buffer_size = 0;
	staging->busy = false;
	return true;
}

static bool cuda_staging_surface_init(struct nvenc_data *enc, struct nvenc_staging_surface *staging)
{
	if (!enc || !staging)
		return false;

	const bool ten_bit = enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
	const bool yuv444 = enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV444;
	struct nvenc_frame_staging_layout layout = {0};
	if (!nvenc_frame_staging_layout_init(enc->cx, enc->cy, ten_bit ? 2U : 1U, yuv444, &layout)) {
		NV_FAIL("Invalid dimensions for the bounded CUDA input staging pool.");
		return false;
	}

	staging->host_buffer = bmalloc(layout.total_size);
	if (!staging->host_buffer)
		return false;
	staging->host_buffer_size = layout.total_size;
	staging->plane_count = layout.plane_count;
	memcpy(staging->plane_offset, layout.plane_offset, sizeof(staging->plane_offset));
	memcpy(staging->plane_pitch, layout.plane_pitch, sizeof(staging->plane_pitch));
	memcpy(staging->plane_row_bytes, layout.plane_row_bytes, sizeof(staging->plane_row_bytes));
	memcpy(staging->plane_rows, layout.plane_rows, sizeof(staging->plane_rows));

	if (!cuda_error_check(enc, cu->cuMemHostRegister(staging->host_buffer, staging->host_buffer_size, 0),
			      __FUNCTION__, "cuMemHostRegister(staging buffer)"))
		goto fail;
	staging->host_registered = true;

	if (!cuda_error_check(enc, cu->cuStreamCreate(&staging->stream, CU_STREAM_NON_BLOCKING), __FUNCTION__,
			      "cuStreamCreate(staging buffer)"))
		goto fail;

	return true;

fail:
	if (!cuda_staging_surface_free(enc, staging))
		warn("CUDA pinned staging surface cleanup failed during initialization; retaining it for encoder teardown.");
	return false;
}

static bool cuda_texture_staging_surface_init(struct nvenc_data *enc, struct nvenc_staging_surface *staging)
{
	if (!enc || !staging)
		return false;
	const bool ten_bit = obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010);
	struct nvenc_frame_staging_layout layout = {0};
	if (!nvenc_frame_staging_layout_init(enc->cx, enc->cy, ten_bit ? 2U : 1U, false, &layout)) {
		NV_FAIL("Invalid dimensions for the bounded OpenGL texture staging pool.");
		return false;
	}
	size_t array_height = 0;
	for (uint32_t plane = 0; plane < layout.plane_count; plane++) {
		if (layout.plane_rows[plane] > SIZE_MAX - array_height)
			return false;
		array_height += layout.plane_rows[plane];
	}
	if (!array_height || array_height > UINT32_MAX)
		return false;
	CUDA_ARRAY3D_DESCRIPTOR desc = {0};
	desc.Width = enc->cx;
	desc.Height = array_height;
	desc.Depth = 0;
	desc.Format = ten_bit ? CU_AD_FORMAT_UNSIGNED_INT16 : CU_AD_FORMAT_UNSIGNED_INT8;
	desc.NumChannels = 1;
	desc.Flags = CUDA_ARRAY3D_SURFACE_LDST | CUDA_ARRAY3D_VIDEO_ENCODE_DECODE;
	if (!cuda_error_check(enc, cu->cuArray3DCreate(&staging->device_array, &desc), __FUNCTION__,
			      "cuArray3DCreate(deferred OpenGL staging)"))
		goto fail;
	staging->plane_count = layout.plane_count;
	memcpy(staging->plane_offset, layout.plane_offset, sizeof(staging->plane_offset));
	memcpy(staging->plane_pitch, layout.plane_pitch, sizeof(staging->plane_pitch));
	memcpy(staging->plane_row_bytes, layout.plane_row_bytes, sizeof(staging->plane_row_bytes));
	memcpy(staging->plane_rows, layout.plane_rows, sizeof(staging->plane_rows));
	if (!cuda_error_check(enc, cu->cuStreamCreate(&staging->stream, CU_STREAM_NON_BLOCKING), __FUNCTION__,
			      "cuStreamCreate(deferred OpenGL staging)"))
		goto fail;
	return true;
fail:
	if (!cuda_staging_surface_free(enc, staging))
		warn("CUDA texture staging cleanup failed during initialization; retaining it for encoder teardown.");
	return false;
}

bool cuda_init_surfaces(struct nvenc_data *enc)
{
	switch (enc->in_format) {
	case VIDEO_FORMAT_P010:
		enc->surface_format = NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
		break;
	case VIDEO_FORMAT_I444:
		enc->surface_format = NV_ENC_BUFFER_FORMAT_YUV444;
		break;
	default:
		enc->surface_format = NV_ENC_BUFFER_FORMAT_NV12;
	}

	da_reserve(enc->surfaces, enc->input_surface_count);

	CU_FAILED(cu->cuCtxPushCurrent(enc->cu_ctx))
	bool success = true;
	for (uint32_t i = 0; i < enc->input_surface_count; i++) {
		struct nv_cuda_surface buf = {0};
		if (!cuda_surface_init(enc, &buf)) {
			/*
			 * Keep a descriptor for any resource the initializer could not
			 * release. nvenc_destroy() retries it before and after session
			 * teardown rather than losing a partially-created CUDA object.
			 */
			if (buf.stream || buf.tex || buf.res || buf.mapped_res)
				da_push_back(enc->surfaces, &buf);
			success = false;
			break;
		}
		da_push_back(enc->surfaces, &buf);
	}

	/* Bound retained source staging independently of the NVENC input ring.
	 * CPU input uses pinned host buffers; OpenGL texture input uses device-local
	 * CUDA arrays so the shared OBS texture can be returned while input surfaces
	 * are busy. The pool is capped at 64 MiB or one irreducible frame, with at
	 * most three staging slots. */
	if (success) {
		const bool texture_input = !enc->non_texture;
		const bool ten_bit = texture_input
				     ? obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010)
				     : enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
		const bool yuv444 = !texture_input && enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV444;
		struct nvenc_frame_staging_layout layout = {0};
		if (!nvenc_frame_staging_layout_init(enc->cx, enc->cy, ten_bit ? 2U : 1U, yuv444, &layout)) {
			NV_FAIL("Invalid dimensions for the bounded CUDA input staging pool.");
			success = false;
		} else {
			const size_t staging_memory_budget = 64U * 1024U * 1024U;
			enc->staging_surface_count =
				nvenc_frame_staging_slot_count(layout.total_size, enc->input_surface_count,
						       staging_memory_budget);
			da_reserve(enc->staging_surfaces, enc->staging_surface_count);
			/* The queue can hold both input-ring requests and deferred staging
			 * requests; reserve the sum so producer callbacks never reallocate it. */
			const size_t request_capacity =
				(size_t)enc->input_surface_count + (size_t)enc->staging_surface_count;
			da_reserve(enc->submit_queue, request_capacity);
			for (uint32_t i = 0; i < enc->staging_surface_count; i++) {
				struct nvenc_staging_surface staging = {0};
				const bool initialized = enc->non_texture
							 ? cuda_staging_surface_init(enc, &staging)
							 : cuda_texture_staging_surface_init(enc, &staging);
				if (!initialized) {
					if (staging.host_buffer || staging.host_registered || staging.stream ||
					    staging.device_array)
						da_push_back(enc->staging_surfaces, &staging);
					success = false;
					break;
				}
				da_push_back(enc->staging_surfaces, &staging);
			}
		}
	}

	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;

	return success;
}

static bool cuda_surface_free(struct nvenc_data *enc, struct nv_cuda_surface *nvsurf)
{
	if (!enc || !nvsurf)
		return false;
	if (nvsurf->stream &&
	    !cuda_error_check(enc, cu->cuStreamSynchronize(nvsurf->stream), __FUNCTION__,
			      "cuStreamSynchronize(input surface destroy)"))
		return false;
	if (enc->session) {
		if (nvsurf->mapped_res) {
			NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, nvsurf->mapped_res);
			if (NV_FAILED(status)) {
				nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnmapInputResource(input surface destroy)");
				return false;
			}
			nvsurf->mapped_res = NULL;
		}
		if (nvsurf->res) {
			NVENCSTATUS status = nv.nvEncUnregisterResource(enc->session, nvsurf->res);
			if (NV_FAILED(status)) {
				nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnregisterResource(input surface destroy)");
				return false;
			}
			nvsurf->res = NULL;
		}
	} else {
		nvsurf->mapped_res = NULL;
		nvsurf->res = NULL;
	}
	if (nvsurf->stream) {
		if (!cuda_error_check(enc, cu->cuStreamDestroy(nvsurf->stream), __FUNCTION__,
				      "cuStreamDestroy(input surface)"))
			return false;
		nvsurf->stream = NULL;
	}
	if (nvsurf->tex) {
		if (!cuda_error_check(enc, cu->cuArrayDestroy(nvsurf->tex), __FUNCTION__,
				      "cuArrayDestroy(input surface)"))
			return false;
		nvsurf->tex = NULL;
	}
	nvsurf->iterative_busy = false;
	nvsurf->busy = false;
	return true;
}

bool cuda_init_recon_surfaces(struct nvenc_data *enc)
{
	if (!enc->cx || !enc->cy || !enc->buf_count) {
		NV_FAIL("Iterative encoding received invalid reconstructed-frame dimensions or buffer count.");
		return false;
	}

	size_t bytes_per_sample = 1;
	size_t height = 0;
	switch (enc->surface_format) {
	case NV_ENC_BUFFER_FORMAT_NV12:
		height = (size_t)enc->cy + enc->cy / 2;
		break;
	case NV_ENC_BUFFER_FORMAT_YUV420_10BIT:
		bytes_per_sample = 2;
		height = (size_t)enc->cy + enc->cy / 2;
		break;
	case NV_ENC_BUFFER_FORMAT_YUV444:
		if ((size_t)enc->cy > SIZE_MAX / 3) {
			NV_FAIL("Iterative YUV444 reconstruction height overflows size_t.");
			return false;
		}
		height = (size_t)enc->cy * 3;
		break;
	default:
		NV_FAIL("Iterative reconstructed output does not support input format %d.", enc->surface_format);
		return false;
	}

	if ((size_t)enc->cx > SIZE_MAX / bytes_per_sample) {
		NV_FAIL("Iterative reconstructed-frame row size overflows size_t.");
		return false;
	}
	const size_t row_bytes = (size_t)enc->cx * bytes_per_sample;
	if (!row_bytes || row_bytes > UINT32_MAX || (size_t)enc->cy > SIZE_MAX / row_bytes ||
	    height > SIZE_MAX / row_bytes) {
		NV_FAIL("Iterative reconstructed-frame allocation dimensions overflow the CUDA/NVENC limits.");
		return false;
	}

	da_reserve(enc->recon_surfaces, enc->buf_count);
	CU_FAILED(cu->cuCtxPushCurrent(enc->cu_ctx))
	bool success = true;

	for (uint32_t i = 0; i < enc->buf_count; i++) {
		struct nv_cuda_recon_surface surface = {0};

		/* CUDA Driver API requires ElementSizeBytes to be 4, 8, or 16.
		 * The recon buffer is accessed as pitched 2D memory, so use the
		 * smallest supported transaction size for all supported formats. */
		if (!cuda_error_check(enc,
				      cu->cuMemAllocPitch(&surface.ptr, &surface.pitch, row_bytes, height, 4),
				      __FUNCTION__, "cuMemAllocPitch")) {
			success = false;
			break;
		}

		if (!surface.ptr || surface.pitch < row_bytes || surface.pitch > UINT32_MAX ||
		    height > SIZE_MAX / surface.pitch) {
			error("CUDA returned an invalid pitch (%zu) for reconstructed-frame row size %zu.", surface.pitch,
			      row_bytes);
			if (surface.ptr &&
			    !cuda_error_check(enc, cu->cuMemFree(surface.ptr), __FUNCTION__, "cuMemFree(invalid recon pitch)")) {
				error("Failed to release reconstructed-frame allocation with an invalid pitch; retaining it for teardown.");
				da_push_back(enc->recon_surfaces, &surface);
			}
			success = false;
			break;
		}

		NV_ENC_REGISTER_RESOURCE reg = {0};
		reg.version = NV_ENC_REGISTER_RESOURCE_VER;
		reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
		reg.width = enc->cx;
		reg.height = enc->cy;
		reg.pitch = (uint32_t)surface.pitch;
		reg.resourceToRegister = (void *)(uintptr_t)surface.ptr;
		reg.bufferFormat = enc->surface_format;
		reg.bufferUsage = NV_ENC_OUTPUT_RECON;

		if (NV_FAILED(nv.nvEncRegisterResource(enc->session, &reg))) {
			if (!cuda_error_check(enc, cu->cuMemFree(surface.ptr), __FUNCTION__, "cuMemFree(unregistered recon)")) {
				error("Failed to release reconstructed-frame allocation after NVENC registration failed; retaining it for teardown.");
				da_push_back(enc->recon_surfaces, &surface);
			}
			success = false;
			break;
		}

		surface.res = reg.registeredResource;
		da_push_back(enc->recon_surfaces, &surface);
	}

	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;

	if (!success)
		cuda_free_recon_surfaces(enc);

	return success;
}

bool cuda_map_recon_surface(struct nvenc_data *enc, struct nv_cuda_recon_surface *surface)
{
	if (!enc || !enc->session || !surface || !surface->res || surface->mapped_res)
		return false;

	NV_ENC_MAP_INPUT_RESOURCE map = {NV_ENC_MAP_INPUT_RESOURCE_VER};
	map.registeredResource = surface->res;
	map.mappedBufferFmt = enc->surface_format;

	if (NV_FAILED(nv.nvEncMapInputResource(enc->session, &map)))
		return false;
	if (!map.mappedResource) {
		error("NVENC returned a null mapped reconstruction resource.");
		return false;
	}

	surface->mapped_res = map.mappedResource;
	return true;
}

bool cuda_unmap_recon_surface(struct nvenc_data *enc, struct nv_cuda_recon_surface *surface)
{
	if (!surface || !surface->mapped_res)
		return true;
	if (!enc || !enc->session)
		return false;

	NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, surface->mapped_res);
	if (NV_FAILED(status)) {
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnmapInputResource(recon)");
		return false;
	}

	surface->mapped_res = NULL;
	return true;
}

bool cuda_copy_recon_luma(struct nvenc_data *enc, struct nv_cuda_recon_surface *surface, uint8_t *destination,
			  size_t destination_pitch)
{
	if (!surface || !surface->ptr || !destination || !enc->cx || !enc->cy)
		return false;

	const size_t bytes_per_sample = enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT ? 2 : 1;
	const size_t row_bytes = (size_t)enc->cx * bytes_per_sample;
	if (row_bytes > SIZE_MAX / enc->cy || destination_pitch < row_bytes || surface->pitch < row_bytes)
		return false;

	CUDA_MEMCPY2D copy = {0};
	copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
	copy.srcDevice = surface->ptr;
	copy.srcPitch = surface->pitch;
	copy.dstMemoryType = CU_MEMORYTYPE_HOST;
	copy.dstHost = destination;
	copy.dstPitch = destination_pitch;
	copy.WidthInBytes = row_bytes;
	copy.Height = enc->cy;

	if (!cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__, "cuCtxPushCurrent"))
		return false;

	bool success = cuda_error_check(enc, cu->cuMemcpy2D(&copy), __FUNCTION__, "cuMemcpy2D(recon)");
	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;
	return success;
}

bool cuda_free_recon_surfaces(struct nvenc_data *enc)
{
	if (!enc)
		return false;
	if (!enc->recon_surfaces.num)
		return true;

	const bool context_pushed =
		enc->cu_ctx && cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__, "cuCtxPushCurrent");
	bool success = !enc->cu_ctx || context_pushed;

	for (size_t i = 0; i < enc->recon_surfaces.num; i++) {
		struct nv_cuda_recon_surface *surface = &enc->recon_surfaces.array[i];
		if (enc->session) {
			if (surface->mapped_res) {
				NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, surface->mapped_res);
				if (NV_FAILED(status)) {
					nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnmapInputResource(recon destroy)");
					success = false;
					continue;
				}
				surface->mapped_res = NULL;
			}
			if (surface->res) {
				NVENCSTATUS status = nv.nvEncUnregisterResource(enc->session, surface->res);
				if (NV_FAILED(status)) {
					nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnregisterResource(recon destroy)");
					success = false;
					continue;
				}
				surface->res = NULL;
			}
		} else {
			surface->mapped_res = NULL;
			surface->res = NULL;
		}

		if (surface->ptr) {
			if (!context_pushed) {
				success = false;
				continue;
			}
			if (!cuda_error_check(enc, cu->cuMemFree(surface->ptr), __FUNCTION__, "cuMemFree(recon destroy)"))
				success = false;
			else
				surface->ptr = 0;
		}
	}
	if (context_pushed &&
	    !cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;
	return success;
}

bool cuda_wait_for_surface(struct nvenc_data *enc, size_t input_surface_index)
{
	if (!enc)
		return false;
#ifdef _WIN32
	/* D3D11 textures are handed directly to NVENC; they have no CUDA staging
	 * surface and therefore require no CUDA-stream completion wait. */
	if (!enc->non_texture)
		return true;
#endif
	if (input_surface_index >= enc->surfaces.num)
		return false;

	CUstream stream = enc->surfaces.array[input_surface_index].stream;
	if (!stream)
		return true;

	if (!cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__, "cuCtxPushCurrent"))
		return false;

	bool success = cuda_error_check(enc, cu->cuStreamSynchronize(stream), __FUNCTION__,
					"cuStreamSynchronize(input surface)");
	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;

	return success;
}

bool cuda_free_surfaces(struct nvenc_data *enc)
{
	if (!enc)
		return false;
	if (!enc->surfaces.num && !enc->staging_surfaces.num)
		return true;

	if (!enc->cu_ctx) {
		for (size_t i = 0; i < enc->surfaces.num; i++) {
			const struct nv_cuda_surface *surface = &enc->surfaces.array[i];
			if (surface->stream || surface->tex || surface->res || surface->mapped_res)
				return false;
		}
		for (size_t i = 0; i < enc->staging_surfaces.num; i++) {
			const struct nvenc_staging_surface *staging = &enc->staging_surfaces.array[i];
			if (staging->stream || staging->host_buffer || staging->host_registered || staging->device_array)
				return false;
		}
		return true;
	}

	if (!cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__, "cuCtxPushCurrent"))
		return false;
	bool success = true;
	for (size_t i = 0; i < enc->surfaces.num; i++)
		if (!cuda_surface_free(enc, &enc->surfaces.array[i]))
			success = false;
	for (size_t i = 0; i < enc->staging_surfaces.num; i++)
		if (!cuda_staging_surface_free(enc, &enc->staging_surfaces.array[i]))
			success = false;
	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;
	return success;
}

/* ------------------------------------------------------------------------- */
/* Actual encoding stuff                                                     */

bool cuda_stage_frame(struct nvenc_data *enc, const struct encoder_frame *frame, size_t staging_index)
{
	if (!enc || !frame || staging_index >= enc->staging_surfaces.num)
		return false;

	struct nvenc_staging_surface *staging = &enc->staging_surfaces.array[staging_index];
	if (!staging->host_buffer || !staging->host_registered || !staging->plane_count)
		return false;

	for (uint32_t plane = 0; plane < staging->plane_count; plane++) {
		if (!frame->data[plane] || !frame->linesize[plane] ||
		    (size_t)frame->linesize[plane] < staging->plane_row_bytes[plane] ||
		    staging->plane_rows[plane] > SIZE_MAX / (size_t)frame->linesize[plane])
			return false;

		uint8_t *destination = staging->host_buffer + staging->plane_offset[plane];
		const uint8_t *source = frame->data[plane];
		const size_t source_pitch = (size_t)frame->linesize[plane];
		for (size_t row = 0; row < staging->plane_rows[plane]; row++) {
			memcpy(destination + row * staging->plane_pitch[plane],
			       source + row * source_pitch, staging->plane_row_bytes[plane]);
		}
	}

	return true;
}

bool cuda_copy_staged_frame(struct nvenc_data *enc, size_t input_surface_index, size_t staging_index)
{
	if (!enc || input_surface_index >= enc->surfaces.num || staging_index >= enc->staging_surfaces.num)
		return false;
	struct nv_cuda_surface *surface = &enc->surfaces.array[input_surface_index];
	struct nvenc_staging_surface *staging = &enc->staging_surfaces.array[staging_index];
	const bool device_staged = staging->device_array != NULL;
	const bool host_staged = staging->host_buffer && staging->host_registered;
	if (!surface->tex || !staging->stream || !staging->plane_count ||
	    (!device_staged && !host_staged))
		return false;
	if (!cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__,
			      "cuCtxPushCurrent(staged frame copy)"))
		return false;
	bool success = true;
	size_t destination_y = 0;
	for (uint32_t plane = 0; plane < staging->plane_count; plane++) {
		CUDA_MEMCPY2D copy = {0};
		copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
		copy.dstArray = surface->tex;
		copy.dstY = destination_y;
		copy.WidthInBytes = staging->plane_row_bytes[plane];
		copy.Height = staging->plane_rows[plane];
		if (device_staged) {
			copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
			copy.srcArray = staging->device_array;
			copy.srcY = destination_y;
		} else {
			copy.srcMemoryType = CU_MEMORYTYPE_HOST;
			copy.srcHost = staging->host_buffer + staging->plane_offset[plane];
			copy.srcPitch = staging->plane_pitch[plane];
		}
		if (!cuda_error_check(enc, cu->cuMemcpy2DAsync(&copy, staging->stream), __FUNCTION__,
				      device_staged ? "cuMemcpy2DAsync(deferred texture promotion)"
						    : "cuMemcpy2DAsync(staged input)")) {
			success = false;
			break;
		}
		destination_y += staging->plane_rows[plane];
	}
	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__,
			      "cuCtxPopCurrent(staged frame copy)"))
		success = false;
	return success;
}

bool cuda_wait_for_staging(struct nvenc_data *enc, size_t staging_index)
{
	if (!enc || staging_index >= enc->staging_surfaces.num)
		return false;

	CUstream stream = enc->staging_surfaces.array[staging_index].stream;
	if (!stream)
		return false;

	if (!cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__,
			      "cuCtxPushCurrent(staged frame wait)"))
		return false;

	bool success = cuda_error_check(enc, cu->cuStreamSynchronize(stream), __FUNCTION__,
					"cuStreamSynchronize(staged frame)");
	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__,
			      "cuCtxPopCurrent(staged frame wait)"))
		success = false;
	return success;
}

bool cuda_encode(void *data, struct encoder_frame *frame, struct encoder_packet *packet, bool *received_packet)
{
	struct nvenc_data *enc = data;
	size_t input_surface_index = SIZE_MAX;
	size_t staging_surface_index = SIZE_MAX;

	if (!enc || !frame || !packet || !received_packet)
		return false;
	*received_packet = false;
	struct nvenc_frame_telemetry frame_telemetry = {0};
	frame_telemetry.pts = frame->pts;
	frame_telemetry.callback_start_ns = os_gettime_ns();

	/* This callback runs on the video-IO producer. It may copy the transient
	 * source frame into a bounded pinned slot, but it must not perform CUDA
	 * transfers, map NVENC resources, or wait for GPU progress. */
	const bool input_surface_available = nvenc_acquire_input_slot(enc, &input_surface_index);
	if (!nvenc_acquire_staging_slot(enc, &staging_surface_index)) {
		if (input_surface_available)
			nvenc_release_input_slot(enc, input_surface_index);
		obs_encoder_set_last_error(
			enc->encoder,
			"NVENC CPU-input staging capacity was exhausted before the current frame could be retained. Recording was stopped rather than silently dropping it.");
		return false;
	}

	const uint64_t source_copy_start_ns = os_gettime_ns();
	const bool staged = cuda_stage_frame(enc, frame, staging_surface_index);
	frame_telemetry.source_copy_call_ns = os_gettime_ns() - source_copy_start_ns;
	frame_telemetry.input_route = input_surface_available ? 5 : 6;
	if (!staged) {
		nvenc_release_staging_slot(enc, staging_surface_index);
		if (input_surface_available)
			nvenc_release_input_slot(enc, input_surface_index);
		obs_encoder_set_last_error(enc->encoder, "Failed to copy the current frame into retained NVENC staging memory.");
		return false;
	}

	if (input_surface_available)
		return nvenc_queue_input_staged(enc, input_surface_index, staging_surface_index, frame->pts,
						&frame_telemetry, packet, received_packet);

	return nvenc_queue_input_staged_deferred(enc, staging_surface_index, frame->pts,
						 &frame_telemetry, packet, received_packet);
}
