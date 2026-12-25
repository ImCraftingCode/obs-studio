#include "nvenc-internal.h"
#include "nvenc-helpers.h"
#include "nvenc-d3d11-ownership.h"

#include <util/platform.h>
#include <media-io/video-io.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <d3d11_4.h>

static void d3d11_report_keyed_mutex_failure(struct nvenc_data *enc, const char *operation, HRESULT hr);

static void d3d11_report_keyed_mutex_failure(struct nvenc_data *enc, const char *operation, HRESULT hr);

/*
 * NVENC implementation using Direct3D 11 context and textures
 */

/* ------------------------------------------------------------------------- */
/* D3D11 Context/Device management                                           */

bool d3d11_init(struct nvenc_data *enc, obs_data_t *settings)
{
	UNUSED_PARAMETER(settings);

	const char *force_copy_env = getenv("OBS_NVENC_FORCE_COPY_INPUT");
	enc->force_copy_shared_input = force_copy_env && strcmp(force_copy_env, "1") == 0;
	if (enc->force_copy_shared_input)
		info("Diagnostic override OBS_NVENC_FORCE_COPY_INPUT=1: bypassing direct NVENC shared-texture registration.");

	/*
	 * The libobs dispatcher and NVENC must use the same D3D11 device for
	 * lane-texture keyed-mutex ownership. A second device on the same adapter
	 * can open the resource and pass its own mutex probe, yet fail to observe
	 * the dispatcher's next hand-off on affected drivers.
	 *
	 * libobs returns an AddRef'd device that remains valid until this backend
	 * releases it. Its immediate context is already multithread protected by
	 * the dispatcher before the device is exposed.
	 */
	ID3D11Device *device = (ID3D11Device *)obs_encoder_get_gpu_d3d11_device(enc->encoder);
	if (!device) {
		error("The libobs GPU dispatcher D3D11 device is unavailable for NVENC.");
		return false;
	}

	ID3D11DeviceContext *context = NULL;
	device->lpVtbl->GetImmediateContext(device, &context);
	if (!context) {
		device->lpVtbl->Release(device);
		error("The shared GPU dispatcher device did not provide an immediate context.");
		return false;
	}

	ID3D11Multithread *multithread = NULL;
	HRESULT hr = context->lpVtbl->QueryInterface(context, &IID_ID3D11Multithread, (void **)&multithread);
	if (FAILED(hr) || !multithread) {
		if (multithread)
			multithread->lpVtbl->Release(multithread);
		context->lpVtbl->Release(context);
		device->lpVtbl->Release(device);
		if (FAILED(hr))
			error_hr("Failed to query shared D3D11 multithread protection");
		else
			error("Shared D3D11 multithread protection query returned no interface");
		return false;
	}

	multithread->lpVtbl->SetMultithreadProtected(multithread, TRUE);
	const BOOL multithread_protected = multithread->lpVtbl->GetMultithreadProtected(multithread);
	multithread->lpVtbl->Release(multithread);
	if (!multithread_protected) {
		context->lpVtbl->Release(context);
		device->lpVtbl->Release(device);
		error("Shared D3D11 immediate-context multithread protection could not be verified");
		return false;
	}

	info("Using libobs GPU dispatcher D3D11 device for NVENC (device=%p context=%p); keyed-mutex hand-offs share one device.",
	     (void *)device, (void *)context);
	enc->device = device;
	enc->context = context;
	return true;
}

bool d3d11_release_input_textures(struct nvenc_data *enc)
{
	if (!enc)
		return false;

	/*
	 * Both the callback lane and NVENC workers have stopped before cleanup.
	 * A zero lease_id means libobs no longer owns this texture; mapped_res and
	 * keyed_mutex_acquired independently describe driver ownership. Retry each
	 * transition rather than treating busy as an un-recoverable aggregate flag.
	 */
	for (size_t i = 0; i < enc->input_textures.num; i++) {
		struct handle_tex *input = &enc->input_textures.array[i];
		if (input->lease_id || input->pending_lease_id) {
			error("Shared D3D11 input texture %zu still has a core lease during cleanup "
			      "(external=%llu, copy=%llu).", i,
			      (unsigned long long)input->lease_id, (unsigned long long)input->pending_lease_id);
			return false;
		}

		if (input->mapped_res) {
			if (enc->session) {
				NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, input->mapped_res);
				if (NV_FAILED(status)) {
					nv_failed(enc->encoder, status, __FUNCTION__,
						  "nvEncUnmapInputResource(shared D3D11 cleanup retry)");
					return false;
				}
			}
			input->mapped_res = NULL;
		}

		if (input->keyed_mutex_acquired) {
			if (!input->km) {
				error("Shared D3D11 input texture %zu has keyed-mutex ownership but no mutex reference.", i);
				return false;
			}
			const HRESULT hr = input->km->lpVtbl->ReleaseSync(input->km, input->next_key);
			if (hr != S_OK) {
				d3d11_report_keyed_mutex_failure(enc, "ReleaseSync during external-input cleanup", hr);
				return false;
			}
			input->keyed_mutex_acquired = false;
		}
		input->busy = false;
	}

	for (size_t i = 0; i < enc->input_textures.num; i++) {
		struct handle_tex *input = &enc->input_textures.array[i];
		if (input->res) {
			if (!enc->session) {
				/* DestroyEncoder released all registrations after a failed drain. */
				input->res = NULL;
			} else {
				NVENCSTATUS status = nv.nvEncUnregisterResource(enc->session, input->res);
				if (NV_FAILED(status)) {
					nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnregisterResource(shared D3D11)");
					return false;
				}
				input->res = NULL;
			}
		}
		if (input->tex) {
			input->tex->lpVtbl->Release(input->tex);
			input->tex = NULL;
		}
		if (input->km) {
			input->km->lpVtbl->Release(input->km);
			input->km = NULL;
		}
		input->handle = GS_INVALID_HANDLE;
		input->lease_id = 0;
		input->pending_lease_next_key = 0;
	}
	da_clear(enc->input_textures);
	return true;
}

bool d3d11_free(struct nvenc_data *enc)
{
	if (!enc || !d3d11_release_input_textures(enc))
		return false;

	if (enc->context) {
		enc->context->lpVtbl->Release(enc->context);
		enc->context = NULL;
	}
	if (enc->device) {
		enc->device->lpVtbl->Release(enc->device);
		enc->device = NULL;
	}
	return true;
}

/* ------------------------------------------------------------------------- */
/* D3D11 Surface management                                                  */

static bool d3d11_texture_init(struct nvenc_data *enc, struct nv_texture *nvtex)
{
	video_t *video = obs_encoder_video(enc->encoder);
	const struct video_output_info *video_info = video ? video_output_get_info(video) : NULL;
	const bool p010 = video_info && video_info->format == VIDEO_FORMAT_P010;

	D3D11_TEXTURE2D_DESC desc = {0};
	desc.Width = enc->cx;
	desc.Height = enc->cy;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET;

	ID3D11Device *const device = enc->device;
	ID3D11Texture2D *tex;
	HRESULT hr = device->lpVtbl->CreateTexture2D(device, &desc, NULL, &tex);
	if (FAILED(hr)) {
		error_hr("Failed to create texture");
		return false;
	}

	/* Keep the DXGI default eviction priority so foreground GPU workloads can reclaim residency. */

	NV_ENC_REGISTER_RESOURCE res = {NV_ENC_REGISTER_RESOURCE_VER};
	res.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
	res.resourceToRegister = tex;
	res.width = enc->cx;
	res.height = enc->cy;
	res.bufferFormat = p010 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;

	if (NV_FAILED(nv.nvEncRegisterResource(enc->session, &res))) {
		tex->lpVtbl->Release(tex);
		return false;
	}

	nvtex->res = res.registeredResource;
	nvtex->tex = tex;
	nvtex->mapped_res = NULL;
	return true;
}

bool d3d11_init_textures(struct nvenc_data *enc)
{
	/* A lane can rotate through the bounded shared surface pool. Reserve the
	 * full maximum up front so completion workers retain stable array indices. */
	da_reserve(enc->input_textures, 64);
	da_reserve(enc->textures, enc->input_surface_count);
	for (uint32_t i = 0; i < enc->input_surface_count; i++) {
		struct nv_texture texture = {0};
		if (!d3d11_texture_init(enc, &texture))
			return false;
		da_push_back(enc->textures, &texture);
	}

	/*
	 * A bounded queue of unregistered copies absorbs transient NVENC surface
	 * saturation. These copies remain owned until the submission worker has
	 * promoted them into a registered input texture.
	 */
	if (!enc->iterative_enabled) {
		video_t *video = obs_encoder_video(enc->encoder);
	const struct video_output_info *video_info = video ? video_output_get_info(video) : NULL;
	const bool p010 = video_info && video_info->format == VIDEO_FORMAT_P010;
		const uint64_t pixels = (uint64_t)enc->cx * (uint64_t)enc->cy;
		const uint64_t bytes_per_pixel_x2 = p010 ? 6ULL : 3ULL;
		if (pixels > UINT64_MAX / bytes_per_pixel_x2)
			return false;
		const uint64_t frame_bytes = (pixels * bytes_per_pixel_x2) / 2ULL;
		if (!frame_bytes)
			return false;

		const uint64_t budget_bytes = 64ULL * 1024ULL * 1024ULL;
		uint64_t pending_count = budget_bytes / frame_bytes;
		if (!pending_count)
			pending_count = 1;
		if (pending_count > 2)
			pending_count = 2;
		enc->pending_texture_count = (uint32_t)pending_count;
		/* Each direct surface and deferred texture can own one queued request.
		 * Preallocate their combined bounded maximum so the shared OBS GPU
		 * encode worker never grows this queue during a frame callback. */
		da_reserve(enc->submit_queue,
			   (size_t)enc->input_surface_count + (size_t)enc->pending_texture_count);
		da_reserve(enc->pending_textures, enc->pending_texture_count);

		for (uint32_t i = 0; i < enc->pending_texture_count; i++) {
			D3D11_TEXTURE2D_DESC desc = {0};
			desc.Width = enc->cx;
			desc.Height = enc->cy;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;

			ID3D11Texture2D *texture = NULL;
			HRESULT hr = enc->device->lpVtbl->CreateTexture2D(enc->device, &desc, NULL, &texture);
			if (FAILED(hr) || !texture) {
				if (texture)
					texture->lpVtbl->Release(texture);
				if (FAILED(hr))
					error_hr("Failed to create deferred NVENC input texture");
				else
					error("D3D11 returned no deferred NVENC input texture");
				return false;
			}

			/* Keep deferred fallback copies at the DXGI default eviction priority. */
			struct nv_pending_texture pending = {.tex = texture};
			da_push_back(enc->pending_textures, &pending);
		}
	}

	return true;
}

static bool d3d11_texture_free(struct nvenc_data *enc, struct nv_texture *nvtex)
{
	if (!enc || !nvtex)
		return false;
	if (enc->session && nvtex->res) {
		if (nvtex->mapped_res) {
			NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, nvtex->mapped_res);
			if (NV_FAILED(status)) {
				nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnmapInputResource");
				return false;
			}
			nvtex->mapped_res = NULL;
		}
		NVENCSTATUS status = nv.nvEncUnregisterResource(enc->session, nvtex->res);
		if (NV_FAILED(status)) {
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnregisterResource");
			return false;
		}
		nvtex->res = NULL;
	} else if (!enc->session) {
		nvtex->res = NULL;
		nvtex->mapped_res = NULL;
	} else if (nvtex->mapped_res) {
		return false;
	}
	if (nvtex->tex) {
		nvtex->tex->lpVtbl->Release(nvtex->tex);
		nvtex->tex = NULL;
	}
	return true;
}

bool d3d11_free_textures(struct nvenc_data *enc)
{
	if (!enc)
		return false;
	bool success = true;
	for (size_t i = 0; i < enc->textures.num; i++)
		if (!d3d11_texture_free(enc, &enc->textures.array[i]))
			success = false;

	/* The submission worker must be joined before deferred resources are released. */
	for (size_t i = 0; i < enc->pending_textures.num; i++) {
		struct nv_pending_texture *pending = &enc->pending_textures.array[i];
		if (pending->busy) {
			error("Deferred D3D11 input texture %zu is still owned during encoder teardown.", i);
			success = false;
			continue;
		}
		if (pending->tex) {
			pending->tex->lpVtbl->Release(pending->tex);
			pending->tex = NULL;
		}
	}
	return success;
}

/* ------------------------------------------------------------------------- */
/* Actual encoding stuff                                                     */

static void d3d11_report_keyed_mutex_failure(struct nvenc_data *enc, const char *operation, HRESULT hr);

static ID3D11Texture2D *get_tex_from_handle(struct nvenc_data *enc, const struct encoder_texture *texture,
					     IDXGIKeyedMutex **km_out, size_t *index_out)
{
	if (!enc || !texture || texture->handle == GS_INVALID_HANDLE)
		return NULL;

	const uint32_t handle = texture->handle;
	ID3D11Texture2D *native_texture = (ID3D11Texture2D *)texture->d3d11_texture;
	IDXGIKeyedMutex *native_mutex = (IDXGIKeyedMutex *)texture->d3d11_keyed_mutex;
	if (!!native_texture != !!native_mutex) {
		error("libobs supplied an incomplete native D3D11 texture/mutex interface pair.");
		return NULL;
	}

	for (size_t i = 0; i < enc->input_textures.num; i++) {
		struct handle_tex *ht = &enc->input_textures.array[i];
		if (ht->handle == handle) {
			/*
			 * A handle maps to one stable lane surface for the lifetime of the
			 * video mix. Refuse to silently swap the resource or mutex interface
			 * underneath an NVENC registration.
			 */
			if ((native_texture && ht->tex != native_texture) || (native_mutex && ht->km != native_mutex)) {
				error("Native D3D11 interface identity changed for cached shared handle 0x%08lX.",
				      (unsigned long)handle);
				return NULL;
			}
			*km_out = ht->km;
			if (index_out)
				*index_out = i;
			return ht->tex;
		}
	}

	ID3D11Texture2D *input_tex = native_texture;
	IDXGIKeyedMutex *km = native_mutex;
	const bool using_libobs_interfaces = input_tex && km;
	if (using_libobs_interfaces) {
		/*
		 * Use the exact resource and keyed-mutex interfaces already opened by
		 * the dispatcher. Independently reopening the shared handle from the
		 * same ID3D11Device gave NVENC a second interface pair for one surface.
		 */
		input_tex->lpVtbl->AddRef(input_tex);
		km->lpVtbl->AddRef(km);
	} else {
		/*
		 * Compatibility fallback for legacy texture callbacks that only carry
		 * a shared handle. The PR3 async NVENC path receives the native pair.
		 */
		HRESULT hr = enc->device->lpVtbl->OpenSharedResource(
			enc->device, (HANDLE)(uintptr_t)handle, &IID_ID3D11Texture2D, (void **)&input_tex);
		if (FAILED(hr) || !input_tex) {
			if (input_tex)
				input_tex->lpVtbl->Release(input_tex);
			error_hr("OpenSharedResource failed");
			return NULL;
		}

		hr = input_tex->lpVtbl->QueryInterface(input_tex, &IID_IDXGIKeyedMutex, (void **)&km);
		if (FAILED(hr) || !km) {
			if (km)
				km->lpVtbl->Release(km);
			input_tex->lpVtbl->Release(input_tex);
			error_hr("QueryInterface(IDXGIKeyedMutex) failed");
			return NULL;
		}
	}

	/* Do not pin shared OBS lane textures ahead of the game or other GPU workloads. */
	*km_out = km;

	struct handle_tex new_ht = {.handle = handle, .tex = input_tex, .km = km};
	da_push_back(enc->input_textures, &new_ht);
	if (index_out)
		*index_out = enc->input_textures.num - 1;
	blog(LOG_INFO,
	     "NVENC retained D3D11 resource interfaces: source=%s handle=0x%08lX texture=%p keyed_mutex=%p.",
	     using_libobs_interfaces ? "libobs-native" : "shared-handle-fallback",
	     (unsigned long)handle, (void *)input_tex, (void *)km);
	return input_tex;
}

bool d3d11_register_external_input(struct nvenc_data *enc, size_t external_texture_index)
{
	if (!enc || external_texture_index >= enc->input_textures.num || !enc->session)
		return false;

	struct handle_tex *input = &enc->input_textures.array[external_texture_index];
	if (input->res)
		return true;
	if (!input->tex)
		return false;

	D3D11_TEXTURE2D_DESC desc = {0};
	input->tex->lpVtbl->GetDesc(input->tex, &desc);
	video_t *video = obs_encoder_video(enc->encoder);
	const struct video_output_info *video_info = video ? video_output_get_info(video) : NULL;
	if (!video_info) {
		if (!input->registration_diagnostic_logged) {
			blog(LOG_WARNING, "NVENC direct D3D11 input unavailable for texture %zu: encoder video info is missing.",
			     external_texture_index);
			input->registration_diagnostic_logged = true;
		}
		return false;
	}
	const bool p010 = video_info->format == VIDEO_FORMAT_P010;
	if (video_info->format != VIDEO_FORMAT_NV12 && !p010) {
		if (!input->registration_diagnostic_logged) {
			blog(LOG_INFO,
			     "NVENC direct D3D11 input unavailable for texture %zu: OBS mix format=%d is not NV12/P010.",
			     external_texture_index, video_info->format);
			input->registration_diagnostic_logged = true;
		}
		return false;
	}
	const DXGI_FORMAT expected_format = p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
	if (desc.Width != enc->cx || desc.Height != enc->cy || desc.Format != expected_format ||
	    desc.SampleDesc.Count != 1) {
		if (!input->registration_diagnostic_logged) {
			blog(LOG_INFO,
			     "NVENC direct D3D11 input rejected; selecting copy fallback: texture=%zu handle=0x%08lX "
			     "actual=%ux%u format=%u samples=%u expected=%ux%u format=%u.",
			     external_texture_index, (unsigned long)input->handle, desc.Width, desc.Height,
			     (unsigned int)desc.Format, desc.SampleDesc.Count, enc->cx, enc->cy,
			     (unsigned int)expected_format);
			input->registration_diagnostic_logged = true;
		}
		return false;
	}

	NV_ENC_REGISTER_RESOURCE registration = {NV_ENC_REGISTER_RESOURCE_VER};
	registration.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
	registration.resourceToRegister = input->tex;
	registration.width = enc->cx;
	registration.height = enc->cy;
	registration.bufferFormat = p010 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;
	NVENCSTATUS status = nv.nvEncRegisterResource(enc->session, &registration);
	if (NV_FAILED(status)) {
		if (!input->registration_diagnostic_logged) {
			blog(LOG_WARNING,
			     "NVENC direct D3D11 input registration failed for texture %zu; selecting copy fallback (status=%d).",
			     external_texture_index, (int)status);
			input->registration_diagnostic_logged = true;
		}
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncRegisterResource(shared D3D11 input)");
		return false;
	}

	input->res = registration.registeredResource;
	input->mapped_res = NULL;
	if (!input->registration_diagnostic_logged) {
		blog(LOG_INFO,
		     "NVENC direct D3D11 input registered: texture=%zu handle=0x%08lX size=%ux%u format=%u.",
		     external_texture_index, (unsigned long)input->handle, desc.Width, desc.Height,
		     (unsigned int)desc.Format);
		input->registration_diagnostic_logged = true;
	}
	return true;
}

bool d3d11_map_external_input(struct nvenc_data *enc, size_t external_texture_index)
{
	if (!enc || external_texture_index >= enc->input_textures.num)
		return false;

	struct handle_tex *input = &enc->input_textures.array[external_texture_index];
	if (!input->res)
		return false;
	if (input->mapped_res)
		return true;

	NV_ENC_MAP_INPUT_RESOURCE map = {NV_ENC_MAP_INPUT_RESOURCE_VER};
	map.registeredResource = input->res;
	NVENCSTATUS status = nv.nvEncMapInputResource(enc->session, &map);
	if (NV_FAILED(status)) {
		nv_failed(enc->encoder, status, __FUNCTION__, "nvEncMapInputResource(shared D3D11 input)");
		return false;
	}
	input->mapped_res = map.mappedResource;
	return input->mapped_res != NULL;
}

static bool d3d11_return_keyed_mutex(struct nvenc_data *enc, size_t external_texture_index,
					 IDXGIKeyedMutex *mutex, uint64_t next_key, const char *operation)
{
	if (!enc || !mutex || external_texture_index >= enc->input_textures.num)
		return false;

	/*
	 * Hold output_mutex across ReleaseSync and the state update. A new lane
	 * callback can acquire the returned key immediately, but it cannot publish
	 * its next_key/keyed_mutex_acquired state until this transition completes.
	 */
	pthread_mutex_lock(&enc->output_mutex);
	struct handle_tex *input = &enc->input_textures.array[external_texture_index];
	const bool trace = input->diagnostic_callbacks <= 2;
	if (input->km != mutex || input->next_key != next_key) {
		if (trace) {
			blog(LOG_WARNING,
			     "NVENC D3D11 keyed-mutex return state mismatch: texture=%zu lease=%llu requested_key=%llu "
			     "stored_key=%llu mutex_matches=%s acquired=%s operation='%s'.",
			     external_texture_index, (unsigned long long)input->lease_id,
			     (unsigned long long)next_key, (unsigned long long)input->next_key,
			     input->km == mutex ? "true" : "false",
			     input->keyed_mutex_acquired ? "true" : "false", operation);
		}
		pthread_mutex_unlock(&enc->output_mutex);
		return false;
	}
	if (!input->keyed_mutex_acquired) {
		if (trace) {
			blog(LOG_INFO,
			     "NVENC D3D11 keyed-mutex return skipped: texture=%zu lease=%llu key=%llu was already marked released "
			     "(operation='%s').",
			     external_texture_index, (unsigned long long)input->lease_id,
			     (unsigned long long)next_key, operation);
		}
		pthread_mutex_unlock(&enc->output_mutex);
		return true;
	}

	const HRESULT hr = mutex->lpVtbl->ReleaseSync(mutex, next_key);
	if (hr == S_OK)
		input->keyed_mutex_acquired = false;

	if (trace) {
		blog(hr == S_OK ? LOG_INFO : LOG_ERROR,
		     "NVENC D3D11 keyed-mutex ReleaseSync: texture=%zu lease=%llu key=%llu result=0x%08lX "
		     "operation='%s'.",
		     external_texture_index, (unsigned long long)input->lease_id, (unsigned long long)next_key,
		     (unsigned long)hr, operation);
	}
	pthread_mutex_unlock(&enc->output_mutex);

	if (hr != S_OK) {
		d3d11_report_keyed_mutex_failure(enc, operation, hr);
		return false;
	}
	return true;
}


bool d3d11_cancel_external_input(struct nvenc_data *enc, size_t external_texture_index, bool reusable,
				 struct nvenc_frame_telemetry *telemetry)
{
	if (!enc || external_texture_index >= enc->input_textures.num)
		return false;

	/*
	 * Snapshot the outstanding lease before returning keyed-mutex ownership.
	 * Another callback may acquire the new key as soon as ReleaseSync succeeds;
	 * it must not overwrite the lease ID/key being completed here.
	 */
	pthread_mutex_lock(&enc->output_mutex);
	struct handle_tex *input = &enc->input_textures.array[external_texture_index];
	if (!input->busy || !input->lease_id) {
		pthread_mutex_unlock(&enc->output_mutex);
		return false;
	}
	const uint64_t lease_id = input->lease_id;
	const uint64_t next_key = input->next_key;
	void *mapped_res = input->mapped_res;
	IDXGIKeyedMutex *mutex = input->km;
	const bool trace = input->diagnostic_callbacks <= 2;
	pthread_mutex_unlock(&enc->output_mutex);

	bool ownership_returned = true;
	if (mapped_res) {
		if (enc->session) {
			const uint64_t unmap_start_ns = telemetry ? os_gettime_ns() : 0;
			NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, mapped_res);
			if (telemetry)
				telemetry->d3d11_input_unmap_ns = os_gettime_ns() - unmap_start_ns;
			if (NV_FAILED(status)) {
				nv_failed(enc->encoder, status, __FUNCTION__,
					  "nvEncUnmapInputResource(shared D3D11 cancel)");
				ownership_returned = false;
			} else {
				pthread_mutex_lock(&enc->output_mutex);
				if (input->mapped_res == mapped_res)
					input->mapped_res = NULL;
				pthread_mutex_unlock(&enc->output_mutex);
			}
		} else {
			/* DestroyEncoder invalidates any remaining NVENC map. */
			pthread_mutex_lock(&enc->output_mutex);
			if (input->mapped_res == mapped_res)
				input->mapped_res = NULL;
			pthread_mutex_unlock(&enc->output_mutex);
		}
	}

	if (ownership_returned && mutex) {
		const uint64_t mutex_release_start_ns = telemetry ? os_gettime_ns() : 0;
		const bool mutex_released = d3d11_return_keyed_mutex(
			enc, external_texture_index, mutex, next_key,
			"ReleaseSync returning external input ownership");
		if (telemetry)
			telemetry->keyed_mutex_release_ns = os_gettime_ns() - mutex_release_start_ns;
		if (!mutex_released)
			ownership_returned = false;
	}

	pthread_mutex_lock(&enc->output_mutex);
	if (input->mapped_res || input->keyed_mutex_acquired)
		ownership_returned = false;
	if (!ownership_returned)
		reusable = false;

	if (ownership_returned) {
		input->busy = false;
		if (input->lease_id == lease_id)
			input->lease_id = 0;
		pthread_cond_broadcast(&enc->output_cond);
	}
	pthread_mutex_unlock(&enc->output_mutex);

	if (trace) {
		blog(ownership_returned ? LOG_INFO : LOG_WARNING,
		     "NVENC D3D11 input completion: texture=%zu lease=%llu next_key=%llu mapped_before=%s "
		     "ownership_returned=%s reusable=%s.",
		     external_texture_index, (unsigned long long)lease_id, (unsigned long long)next_key,
		     mapped_res ? "true" : "false", ownership_returned ? "true" : "false",
		     reusable ? "true" : "false");
	}
	const uint64_t lease_release_start_ns = telemetry ? os_gettime_ns() : 0;
	const bool released = obs_encoder_release_gpu_texture(enc->encoder, lease_id, next_key, reusable);
	if (telemetry)
		telemetry->gpu_texture_lease_release_ns = os_gettime_ns() - lease_release_start_ns;
	if (trace) {
		blog(released ? LOG_INFO : LOG_ERROR,
		     "libobs GPU texture lease completion: texture=%zu lease=%llu next_key=%llu reusable=%s result=%s.",
		     external_texture_index, (unsigned long long)lease_id, (unsigned long long)next_key,
		     reusable ? "true" : "false", released ? "true" : "false");
	}
	if (!released) {
		if (ownership_returned) {
			pthread_mutex_lock(&enc->output_mutex);
			input->busy = true;
			if (!input->lease_id)
				input->lease_id = lease_id;
			pthread_mutex_unlock(&enc->output_mutex);
		}
		error("Could not complete libobs texture lease %llu during NVENC input cancellation.",
		      (unsigned long long)lease_id);
		return false;
	}

	if (!reusable) {
		pthread_mutex_lock(&enc->output_mutex);
		if (input->lease_id == lease_id)
			input->lease_id = 0; /* Core lease is retired; driver state is retryable separately. */
		pthread_mutex_unlock(&enc->output_mutex);
	}
	return reusable;
}


bool d3d11_complete_external_input(struct nvenc_data *enc, size_t external_texture_index,
				   struct nvenc_frame_telemetry *telemetry)
{
	return d3d11_cancel_external_input(enc, external_texture_index, true, telemetry);
}

void d3d11_retire_external_inputs(struct nvenc_data *enc)
{
	if (!enc || !enc->output_sync_initialized)
		return;

	DARRAY(struct nvenc_external_lease) leases;
	da_init(leases);
	pthread_mutex_lock(&enc->output_mutex);
	for (size_t i = 0; i < enc->input_textures.num; i++) {
		struct handle_tex *input = &enc->input_textures.array[i];
		if (input->busy && input->lease_id) {
			struct nvenc_external_lease lease = {.index = i, .lease_id = input->lease_id,
							    .next_key = input->next_key, .copy_path = false};
			da_push_back(leases, &lease);
		}
		if (input->pending_lease_id) {
			struct nvenc_external_lease lease = {.index = i, .lease_id = input->pending_lease_id,
							    .next_key = input->pending_lease_next_key, .copy_path = true};
			da_push_back(leases, &lease);
		}
	}
	pthread_mutex_unlock(&enc->output_mutex);

	for (size_t i = 0; i < leases.num; i++) {
		const struct nvenc_external_lease *lease = &leases.array[i];
		if (!lease->copy_path) {
			/*
			 * The direct NVENC path owns a mapped registration. Its cancellation
			 * routine unmaps, returns the keyed mutex where possible and retires
			 * the core lease as non-reusable.
			 */
			(void)d3d11_cancel_external_input(enc, lease->index, false, NULL);
			continue;
		}

		/*
		 * Iterative/fallback copy submission does not map the source in NVENC.
		 * If ReleaseSync failed before the callback returned, retain this
		 * separate core lease until the abort path retires it. A failed mutex
		 * release leaves keyed_mutex_acquired set for d3d11_release_input_textures
		 * to retry after the workers have joined.
		 */
		if (lease->index >= enc->input_textures.num)
			continue;
		struct handle_tex *input = &enc->input_textures.array[lease->index];
		if (input->keyed_mutex_acquired && input->km)
			(void)d3d11_return_keyed_mutex(enc, lease->index, input->km, input->next_key,
					       "ReleaseSync while retiring copy-path input");

		if (obs_encoder_release_gpu_texture(enc->encoder, lease->lease_id, lease->next_key, false)) {
			pthread_mutex_lock(&enc->output_mutex);
			if (input->pending_lease_id == lease->lease_id) {
				input->pending_lease_id = 0;
				input->pending_lease_next_key = 0;
			}
			pthread_mutex_unlock(&enc->output_mutex);
		} else {
			error("Could not retire copy-path libobs texture lease %llu during NVENC abort.",
			      (unsigned long long)lease->lease_id);
		}
	}
	da_free(leases);
}

/*
 * Only an encoder's isolated lane worker calls this helper. A transient
 * WAIT_TIMEOUT is retried for a bounded interval so temporary keyed-mutex
 * scheduling delays are not confused with resource corruption. The shared
 * dispatcher, render thread and UI never wait here.
 */
static HRESULT d3d11_acquire_keyed_mutex(IDXGIKeyedMutex *mutex, UINT64 key,
						 uint32_t *timeout_count, uint64_t *elapsed_ns)
{
	const uint64_t start_ns = os_gettime_ns();
	const uint64_t maximum_wait_ns = UINT64_C(5000000000);
	const uint32_t maximum_attempts = 100;
	uint32_t attempts = 0;
	uint32_t timeouts = 0;
	HRESULT hr;

	do {
		hr = mutex->lpVtbl->AcquireSync(mutex, key, 50);
		attempts++;
		if (nvenc_d3d11_classify_keyed_mutex_result((uint32_t)hr) !=
		    NVENC_D3D11_KEYED_MUTEX_TIMEOUT)
			break;
		timeouts++;
	} while (nvenc_d3d11_keyed_mutex_retryable((uint32_t)hr, attempts, maximum_attempts) &&
		 os_gettime_ns() - start_ns < maximum_wait_ns);

	if (timeout_count)
		*timeout_count = timeouts;
	if (elapsed_ns)
		*elapsed_ns = os_gettime_ns() - start_ns;
	return hr;
}

static void d3d11_record_timing(struct nvenc_data *enc, uint64_t *total_ns, uint64_t *max_ns,
				 uint64_t *samples, uint64_t *histogram, uint64_t elapsed_ns,
				 uint32_t keyed_mutex_timeouts)
{
	if (!enc || !enc->output_sync_initialized)
		return;

	pthread_mutex_lock(&enc->output_mutex);
	*total_ns += elapsed_ns;
	if (elapsed_ns > *max_ns)
		*max_ns = elapsed_ns;
	(*samples)++;
	nvenc_record_latency_histogram(histogram, elapsed_ns);
	enc->pipeline_stats.keyed_mutex_timeouts += keyed_mutex_timeouts;
	pthread_mutex_unlock(&enc->output_mutex);
}

static void d3d11_report_keyed_mutex_failure(struct nvenc_data *enc, const char *operation, HRESULT hr)
{
	const enum nvenc_d3d11_keyed_mutex_result result =
		nvenc_d3d11_classify_keyed_mutex_result((uint32_t)hr);
	const char *reason;
	HRESULT device_reason = S_OK;

	switch (result) {
	case NVENC_D3D11_KEYED_MUTEX_TIMEOUT:
		reason = "timed out waiting for the expected ownership key";
		break;
	case NVENC_D3D11_KEYED_MUTEX_ABANDONED:
		reason = "the shared texture mutex was abandoned; the texture must be retired";
		break;
	case NVENC_D3D11_KEYED_MUTEX_DEVICE_LOST:
		reason = "the D3D11 device was removed, reset or hung";
		if (enc->device)
			device_reason = enc->device->lpVtbl->GetDeviceRemovedReason(enc->device);
		break;
	default:
		reason = "the keyed-mutex operation failed";
		break;
	}

	char message[512];
	if (device_reason != S_OK) {
		snprintf(message, sizeof(message),
			 "D3D11 keyed mutex %s failed (0x%08lX): %s; GetDeviceRemovedReason=0x%08lX.",
			 operation, (unsigned long)hr, reason, (unsigned long)device_reason);
	} else {
		snprintf(message, sizeof(message), "D3D11 keyed mutex %s failed (0x%08lX): %s.",
			 operation, (unsigned long)hr, reason);
	}
	error("%s", message);
	obs_encoder_set_last_error(enc->encoder, message);
}

bool d3d11_encode(void *data, struct encoder_texture *texture, int64_t pts, uint64_t lock_key, uint64_t *next_key,
		  struct encoder_packet *packet, bool *received_packet, bool *texture_returned, bool *frame_submitted)
{
	struct nvenc_data *enc = data;
	ID3D11DeviceContext *context = enc->context;
	ID3D11Texture2D *input_tex;
	ID3D11Texture2D *output_tex = NULL;
	IDXGIKeyedMutex *km;
	HRESULT hr;
	size_t external_texture_index = SIZE_MAX;
	size_t input_surface_index = SIZE_MAX;
	size_t pending_texture_index = SIZE_MAX;
	bool deferred = false;
	struct nvenc_frame_telemetry frame_telemetry = {0};
	frame_telemetry.pts = pts;
	frame_telemetry.callback_start_ns = os_gettime_ns();

	*texture_returned = false;
	*frame_submitted = false;
	if (texture->handle == GS_INVALID_HANDLE) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		error("Encode failed: bad texture handle");
		*next_key = lock_key;
		return false;
	}

	const uint64_t texture_lookup_start_ns = os_gettime_ns();
	input_tex = get_tex_from_handle(enc, texture, &km, &external_texture_index);
	const uint64_t texture_lookup_ns = os_gettime_ns() - texture_lookup_start_ns;
	d3d11_record_timing(enc, &enc->pipeline_stats.external_texture_lookup_ns_total,
			    &enc->pipeline_stats.external_texture_lookup_ns_max,
			    &enc->pipeline_stats.external_texture_lookup_ns_samples,
			    enc->pipeline_stats.external_texture_lookup_histogram, texture_lookup_ns, 0);
	frame_telemetry.texture_lookup_ns = texture_lookup_ns;
	if (!input_tex) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		*next_key = lock_key;
		return false;
	}

	/*
	 * The fan-out dispatcher publishes a lane frame only after its ReleaseSync
	 * succeeds. The ownership boundary is therefore already established before
	 * this callback is queued; poll rather than letting one encoder worker wait
	 * indefinitely on a broken keyed-mutex handoff.
	 */
	uint32_t keyed_mutex_timeouts = 0;
	uint64_t keyed_mutex_wait_ns = 0;
	hr = d3d11_acquire_keyed_mutex(km, lock_key, &keyed_mutex_timeouts, &keyed_mutex_wait_ns);
	d3d11_record_timing(enc, &enc->pipeline_stats.keyed_mutex_wait_ns_total,
			    &enc->pipeline_stats.keyed_mutex_wait_ns_max,
			    &enc->pipeline_stats.keyed_mutex_wait_ns_samples,
			    enc->pipeline_stats.keyed_mutex_wait_histogram, keyed_mutex_wait_ns,
			    keyed_mutex_timeouts);
	frame_telemetry.keyed_mutex_wait_ns = keyed_mutex_wait_ns;
	if (hr != S_OK) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.keyed_mutex_failures);
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		d3d11_report_keyed_mutex_failure(enc, "AcquireSync", hr);
		*next_key = lock_key;
		return false;
	}

	pthread_mutex_lock(&enc->output_mutex);
	struct handle_tex *source_input = &enc->input_textures.array[external_texture_index];
	if (source_input->diagnostic_callbacks < UINT32_MAX)
		source_input->diagnostic_callbacks++;
	const bool trace = source_input->diagnostic_callbacks <= 2;
	if (trace) {
		blog(LOG_INFO,
		     "NVENC D3D11 lane callback acquired: texture=%zu handle=0x%08lX lease=%llu lock_key=%llu next_key=%llu.",
		     external_texture_index, (unsigned long)source_input->handle,
		     (unsigned long long)texture->lease_id, (unsigned long long)lock_key,
		     (unsigned long long)*next_key);
	}
	source_input->keyed_mutex_acquired = true;
	source_input->next_key = *next_key;
	const uint64_t stale_pending_lease_id = source_input->pending_lease_id;
	const uint64_t stale_pending_next_key = source_input->pending_lease_next_key;
	pthread_mutex_unlock(&enc->output_mutex);

	/*
	 * A previous copy-path callback may have returned its keyed mutex but
	 * failed to retire its core lease. That lease must be retired before this
	 * newly acquired source is admitted. The old and current leases use
	 * different next-key values, so preserve the old key independently.
	 */
	if (stale_pending_lease_id) {
		const bool old_lease_retired =
			obs_encoder_release_gpu_texture(enc->encoder, stale_pending_lease_id, stale_pending_next_key, false);
		if (old_lease_retired) {
			pthread_mutex_lock(&enc->output_mutex);
			if (source_input->pending_lease_id == stale_pending_lease_id) {
				source_input->pending_lease_id = 0;
				source_input->pending_lease_next_key = 0;
			}
			pthread_mutex_unlock(&enc->output_mutex);
		}

		if (d3d11_return_keyed_mutex(enc, external_texture_index, km, *next_key,
					     "ReleaseSync after stale copy-path lease")) {
			*texture_returned = true;
		} else {
			/* The current callback still owns a core lease even though the
			 * old one could not be reconciled. Retire it as non-reusable; the
			 * backend separately retains keyed_mutex_acquired for cleanup. */
			(void)obs_encoder_release_gpu_texture(enc->encoder, texture->lease_id, *next_key, false);
		}
		obs_encoder_signal_failure(enc->encoder);
		return false;
	}

	/*
	 * The lane surface is already a dedicated, format-matched D3D11 texture.
	 * Register it directly with NVENC for ordinary submissions and keep its
	 * keyed-mutex lease until the completion worker has unmapped it. Iterative
	 * encoding deliberately keeps the private-copy path: one source frame is
	 * submitted multiple times while its candidate states are evaluated.
	 */
	bool direct_input_registered = false;
	if (!enc->iterative_enabled && !enc->force_copy_shared_input) {
		const uint64_t registration_start_ns = os_gettime_ns();
		direct_input_registered = d3d11_register_external_input(enc, external_texture_index);
		const uint64_t registration_ns = os_gettime_ns() - registration_start_ns;
		d3d11_record_timing(enc, &enc->pipeline_stats.external_registration_ns_total,
				    &enc->pipeline_stats.external_registration_ns_max,
				    &enc->pipeline_stats.external_registration_ns_samples,
				    enc->pipeline_stats.external_registration_histogram, registration_ns, 0);
		frame_telemetry.external_registration_ns = registration_ns;
	}
	if (direct_input_registered) {
		pthread_mutex_lock(&enc->output_mutex);
		struct handle_tex *input = &enc->input_textures.array[external_texture_index];
		const bool available = !input->busy;
		if (available) {
			input->busy = true;
			input->lease_id = texture->lease_id;
			input->next_key = *next_key;
		}
		pthread_mutex_unlock(&enc->output_mutex);

		if (!available) {
			if (d3d11_return_keyed_mutex(enc, external_texture_index, km, *next_key,
						     "ReleaseSync for duplicate external input"))
				*texture_returned = true;
			return false;
		}

		frame_telemetry.input_route = 1;
		*frame_submitted = nvenc_queue_input_external(enc, external_texture_index, pts, &frame_telemetry,
							       packet, received_packet);
		if (trace) {
			blog(*frame_submitted ? LOG_INFO : LOG_WARNING,
			     "NVENC D3D11 direct-input route: texture=%zu lease=%llu pts=%lld queued=%s.",
			     external_texture_index, (unsigned long long)texture->lease_id, (long long)pts,
			     *frame_submitted ? "true" : "false");
		}
		if (*frame_submitted)
			return true;

		/* Queue admission failed before NVENC retained the resource. Return
		 * the keyed mutex and the core lease as one cancellation transaction. */
		if (d3d11_cancel_external_input(enc, external_texture_index, true, NULL)) {
			*texture_returned = false; /* The asynchronous core lease owns return. */
			return false;
		}
		return false;
	}

	if (!enc->iterative_enabled && !enc->force_copy_shared_input)
		nvenc_stat_increment(enc, &enc->pipeline_stats.direct_registration_fallbacks);
	frame_telemetry.input_route = 2;

	/*
	 * The direct-input path above retains its lease in lease_id. The copy path
	 * uses private NVENC surfaces, so retain the source lease separately until
	 * ReleaseSync succeeds or terminal cleanup retires it.
	 */
	if (trace) {
		blog(LOG_INFO, "NVENC D3D11 copy-fallback route selected: texture=%zu lease=%llu.",
		     external_texture_index, (unsigned long long)texture->lease_id);
	}
	pthread_mutex_lock(&enc->output_mutex);
	struct handle_tex *copy_input = &enc->input_textures.array[external_texture_index];
	copy_input->pending_lease_id = texture->lease_id;
	copy_input->pending_lease_next_key = *next_key;
	pthread_mutex_unlock(&enc->output_mutex);

	/*
	 * Keep the lane texture locked while waiting for an NVENC destination.
	 * This worker is isolated to this encoder lane; the render and UI threads
	 * do not wait here, and the lane's own bounded queue absorbs the transient
	 * backpressure while NVENC returns an input or deferred slot.
	 */
	bool retention_failed = false;
	const uint64_t texture_slot_wait_start_ns = os_gettime_ns();
	if (!nvenc_wait_acquire_texture_slot(enc, &input_surface_index, &pending_texture_index, &retention_failed)) {
		frame_telemetry.texture_slot_wait_ns = os_gettime_ns() - texture_slot_wait_start_ns;
		if (d3d11_return_keyed_mutex(enc, external_texture_index, km, *next_key,
					     "ReleaseSync after NVENC retention wait")) {
			*texture_returned = true;
			pthread_mutex_lock(&enc->output_mutex);
			if (copy_input->pending_lease_id == texture->lease_id) {
				copy_input->pending_lease_id = 0;
				copy_input->pending_lease_next_key = 0;
			}
			pthread_mutex_unlock(&enc->output_mutex);
		} else {
			nvenc_stat_increment(enc, &enc->pipeline_stats.keyed_mutex_failures);
		}
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		if (retention_failed || !*texture_returned)
			obs_encoder_signal_failure(enc->encoder);
		nvenc_poll_packet(enc, packet, received_packet);
		return false;
	}

	frame_telemetry.texture_slot_wait_ns = os_gettime_ns() - texture_slot_wait_start_ns;
	deferred = pending_texture_index != SIZE_MAX;
	output_tex = deferred ? enc->pending_textures.array[pending_texture_index].tex
			      : enc->textures.array[input_surface_index].tex;

	const uint64_t copy_call_start_ns = os_gettime_ns();
	context->lpVtbl->CopyResource(context, (ID3D11Resource *)output_tex, (ID3D11Resource *)input_tex);
	const uint64_t copy_call_ns = os_gettime_ns() - copy_call_start_ns;
	frame_telemetry.d3d11_copy_ns = copy_call_ns;

	if (!d3d11_return_keyed_mutex(enc, external_texture_index, km, *next_key, "ReleaseSync")) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.keyed_mutex_failures);
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		if (input_surface_index != SIZE_MAX)
			nvenc_release_input_slot(enc, input_surface_index);
		if (pending_texture_index != SIZE_MAX)
			nvenc_release_pending_texture_slot(enc, pending_texture_index);
		*next_key = lock_key;
		return false;
	}

	pthread_mutex_lock(&enc->output_mutex);
	if (copy_input->pending_lease_id == texture->lease_id) {
		copy_input->pending_lease_id = 0;
		copy_input->pending_lease_next_key = 0;
	}
	pthread_mutex_unlock(&enc->output_mutex);
	*texture_returned = true;
	const bool queued = deferred
				    ? nvenc_queue_input_deferred(enc, pending_texture_index, pts, &frame_telemetry, packet,
							 received_packet)
				    : nvenc_queue_input(enc, input_surface_index, pts, copy_call_ns, &frame_telemetry, packet,
							received_packet);
	*frame_submitted = queued;
	if (trace) {
		blog(queued ? LOG_INFO : LOG_WARNING,
		     "NVENC D3D11 copy-fallback submission: texture=%zu lease=%llu input_slot=%zu deferred_slot=%zu "
		     "copy_call_us=%llu queued=%s.",
		     external_texture_index, (unsigned long long)texture->lease_id, input_surface_index,
		     pending_texture_index, (unsigned long long)(copy_call_ns / 1000),
		     queued ? "true" : "false");
	}
	if (!queued) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		obs_encoder_set_last_error(enc->encoder, "NVENC could not retain the current frame for submission.");
		obs_encoder_signal_failure(enc->encoder);
	}
	return queued;
}