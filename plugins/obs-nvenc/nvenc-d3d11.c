#include "nvenc-internal.h"
#include "nvenc-helpers.h"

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
	da_reserve(enc->textures, enc->buf_count);
	for (uint32_t i = 0; i < enc->buf_count; i++) {
		struct nv_texture texture;
		if (!d3d11_texture_init(enc, &texture)) {
			return false;
		}

		da_push_back(enc->textures, &texture);
	}

	return true;
}

static void d3d11_texture_free(struct nvenc_data *enc, struct nv_texture *nvtex)
{
	/*
	 * A forced NVENC teardown destroys the session before releasing the
	 * application-side D3D11 texture objects. In that case the session has
	 * already discarded its registrations; calling Unmap/Unregister with a
	 * null or destroyed session is invalid.
	 */
	if (enc->session && nvtex->res) {
		if (nvtex->mapped_res) {
			NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, nvtex->mapped_res);
			if (NV_FAILED(status)) {
				nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnmapInputResource");
				/* Keep both the registration and COM texture alive. The
				 * post-session cleanup pass will release them safely. */
				return;
			}
			nvtex->mapped_res = NULL;
		}

		NVENCSTATUS status = nv.nvEncUnregisterResource(enc->session, nvtex->res);
		if (NV_FAILED(status)) {
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnregisterResource");
			/* Do not release a resource still registered with NVENC. */
			return;
		}
		nvtex->res = NULL;
	} else if (!enc->session) {
		/* Session destruction implicitly discarded any remaining registrations. */
		nvtex->res = NULL;
		nvtex->mapped_res = NULL;
	}

	if (nvtex->tex) {
		nvtex->tex->lpVtbl->Release(nvtex->tex);
		nvtex->tex = NULL;
	}
}

void d3d11_free_textures(struct nvenc_data *enc)
{
	for (size_t i = 0; i < enc->textures.num; i++) {
		d3d11_texture_free(enc, &enc->textures.array[i]);
	}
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
		  struct encoder_packet *packet, bool *received_packet, bool *texture_returned)
{
	struct nvenc_data *enc = data;
	ID3D11DeviceContext *context = enc->context;
	ID3D11Texture2D *input_tex;
	ID3D11Texture2D *output_tex;
	IDXGIKeyedMutex *km;
	struct nv_texture *nvtex;
	struct nv_bitstream *bs;
	HRESULT hr;

	*texture_returned = false;

	if (texture->handle == GS_INVALID_HANDLE) {
		error("Encode failed: bad texture handle");
		*next_key = lock_key;
		return false;
	}

	if (!nvenc_output_slot_available(enc)) {
		/* The output ring is genuinely full. Do not stall the shared OBS
		 * GPU encoder thread; return the untouched shared texture and skip
		 * this frame. The next frame can use the newly freed ring slot. */
		*next_key = lock_key;
		*texture_returned = true;
		return true;
	}

	bs = &enc->bitstreams.array[enc->next_bitstream];
	nvtex = &enc->textures.array[enc->next_bitstream];

	input_tex = get_tex_from_handle(enc, texture->handle, &km);
	output_tex = nvtex->tex;

	if (!input_tex) {
		*next_key = lock_key;
		return false;
	}

	/* ------------------------------------ */
	/* copy to output tex                   */

	/*
	 * The producer has already released this key before queueing. Never
	 * wait on the shared OBS GPU encoder thread for a delayed hand-off.
	 * A timeout is transient: leave the key unchanged and retry with a
	 * later frame rather than stopping the encoder.
	 */
	hr = km->lpVtbl->AcquireSync(km, lock_key, 0);
	if (hr == WAIT_TIMEOUT) {
		*next_key = lock_key;
		*texture_returned = true;
		return true;
	}
	if (hr != S_OK) {
		if (hr == WAIT_ABANDONED) {
			error("AcquireSync reported an abandoned shared-texture mutex; the shared texture is no longer safe to use.");
			obs_encoder_set_last_error(enc->encoder, obs_module_text("D3D11KeyedMutexAbandoned"));
		} else if (hr == WAIT_TIMEOUT) {
			error("AcquireSync timed out while waiting for the shared-texture mutex.");
			obs_encoder_set_last_error(enc->encoder, obs_module_text("D3D11KeyedMutexAcquireFailed"));
		} else {
			error("AcquireSync failed (HRESULT 0x%08lX).", (unsigned long)hr);
			obs_encoder_set_last_error(enc->encoder, obs_module_text("D3D11KeyedMutexAcquireFailed"));
		}
		*next_key = lock_key;
		return false;
	}

	context->lpVtbl->CopyResource(context, (ID3D11Resource *)output_tex, (ID3D11Resource *)input_tex);

	hr = km->lpVtbl->ReleaseSync(km, *next_key);
	if (hr != S_OK) {
		error("ReleaseSync failed (HRESULT 0x%08lX); the shared-texture key could not be handed back.",
		      (unsigned long)hr);
		obs_encoder_set_last_error(enc->encoder, obs_module_text("D3D11KeyedMutexReleaseFailed"));
		/* The handoff is unconfirmed; the worker must retire this texture. */
		*next_key = lock_key;
		return false;
	}

	*texture_returned = true;

	/* ------------------------------------ */
	/* map output tex so nvenc can use it   */

	NV_ENC_MAP_INPUT_RESOURCE map = {NV_ENC_MAP_INPUT_RESOURCE_VER};
	map.registeredResource = nvtex->res;
	if (NV_FAILED(nv.nvEncMapInputResource(enc->session, &map))) {
		return false;
	}

	nvtex->mapped_res = map.mappedResource;

	/* ------------------------------------ */
	/* do actual encode call                */

	const bool success = nvenc_encode_base(enc, bs, nvtex->mapped_res, pts, NULL, packet, received_packet, NULL);
	if (!success && nvtex->mapped_res) {
		NVENCSTATUS status = nv.nvEncUnmapInputResource(enc->session, nvtex->mapped_res);
		if (NV_FAILED(status)) {
			nv_failed(enc->encoder, status, __FUNCTION__, "nvEncUnmapInputResource(rejected frame)");
		} else {
			nvtex->mapped_res = NULL;
		}
	}
	return success;
}
