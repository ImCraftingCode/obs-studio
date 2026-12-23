#include "nvenc-internal.h"
#include "nvenc-helpers.h"

#include <util/platform.h>

#include <d3d11_4.h>

/*
 * NVENC implementation using Direct3D 11 context and textures
 */

/* ------------------------------------------------------------------------- */
/* D3D11 Context/Device management                                           */

static HANDLE get_lib(struct nvenc_data *enc, const char *lib)
{
	HMODULE mod = GetModuleHandleA(lib);
	if (mod)
		return mod;

	mod = LoadLibraryA(lib);
	if (!mod)
		error("Failed to load %s", lib);
	return mod;
}

bool d3d11_init(struct nvenc_data *enc, obs_data_t *settings)
{
	UNUSED_PARAMETER(settings);

	HMODULE d3d11 = get_lib(enc, "D3D11.dll");
	PFN_D3D11_CREATE_DEVICE create_device;
	IDXGIDevice *dxgi_device = NULL;
	IDXGIAdapter *adapter = NULL;
	ID3D11Device *obs_device;
	ID3D11Device *device = NULL;
	ID3D11DeviceContext *context = NULL;
	ID3D11Multithread *multithread = NULL;
	HRESULT hr;

	if (!d3d11)
		return false;

	create_device = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d3d11, "D3D11CreateDevice");
	if (!create_device) {
		error("Failed to load D3D11CreateDevice");
		return false;
	}

	/* Create the encoder device on the same adapter that OBS renders on. */
	obs_enter_graphics();
	if (gs_get_device_type() != GS_DEVICE_DIRECT3D_11) {
		obs_leave_graphics();
		error("OBS is not using the Direct3D 11 graphics device");
		return false;
	}

	obs_device = (ID3D11Device *)gs_get_device_obj();
	if (!obs_device) {
		obs_leave_graphics();
		error("Failed to retrieve the OBS Direct3D 11 device");
		return false;
	}

	hr = obs_device->lpVtbl->QueryInterface(obs_device, &IID_IDXGIDevice, (void **)&dxgi_device);
	if (SUCCEEDED(hr) && dxgi_device)
		hr = dxgi_device->lpVtbl->GetAdapter(dxgi_device, &adapter);
	else if (SUCCEEDED(hr))
		hr = E_NOINTERFACE;

	if (dxgi_device)
		dxgi_device->lpVtbl->Release(dxgi_device);
	obs_leave_graphics();

	if (FAILED(hr) || !adapter) {
		if (adapter)
			adapter->lpVtbl->Release(adapter);
		if (FAILED(hr))
			error_hr("Failed to retrieve the OBS rendering adapter");
		else
			error("OBS rendering adapter query returned no adapter");
		return false;
	}

	hr = create_device(adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &device, NULL,
			   &context);
	adapter->lpVtbl->Release(adapter);
	if (FAILED(hr) || !device || !context) {
		if (context)
			context->lpVtbl->Release(context);
		if (device)
			device->lpVtbl->Release(device);
		if (FAILED(hr))
			error_hr("D3D11CreateDevice failed");
		else
			error("D3D11CreateDevice returned incomplete device interfaces");
		return false;
	}

	/*
	 * NVENC's DirectX bitstream lock/unlock path can use the same immediate
	 * context internally while the GPU-encode worker issues CopyResource.
	 * D3D11 immediate-context multithread protection is disabled by default;
	 * enable it before opening the NVENC session so those independent workers
	 * cannot concurrently enter the same device context.
	 */
	hr = context->lpVtbl->QueryInterface(context, &IID_ID3D11Multithread, (void **)&multithread);
	if (FAILED(hr) || !multithread) {
		if (multithread)
			multithread->lpVtbl->Release(multithread);
		context->lpVtbl->Release(context);
		device->lpVtbl->Release(device);
		if (FAILED(hr))
			error_hr("Failed to query D3D11 multithread protection");
		else
			error("D3D11 multithread protection query returned no interface");
		return false;
	}

	multithread->lpVtbl->SetMultithreadProtected(multithread, TRUE);
	const BOOL multithread_protected = multithread->lpVtbl->GetMultithreadProtected(multithread);
	multithread->lpVtbl->Release(multithread);
	if (!multithread_protected) {
		context->lpVtbl->Release(context);
		device->lpVtbl->Release(device);
		error("D3D11 immediate-context multithread protection could not be enabled");
		return false;
	}

	info("Enabled D3D11 immediate-context multithread protection for NVENC worker concurrency.");
	enc->device = device;
	enc->context = context;
	return true;
}

void d3d11_free(struct nvenc_data *enc)
{
	for (size_t i = 0; i < enc->input_textures.num; i++) {
		ID3D11Texture2D *tex = enc->input_textures.array[i].tex;
		IDXGIKeyedMutex *km = enc->input_textures.array[i].km;
		tex->lpVtbl->Release(tex);
		km->lpVtbl->Release(km);
	}
	if (enc->context) {
		enc->context->lpVtbl->Release(enc->context);
	}
	if (enc->device) {
		enc->device->lpVtbl->Release(enc->device);
	}
}

/* ------------------------------------------------------------------------- */
/* D3D11 Surface management                                                  */

static bool d3d11_texture_init(struct nvenc_data *enc, struct nv_texture *nvtex)
{
	const bool p010 = obs_encoder_video_tex_active(enc->encoder, VIDEO_FORMAT_P010);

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

	tex->lpVtbl->SetEvictionPriority(tex, DXGI_RESOURCE_PRIORITY_MAXIMUM);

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
	//blog(LOG_DEBUG, "buf count: %d", enc->buf_count);
	da_reserve(enc->textures, enc->input_surface_count);
	for (uint32_t i = 0; i < enc->input_surface_count; i++) {
		/* Match the CUDA surface pool: every ownership flag starts clear. */
		struct nv_texture texture = {0};
		if (!d3d11_texture_init(enc, &texture)) {
			return false;
		}

		da_push_back(enc->textures, &texture);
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
	return success;
}

/* ------------------------------------------------------------------------- */
/* Actual encoding stuff                                                     */

static ID3D11Texture2D *get_tex_from_handle(struct nvenc_data *enc, uint32_t handle, IDXGIKeyedMutex **km_out)
{
	ID3D11Device *device = enc->device;
	IDXGIKeyedMutex *km;
	ID3D11Texture2D *input_tex;
	HRESULT hr;

	for (size_t i = 0; i < enc->input_textures.num; i++) {
		struct handle_tex *ht = &enc->input_textures.array[i];
		if (ht->handle == handle) {
			*km_out = ht->km;
			return ht->tex;
		}
	}

	hr = device->lpVtbl->OpenSharedResource(device, (HANDLE)(uintptr_t)handle, &IID_ID3D11Texture2D, &input_tex);
	if (FAILED(hr)) {
		error_hr("OpenSharedResource failed");
		return NULL;
	}

	hr = input_tex->lpVtbl->QueryInterface(input_tex, &IID_IDXGIKeyedMutex, &km);
	if (FAILED(hr)) {
		error_hr("QueryInterface(IDXGIKeyedMutex) failed");
		input_tex->lpVtbl->Release(input_tex);
		return NULL;
	}

	input_tex->lpVtbl->SetEvictionPriority(input_tex, DXGI_RESOURCE_PRIORITY_MAXIMUM);

	*km_out = km;

	struct handle_tex new_ht = {handle, input_tex, km};
	da_push_back(enc->input_textures, &new_ht);
	return input_tex;
}

bool d3d11_encode(void *data, struct encoder_texture *texture, int64_t pts, uint64_t lock_key, uint64_t *next_key,
		  struct encoder_packet *packet, bool *received_packet, bool *texture_returned, bool *frame_submitted)
{
	struct nvenc_data *enc = data;
	ID3D11DeviceContext *context = enc->context;
	ID3D11Texture2D *input_tex;
	ID3D11Texture2D *output_tex;
	IDXGIKeyedMutex *km;
	struct nv_texture *nvtex;
	HRESULT hr;
	size_t input_surface_index = 0;

	*texture_returned = false;
	*frame_submitted = false;
	if (texture->handle == GS_INVALID_HANDLE) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		error("Encode failed: bad texture handle");
		*next_key = lock_key;
		return false;
	}
	if (!nvenc_acquire_input_slot(enc, &input_surface_index)) {
		/* A finite input pool absorbs transient pressure. Return texture
		 * ownership and poll completed output without blocking the producer. */
		*next_key = lock_key;
		*texture_returned = true;
		nvenc_poll_packet(enc, packet, received_packet);
		return true;
	}

	nvtex = &enc->textures.array[input_surface_index];
	input_tex = get_tex_from_handle(enc, texture->handle, &km);
	output_tex = nvtex->tex;
	if (!input_tex) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		nvenc_release_input_slot(enc, input_surface_index);
		*next_key = lock_key;
		return false;
	}

	/*
	 * This callback runs on OBS's GPU-encode worker, not the render thread.
	 * AcquireSync uses a zero timeout: cross-device handoff never blocks this
	 * worker and a busy producer texture is returned for a later frame.
	 */
	hr = km->lpVtbl->AcquireSync(km, lock_key, 0);
	if (hr == WAIT_TIMEOUT) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.keyed_mutex_timeouts);
		nvenc_release_input_slot(enc, input_surface_index);
		*next_key = lock_key;
		*texture_returned = true;
		nvenc_poll_packet(enc, packet, received_packet);
		return true;
	}
	if (hr != S_OK) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.keyed_mutex_failures);
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		error("AcquireSync failed (HRESULT 0x%08lX).", (unsigned long)hr);
		obs_encoder_set_last_error(enc->encoder, obs_module_text("D3D11KeyedMutexAcquireFailed"));
		nvenc_release_input_slot(enc, input_surface_index);
		*next_key = lock_key;
		return false;
	}

	const uint64_t copy_call_start_ns = os_gettime_ns();
	context->lpVtbl->CopyResource(context, (ID3D11Resource *)output_tex, (ID3D11Resource *)input_tex);
	const uint64_t copy_call_ns = os_gettime_ns() - copy_call_start_ns;
	hr = km->lpVtbl->ReleaseSync(km, *next_key);
	if (hr != S_OK) {
		nvenc_stat_increment(enc, &enc->pipeline_stats.keyed_mutex_failures);
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
		error("ReleaseSync failed (HRESULT 0x%08lX); shared texture ownership was not returned.",
		      (unsigned long)hr);
		obs_encoder_set_last_error(enc->encoder, obs_module_text("D3D11KeyedMutexReleaseFailed"));
		nvenc_release_input_slot(enc, input_surface_index);
		*next_key = lock_key;
		return false;
	}

	*texture_returned = true;
	const bool queued = nvenc_queue_input(enc, input_surface_index, pts, copy_call_ns, packet,
					 received_packet);
	*frame_submitted = queued;
	if (!queued)
		nvenc_stat_increment(enc, &enc->pipeline_stats.texture_callback_failures);
	return queued;
}
