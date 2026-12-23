#include "nvenc-internal.h"
#include "nvenc-helpers.h"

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

static void cuda_free_host_registrations(struct nvenc_data *enc)
{
	/* Persistent pinning avoids registration churn, but must stay bounded:
	 * OBS's raw-video ring can contain several full-resolution allocations. */
	if (enc->host_registration_limit && !enc->host_registrations.num &&
	    required_size > (size_t)(128 * 1024 * 1024) / enc->host_registration_limit)
		enc->host_registration_limit = 0;

	if (!enc->host_registration_limit) {
		if (!cuda_error_check(enc, cu->cuMemHostRegister(frame->data[0], required_size, 0), __FUNCTION__,
				      "cuMemHostRegister(frame)"))
			return false;
		*temporary_registration = true;
		return true;
	}

	for (size_t i = 0; i < enc->host_registrations.num; i++) {
		struct nvenc_host_registration *registration = &enc->host_registrations.array[i];
		if (!registration->ptr)
			continue;

		if (cuda_error_check(enc, cu->cuMemHostUnregister(registration->ptr), __FUNCTION__,
				     "cuMemHostUnregister(cached frame)"))
			registration->ptr = NULL;
	}
}

void cuda_ctx_free(struct nvenc_data *enc)
{
	if (enc->cu_ctx) {
		/* Host registrations outlive individual frames and are released once
		 * all input transfers and NVENC surface registrations have drained. */
		if (enc->host_registrations.num &&
		    cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__,
				     "cuCtxPushCurrent(host registrations)")) {
			cuda_free_host_registrations(enc);
			if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__,
					      "cuCtxPopCurrent(host registrations)"))
				warn("Failed to restore the previous CUDA context after releasing cached frame registrations.");
		}

		/* The context was popped after creation; do not pop another context from this thread. */
		cu->cuCtxDestroy(enc->cu_ctx);
		enc->cu_ctx = NULL;
	}

	/* Context destruction reclaims any registration the driver refused to
	 * release explicitly; always release our bookkeeping allocation. */
	da_free(enc->host_registrations);
	enc->host_registration_limit = 0;
}

/* ------------------------------------------------------------------------- */
/* CUDA Surface management                                                   */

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
		cu->cuArrayDestroy(nvsurf->tex);
		nvsurf->tex = NULL;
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

	if (NV_FAILED(nv.nvEncRegisterResource(enc->session, &res))) {
#ifndef _WIN32
		if (nvsurf->stream) {
			cu->cuStreamDestroy(nvsurf->stream);
			nvsurf->stream = NULL;
		}
#endif
		cu->cuArrayDestroy(nvsurf->tex);
		nvsurf->tex = NULL;
		return false;
	}

	nvsurf->res = res.registeredResource;
	nvsurf->mapped_res = NULL;
	return true;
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

	if (enc->non_texture) {
		const struct video_output_info *video_info = video_output_get_info(obs_encoder_video(enc->encoder));
		size_t registration_limit = video_info ? video_info->cache_size : 0;
		/* video-io uses at most 16 cached source frames or three conversion
		 * buffers per encoder input. Bound the registration cache accordingly. */
		if (registration_limit < 3)
			registration_limit = 3;
		if (registration_limit > 16)
			registration_limit = 16;
		enc->host_registration_limit = (uint32_t)registration_limit;
		da_reserve(enc->host_registrations, enc->host_registration_limit);
	}

	da_reserve(enc->surfaces, enc->input_surface_count);

	CU_FAILED(cu->cuCtxPushCurrent(enc->cu_ctx))
	bool success = true;
	for (uint32_t i = 0; i < enc->input_surface_count; i++) {
		struct nv_cuda_surface buf = {0};
		if (!cuda_surface_init(enc, &buf)) {
			success = false;
			break;
		}

		da_push_back(enc->surfaces, &buf);
	}
	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;

	return success;
}

static void cuda_surface_free(struct nvenc_data *enc, struct nv_cuda_surface *nvsurf)
{
	/* Drain queued CUDA writes before NVENC releases its registration of the
	 * destination array. This also protects failure teardown when the normal
	 * submission/completion drain did not finish. */
	if (nvsurf->stream &&
	    !cuda_error_check(enc, cu->cuStreamSynchronize(nvsurf->stream), __FUNCTION__,
			      "cuStreamSynchronize(input surface destroy)"))
		return;

	/* Keep the CUDA array alive while NVENC still owns a mapped or registered
	 * handle. nvenc_destroy() calls this again after destroying the session. */
	if (enc->session) {
		if (nvsurf->mapped_res) {
			NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, nvsurf->mapped_res);
			if (NV_FAILED(status)) {
				nv_failed(enc->encoder, status, __FUNCTION__,
					  "nvEncUnmapInputResource(input surface destroy)");
				return;
			}
			nvsurf->mapped_res = NULL;
		}

		if (nvsurf->res) {
			NVENCSTATUS status = nv.nvEncUnregisterResource(enc->session, nvsurf->res);
			if (NV_FAILED(status)) {
				nv_failed(enc->encoder, status, __FUNCTION__,
					  "nvEncUnregisterResource(input surface destroy)");
				return;
			}
			nvsurf->res = NULL;
		}
	} else {
		/* Destroying the NVENC session releases any handles which could not
		 * be explicitly unregistered before session teardown. */
		nvsurf->mapped_res = NULL;
		nvsurf->res = NULL;
	}

	if (nvsurf->stream) {
		if (!cuda_error_check(enc, cu->cuStreamDestroy(nvsurf->stream), __FUNCTION__,
				      "cuStreamDestroy(input surface)"))
			return;
		nvsurf->stream = NULL;
	}

	if (nvsurf->tex) {
		if (!cuda_error_check(enc, cu->cuArrayDestroy(nvsurf->tex), __FUNCTION__,
				      "cuArrayDestroy(input surface)"))
			return;
		nvsurf->tex = NULL;
	}
	nvsurf->iterative_busy = false;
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

void cuda_free_recon_surfaces(struct nvenc_data *enc)
{
	if (!enc || !enc->recon_surfaces.num)
		return;

	const bool can_free_device_memory =
		enc->cu_ctx && cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__, "cuCtxPushCurrent");

	for (size_t i = 0; i < enc->recon_surfaces.num; i++) {
		struct nv_cuda_recon_surface *surface = &enc->recon_surfaces.array[i];

		if (enc->session) {
			/* Do not free backing memory until both NVENC operations have
			 * succeeded. The post-session cleanup pass retries CUDA release. */
			if (surface->mapped_res) {
				NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, surface->mapped_res);
				if (NV_FAILED(status)) {
					nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnmapInputResource(recon destroy)");
					continue;
				}
				surface->mapped_res = NULL;
			}

			if (surface->res) {
				NVENCSTATUS status = nv.nvEncUnregisterResource(enc->session, surface->res);
				if (NV_FAILED(status)) {
					nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnregisterResource(recon destroy)");
					continue;
				}
				surface->res = NULL;
			}
		} else {
			/* NvEncDestroyEncoder has dropped registrations which could not
			 * be explicitly removed before session teardown. */
			surface->mapped_res = NULL;
			surface->res = NULL;
		}

		if (surface->ptr && can_free_device_memory) {
			if (!cuda_error_check(enc, cu->cuMemFree(surface->ptr), __FUNCTION__, "cuMemFree(recon destroy)"))
				error("Failed to free CUDA reconstructed-frame allocation; CUDA context destruction will reclaim it.");
			else
				surface->ptr = 0;
		}
	}

	if (can_free_device_memory &&
	    !cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		error("Failed to restore the previous CUDA context while releasing reconstructed-frame surfaces.");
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

void cuda_free_surfaces(struct nvenc_data *enc)
{
	if (!enc || !enc->cu_ctx || !enc->surfaces.num)
		return;

	if (!cuda_error_check(enc, cu->cuCtxPushCurrent(enc->cu_ctx), __FUNCTION__, "cuCtxPushCurrent"))
		return;

	for (size_t i = 0; i < enc->surfaces.num; i++)
		cuda_surface_free(enc, &enc->surfaces.array[i]);

	cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent");
}

/* ------------------------------------------------------------------------- */
/* Actual encoding stuff                                                     */

static bool cuda_register_frame_memory(struct nvenc_data *enc, const struct encoder_frame *frame,
				      bool *temporary_registration)
{
	if (!frame->data[0] || !temporary_registration)
		return false;

	*temporary_registration = false;
	const uintptr_t base = (uintptr_t)frame->data[0];
	const size_t plane_count = enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV444 ? 3 : 2;
	size_t required_size = 0;

	for (size_t i = 0; i < plane_count; i++) {
		if (!frame->data[i] || (uintptr_t)frame->data[i] < base || !frame->linesize[i])
			return false;

		const size_t plane_height =
			(enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV444 || i == 0) ? enc->cy : enc->cy / 2;
		if (!plane_height || frame->linesize[i] > SIZE_MAX / plane_height)
			return false;

		const size_t plane_size = (size_t)frame->linesize[i] * plane_height;
		const uintptr_t plane_offset = (uintptr_t)frame->data[i] - base;
		if (plane_offset > SIZE_MAX - plane_size)
			return false;

		const size_t plane_end = (size_t)plane_offset + plane_size;
		if (plane_end > required_size)
			required_size = plane_end;
	}

	for (size_t i = 0; i < enc->host_registrations.num; i++) {
		struct nvenc_host_registration *registration = &enc->host_registrations.array[i];
		if (registration->ptr != frame->data[0])
			continue;
		if (registration->size >= required_size)
			return true;

		/* The format and dimensions are fixed for an encoder session. A
		 * larger range at the same address therefore indicates an unexpected
		 * buffer-layout change; do not try overlapping registrations. */
		error("Input frame allocation changed size at a previously registered address.");
		return false;
	}

	if (enc->host_registrations.num >= enc->host_registration_limit) {
		error("Input frame registration pool exceeded its bounded capacity (%u).",
		      enc->host_registration_limit);
		return false;
	}

	if (!cuda_error_check(enc, cu->cuMemHostRegister(frame->data[0], required_size, 0), __FUNCTION__,
			      "cuMemHostRegister(cached frame)"))
		return false;

	struct nvenc_host_registration registration = {frame->data[0], required_size};
	da_push_back(enc->host_registrations, &registration);
	return true;
}

static inline bool copy_frame(struct nvenc_data *enc, struct encoder_frame *frame, struct nv_cuda_surface *surf)
{
	bool success = true;
	size_t height = enc->cy;
	size_t width = enc->cx;
	CUDA_MEMCPY2D m = {0};

	m.srcMemoryType = CU_MEMORYTYPE_HOST;
	m.dstMemoryType = CU_MEMORYTYPE_ARRAY;
	m.dstArray = surf->tex;
	m.WidthInBytes = width;
	m.Height = height;

	CU_FAILED(cu->cuCtxPushCurrent(enc->cu_ctx))
	bool temporary_registration = false;
	if (!cuda_register_frame_memory(enc, frame, &temporary_registration)) {
		success = false;
		goto unmap;
	}

	if (enc->surface_format == NV_ENC_BUFFER_FORMAT_NV12) {
		m.srcPitch = frame->linesize[0];
		m.srcHost = frame->data[0];
		CU_CHECK(cu->cuMemcpy2D(&m))

		m.srcPitch = frame->linesize[1];
		m.srcHost = frame->data[1];
		m.dstY += height;
		m.Height /= 2;
		CU_CHECK(cu->cuMemcpy2D(&m))
	} else if (enc->surface_format == NV_ENC_BUFFER_FORMAT_YUV420_10BIT) {
		// P010 lines are double the size (16 bit per pixel)
		m.WidthInBytes *= 2;

		m.srcPitch = frame->linesize[0];
		m.srcHost = frame->data[0];
		CU_CHECK(cu->cuMemcpy2D(&m))

		m.srcPitch = frame->linesize[1];
		m.srcHost = frame->data[1];
		m.dstY += height;
		m.Height /= 2;
		CU_CHECK(cu->cuMemcpy2D(&m))
	} else { // I444
		m.srcPitch = frame->linesize[0];
		m.srcHost = frame->data[0];
		CU_CHECK(cu->cuMemcpy2D(&m))

		m.srcPitch = frame->linesize[1];
		m.srcHost = frame->data[1];
		m.dstY += height;
		CU_CHECK(cu->cuMemcpy2D(&m))

		m.srcPitch = frame->linesize[2];
		m.srcHost = frame->data[2];
		m.dstY += height;
		CU_CHECK(cu->cuMemcpy2D(&m))
	}

unmap:
	if (temporary_registration &&
	    !cuda_error_check(enc, cu->cuMemHostUnregister(frame->data[0]), __FUNCTION__,
			      "cuMemHostUnregister(frame)"))
		success = false;

	if (!cuda_error_check(enc, cu->cuCtxPopCurrent(NULL), __FUNCTION__, "cuCtxPopCurrent"))
		success = false;

	return success;
}

bool cuda_encode(void *data, struct encoder_frame *frame, struct encoder_packet *packet, bool *received_packet)
{
	struct nvenc_data *enc = data;
	struct nv_cuda_surface *surf = NULL;
	size_t input_surface_index = SIZE_MAX;

	if (enc->iterative_enabled) {
		if (!enc->surfaces.num)
			return false;

		for (size_t offset = 0; offset < enc->surfaces.num; offset++) {
			const size_t index = (enc->iterative_next_surface + offset) % enc->surfaces.num;
			if (enc->surfaces.array[index].iterative_busy)
				continue;

			surf = &enc->surfaces.array[index];
			surf->iterative_busy = true;
			enc->iterative_next_surface = (index + 1) % enc->surfaces.num;
			break;
		}
		if (!surf) {
			error("No free CUDA input surface is available for iterative encoding.");
			return false;
		}
	} else {
		if (!nvenc_acquire_input_slot(enc, &input_surface_index))
			return true;
		surf = &enc->surfaces.array[input_surface_index];
	}

	if (!copy_frame(enc, frame, surf)) {
		if (enc->iterative_enabled)
			surf->iterative_busy = false;
		else
			nvenc_release_input_slot(enc, input_surface_index);
		return false;
	}

	if (enc->iterative_enabled) {
		NV_ENC_MAP_INPUT_RESOURCE map = {NV_ENC_MAP_INPUT_RESOURCE_VER};
		map.registeredResource = surf->res;
		map.mappedBufferFmt = enc->surface_format;
		if (NV_FAILED(nv.nvEncMapInputResource(enc->session, &map))) {
			surf->iterative_busy = false;
			return false;
		}
		surf->mapped_res = map.mappedResource;

		const bool success = nvenc_encode_iterative(enc, frame, surf, packet, received_packet);
		if (!surf->mapped_res)
			surf->iterative_busy = false;
		return success;
	}

	return nvenc_queue_input(enc, input_surface_index, frame->pts, packet, received_packet);
}
