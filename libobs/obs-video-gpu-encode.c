/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "obs-internal.h"
#include "obs-video-gpu-encode-budget.h"

#ifdef _WIN32
#include <d3d11_4.h>
#include <dxgi.h>
#include <dxgi1_4.h>

typedef HRESULT(WINAPI *obs_d3d11_create_device_t)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
						   const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
						   D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
#endif

void handle_encoder_group_reconfigure_request(obs_encoder_t *encoder);

static THREAD_LOCAL bool is_gpu_encoder_lane_worker = false;
static THREAD_LOCAL struct obs_gpu_encoder_lane *current_gpu_encoder_lane = NULL;

bool obs_is_gpu_encoder_lane_thread(void)
{
	return is_gpu_encoder_lane_worker;
}

void obs_gpu_encoder_lane_mark_failure(obs_encoder_t *encoder)
{
	struct obs_gpu_encoder_lane *lane = current_gpu_encoder_lane;
	if (!lane || lane->encoder != encoder)
		return;

	pthread_mutex_lock(&lane->mutex);
	lane->overflowed = true;
	lane->stop_pending = true;
	if (!lane->failure_reason)
		lane->failure_reason = "The encoder reported a fatal error from its isolated GPU lane.";
	lane->failure_reported = true;
	pthread_cond_broadcast(&lane->cond);
	pthread_mutex_unlock(&lane->mutex);
}

#define GPU_ENCODE_SOURCE_TEXTURE_COUNT_MIN 8
#define GPU_ENCODE_LANE_MIN_TEXTURES OBS_GPU_ENCODER_LANE_MIN_TEXTURES
#define GPU_ENCODE_LANE_INITIAL_TEXTURES 2 /* Every encoder receives a baseline pair before shared-pool growth. */
#define GPU_ENCODE_LANE_MAX_TEXTURES 64
#define GPU_ENCODE_PREALLOCATED_LANE_TEXTURES 8
#define GPU_ENCODE_LANE_GROWTH_LOW_WATERMARK (GPU_ENCODE_PREALLOCATED_LANE_TEXTURES / 2)
#define GPU_ENCODE_LANE_GROWTH_BATCH GPU_ENCODE_PREALLOCATED_LANE_TEXTURES
#define GPU_ENCODE_MEMORY_RESERVE_BYTES (64ULL * 1024ULL * 1024ULL)
#define NBSP "\xC2\xA0"

#ifdef _WIN32
static void gpu_dispatch_release_texture(struct obs_tex_frame *frame)
{
	if (frame->dispatch_mutex) {
		((IDXGIKeyedMutex *)frame->dispatch_mutex)->lpVtbl->Release(
			(IDXGIKeyedMutex *)frame->dispatch_mutex);
		frame->dispatch_mutex = NULL;
	}
	if (frame->dispatch_texture) {
		((ID3D11Texture2D *)frame->dispatch_texture)->lpVtbl->Release(
			(ID3D11Texture2D *)frame->dispatch_texture);
		frame->dispatch_texture = NULL;
	}
}

void *obs_encoder_get_gpu_d3d11_device(obs_encoder_t *encoder)
{
#ifdef _WIN32
	if (!obs || !encoder || !encoder->media)
		return NULL;

	/*
	 * Hold mixes_mutex until the COM reference is taken. obs_free_video_mix()
	 * is called while this registry lock is held, so the mix cannot release
	 * its dispatcher device between lookup and AddRef.
	 */
	ID3D11Device *device = NULL;
	pthread_mutex_lock(&obs->video.mixes_mutex);
	for (size_t i = 0; i < obs->video.mixes.num; i++) {
		struct obs_core_video_mix *video = obs->video.mixes.array[i];
		if (!video || video->video != encoder->media)
			continue;

		pthread_mutex_lock(&video->gpu_encoder_lifecycle_mutex);
		device = (ID3D11Device *)video->gpu_dispatch_device;
		if (device && video->gpu_encoder_teardown)
			device = NULL;
		if (device)
			device->lpVtbl->AddRef(device);
		pthread_mutex_unlock(&video->gpu_encoder_lifecycle_mutex);
		break;
	}
	pthread_mutex_unlock(&obs->video.mixes_mutex);
	return device;
#else
	UNUSED_PARAMETER(encoder);
	return NULL;
#endif
}

static bool gpu_dispatch_initialize_device(struct obs_core_video_mix *video)
{
	HMODULE module = LoadLibraryA("D3D11.dll");
	if (!module) {
		blog(LOG_ERROR, "GPU encoder dispatcher could not load D3D11.dll.");
		return false;
	}

	obs_d3d11_create_device_t create_device =
		(obs_d3d11_create_device_t)GetProcAddress(module, "D3D11CreateDevice");
	if (!create_device) {
		blog(LOG_ERROR, "GPU encoder dispatcher could not resolve D3D11CreateDevice.");
		FreeLibrary(module);
		return false;
	}

	if (gs_get_device_type() != GS_DEVICE_DIRECT3D_11) {
		blog(LOG_ERROR, "Isolated GPU encoder scheduling requires OBS Direct3D 11 on Windows.");
		FreeLibrary(module);
		return false;
	}

	ID3D11Device *obs_device = (ID3D11Device *)gs_get_device_obj();
	IDXGIDevice *dxgi_device = NULL;
	IDXGIAdapter *adapter = NULL;
	ID3D11Device *device = NULL;
	ID3D11DeviceContext *context = NULL;
	HRESULT hr = obs_device ? obs_device->lpVtbl->QueryInterface(
					  obs_device, &IID_IDXGIDevice, (void **)&dxgi_device)
				  : E_POINTER;
	if (FAILED(hr) || !dxgi_device) {
		if (dxgi_device)
			dxgi_device->lpVtbl->Release(dxgi_device);
		blog(LOG_ERROR, "GPU encoder dispatcher could not query the OBS DXGI device.");
		FreeLibrary(module);
		return false;
	}

	hr = dxgi_device->lpVtbl->GetAdapter(dxgi_device, &adapter);
	dxgi_device->lpVtbl->Release(dxgi_device);
	if (FAILED(hr) || !adapter) {
		if (adapter)
			adapter->lpVtbl->Release(adapter);
		blog(LOG_ERROR, "GPU encoder dispatcher could not retrieve the OBS adapter.");
		FreeLibrary(module);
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
		blog(LOG_ERROR, "GPU encoder dispatcher could not create its isolated D3D11 device/context (0x%08lX).",
		     (unsigned long)hr);
		FreeLibrary(module);
		return false;
	}

	/*
	 * NVENC encoder sessions share this device and its immediate context with
	 * the dispatcher. Protect the context before any encoder can retain the
	 * device; D3D11 immediate-context protection is disabled by default.
	 */
	ID3D11Multithread *multithread = NULL;
	hr = context->lpVtbl->QueryInterface(context, &IID_ID3D11Multithread, (void **)&multithread);
	if (FAILED(hr) || !multithread) {
		if (multithread)
			multithread->lpVtbl->Release(multithread);
		context->lpVtbl->Release(context);
		device->lpVtbl->Release(device);
		FreeLibrary(module);
		blog(LOG_ERROR, "GPU encoder dispatcher could not query D3D11 multithread protection (0x%08lX).",
		     (unsigned long)hr);
		return false;
	}
	multithread->lpVtbl->SetMultithreadProtected(multithread, TRUE);
	const BOOL multithread_protected = multithread->lpVtbl->GetMultithreadProtected(multithread);
	multithread->lpVtbl->Release(multithread);
	if (!multithread_protected) {
		context->lpVtbl->Release(context);
		device->lpVtbl->Release(device);
		FreeLibrary(module);
		blog(LOG_ERROR, "GPU encoder dispatcher could not enable D3D11 immediate-context multithread protection.");
		return false;
	}

	video->gpu_dispatch_module = module;
	video->gpu_dispatch_device = device;
	video->gpu_dispatch_context = context;
	blog(LOG_INFO,
	     "GPU encoder dispatcher D3D11 device is multithread protected and available to NVENC sessions "
	     "(device=%p context=%p).",
	     (void *)device, (void *)context);
	return true;
}

static bool gpu_dispatch_query_memory_budget(struct obs_core_video_mix *video, uint64_t *budget_bytes,
						  uint64_t *current_usage_bytes)
{
	if (!video || !video->gpu_dispatch_device || !budget_bytes || !current_usage_bytes)
		return false;

	ID3D11Device *device = (ID3D11Device *)video->gpu_dispatch_device;
	IDXGIDevice *dxgi_device = NULL;
	IDXGIAdapter *adapter = NULL;
	IDXGIAdapter3 *adapter3 = NULL;
	DXGI_QUERY_VIDEO_MEMORY_INFO memory_info = {0};

	HRESULT hr = device->lpVtbl->QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi_device);
	if (FAILED(hr) || !dxgi_device)
		goto fail;

	hr = dxgi_device->lpVtbl->GetAdapter(dxgi_device, &adapter);
	dxgi_device->lpVtbl->Release(dxgi_device);
	dxgi_device = NULL;
	if (FAILED(hr) || !adapter)
		goto fail;

	hr = adapter->lpVtbl->QueryInterface(adapter, &IID_IDXGIAdapter3, (void **)&adapter3);
	adapter->lpVtbl->Release(adapter);
	adapter = NULL;
	if (FAILED(hr) || !adapter3)
		goto fail;

	hr = adapter3->lpVtbl->QueryVideoMemoryInfo(adapter3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory_info);
	adapter3->lpVtbl->Release(adapter3);
	adapter3 = NULL;
	if (FAILED(hr) || !memory_info.Budget)
		goto fail;

	*budget_bytes = memory_info.Budget;
	*current_usage_bytes = memory_info.CurrentUsage;
	return true;

fail:
	if (adapter3)
		adapter3->lpVtbl->Release(adapter3);
	if (adapter)
		adapter->lpVtbl->Release(adapter);
	if (dxgi_device)
		dxgi_device->lpVtbl->Release(dxgi_device);
	return false;
}


static bool gpu_dispatch_init_budget_monitor(struct obs_core_video_mix *video)
{
	if (!video || !video->gpu_dispatch_device)
		return false;

	ID3D11Device *device = (ID3D11Device *)video->gpu_dispatch_device;
	IDXGIDevice *dxgi_device = NULL;
	IDXGIAdapter *adapter = NULL;
	IDXGIAdapter3 *adapter3 = NULL;
	HRESULT hr = device->lpVtbl->QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi_device);
	if (FAILED(hr) || !dxgi_device)
		goto fail;

	hr = dxgi_device->lpVtbl->GetAdapter(dxgi_device, &adapter);
	dxgi_device->lpVtbl->Release(dxgi_device);
	dxgi_device = NULL;
	if (FAILED(hr) || !adapter)
		goto fail;

	hr = adapter->lpVtbl->QueryInterface(adapter, &IID_IDXGIAdapter3, (void **)&adapter3);
	adapter->lpVtbl->Release(adapter);
	adapter = NULL;
	if (FAILED(hr) || !adapter3)
		goto fail;

	video->gpu_encoder_allocator_growth_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	video->gpu_encoder_allocator_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	video->gpu_encoder_allocator_trim_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	video->gpu_encoder_memory_budget_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (!video->gpu_encoder_allocator_growth_event || !video->gpu_encoder_allocator_stop_event ||
	    !video->gpu_encoder_allocator_trim_event || !video->gpu_encoder_memory_budget_event)
		goto fail;

	DWORD cookie = 0;
	hr = adapter3->lpVtbl->RegisterVideoMemoryBudgetChangeNotificationEvent(
		adapter3, (HANDLE)video->gpu_encoder_memory_budget_event, &cookie);
	if (FAILED(hr)) {
		CloseHandle((HANDLE)video->gpu_encoder_memory_budget_event);
		video->gpu_encoder_memory_budget_event = NULL;
		blog(LOG_WARNING,
		     "GPU encoder allocator could not register a DXGI memory-budget notification (0x%08lX); "
		     "it will refresh the budget on demand.",
		     (unsigned long)hr);
	} else {
		video->gpu_encoder_budget_notification_cookie = cookie;
	}
	video->gpu_dispatch_adapter3 = adapter3;
	return true;

fail:
	if (adapter3)
		adapter3->lpVtbl->Release(adapter3);
	if (adapter)
		adapter->lpVtbl->Release(adapter);
	if (dxgi_device)
		dxgi_device->lpVtbl->Release(dxgi_device);
	void **events[] = {
		&video->gpu_encoder_allocator_growth_event,
		&video->gpu_encoder_allocator_stop_event,
		&video->gpu_encoder_allocator_trim_event,
		&video->gpu_encoder_memory_budget_event,
	};
	for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); i++) {
		if (*events[i]) {
			CloseHandle((HANDLE)*events[i]);
			*events[i] = NULL;
		}
	}
	return false;
}

static void gpu_dispatch_cleanup_budget_monitor(struct obs_core_video_mix *video)
{
	if (!video)
		return;
	IDXGIAdapter3 *adapter3 = (IDXGIAdapter3 *)video->gpu_dispatch_adapter3;
	if (adapter3) {
		if (video->gpu_encoder_budget_notification_cookie) {
			/* IDXGIAdapter3::UnregisterVideoMemoryBudgetChangeNotification returns
			 * void; unlike RegisterVideoMemoryBudgetChangeNotificationEvent it
			 * has no HRESULT to inspect. */
			adapter3->lpVtbl->UnregisterVideoMemoryBudgetChangeNotification(
				adapter3, video->gpu_encoder_budget_notification_cookie);
			video->gpu_encoder_budget_notification_cookie = 0;
		}
		adapter3->lpVtbl->Release(adapter3);
		video->gpu_dispatch_adapter3 = NULL;
	}
	void **events[] = {
		&video->gpu_encoder_allocator_growth_event,
		&video->gpu_encoder_allocator_stop_event,
		&video->gpu_encoder_allocator_trim_event,
		&video->gpu_encoder_memory_budget_event,
	};
	for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); i++) {
		if (*events[i]) {
			CloseHandle((HANDLE)*events[i]);
			*events[i] = NULL;
		}
	}
}

static bool gpu_dispatch_open_texture(struct obs_core_video_mix *video, struct obs_tex_frame *frame)
{
	ID3D11Device *device = (ID3D11Device *)video->gpu_dispatch_device;
	ID3D11Texture2D *texture = NULL;
	IDXGIKeyedMutex *keyed_mutex = NULL;
	const HANDLE shared_handle = (HANDLE)(uintptr_t)frame->handle;

	HRESULT hr = device->lpVtbl->OpenSharedResource(device, shared_handle, &IID_ID3D11Texture2D,
						       (void **)&texture);
	if (FAILED(hr) || !texture) {
		if (texture)
			texture->lpVtbl->Release(texture);
		blog(LOG_ERROR, "GPU encoder dispatcher could not open a shared texture (0x%08lX).",
		     (unsigned long)hr);
		return false;
	}

	hr = texture->lpVtbl->QueryInterface(texture, &IID_IDXGIKeyedMutex, (void **)&keyed_mutex);
	if (FAILED(hr) || !keyed_mutex) {
		if (keyed_mutex)
			keyed_mutex->lpVtbl->Release(keyed_mutex);
		texture->lpVtbl->Release(texture);
		blog(LOG_ERROR, "GPU encoder dispatcher texture has no keyed mutex (0x%08lX).", (unsigned long)hr);
		return false;
	}

	frame->dispatch_texture = texture;
	frame->dispatch_mutex = keyed_mutex;
	return true;
}
#else
static void gpu_dispatch_release_texture(struct obs_tex_frame *frame)
{
	UNUSED_PARAMETER(frame);
}
#endif

static void destroy_gpu_frame(struct obs_tex_frame *frame)
{
	gpu_dispatch_release_texture(frame);
	if (frame->tex)
		gs_texture_destroy(frame->tex);
	if (frame->tex_uv && frame->tex_uv != frame->tex)
		gs_texture_destroy(frame->tex_uv);
	memset(frame, 0, sizeof(*frame));
}

static bool create_gpu_frame(struct obs_core_video_mix *video, struct obs_tex_frame *frame)
{
	const struct video_output_info *info = video_output_get_info(video->video);
	gs_texture_t *tex = NULL;
	gs_texture_t *tex_uv = NULL;

	memset(frame, 0, sizeof(*frame));
	bool created = false;
	if (info->format == VIDEO_FORMAT_P010) {
		created = gs_texture_create_p010(&tex, &tex_uv, info->width, info->height,
						 GS_RENDER_TARGET | GS_SHARED_KM_TEX);
	} else {
		created = gs_texture_create_nv12(&tex, &tex_uv, info->width, info->height,
						GS_RENDER_TARGET | GS_SHARED_KM_TEX);
	}

	if (!created || !tex || !tex_uv) {
		if (tex)
			gs_texture_destroy(tex);
		if (tex_uv && tex_uv != tex)
			gs_texture_destroy(tex_uv);
		return false;
	}

	frame->tex = tex;
	frame->tex_uv = tex_uv;
	frame->count = 1;
#ifdef _WIN32
	frame->handle = gs_texture_get_shared_handle(tex);
	if (frame->handle == GS_INVALID_HANDLE || !gpu_dispatch_open_texture(video, frame)) {
		destroy_gpu_frame(frame);
		return false;
	}

	/*
	 * The D3D11 GS texture constructor acquires key zero during creation and
	 * records that ownership in the GS wrapper. The native dispatcher and
	 * encoder workers use the separately opened DXGI keyed mutex, so they
	 * cannot acquire the same resource until that initial GS ownership is
	 * explicitly released. Normalize every source and lane surface to the
	 * same free-at-lock_key state before publishing it to either scheduler.
	 */
	const int sync_result = gs_texture_release_sync(frame->tex, frame->lock_key);
	if (sync_result != 0) {
		blog(LOG_ERROR, "Failed to release the initial shared GPU texture ownership (error %d).",
		     sync_result);
		destroy_gpu_frame(frame);
		return false;
	}
	frame->released = true;
#else
	frame->handle = (uint32_t)-1;
#endif
	return true;
}

static struct obs_tex_frame *lane_find_inflight(struct obs_gpu_encoder_lane *lane, uint64_t sequence)
{
	for (size_t offset = 0; offset < lane->inflight.size; offset += sizeof(struct obs_tex_frame)) {
		struct obs_tex_frame *frame = deque_data(&lane->inflight, offset);
		if (frame && frame->sequence == sequence)
			return frame;
	}
	return NULL;
}

/* Remove one element from a byte deque while preserving its wrapped order. */
static bool lane_remove_inflight(struct obs_gpu_encoder_lane *lane, uint64_t sequence,
				 struct obs_tex_frame *removed)
{
	for (size_t offset = 0; offset < lane->inflight.size; offset += sizeof(struct obs_tex_frame)) {
		struct obs_tex_frame *current = deque_data(&lane->inflight, offset);
		if (!current || current->sequence != sequence)
			continue;
		if (removed)
			memcpy(removed, current, sizeof(*removed));
		for (size_t move = offset; move + sizeof(*current) < lane->inflight.size;
		     move += sizeof(*current)) {
			void *dst = deque_data(&lane->inflight, move);
			void *src = deque_data(&lane->inflight, move + sizeof(*current));
			memcpy(dst, src, sizeof(*current));
		}
		lane->inflight.size -= sizeof(*current);
		if (!lane->inflight.size) {
			lane->inflight.start_pos = 0;
			lane->inflight.end_pos = 0;
		} else if (lane->inflight.end_pos < sizeof(*current)) {
			lane->inflight.end_pos = lane->inflight.capacity - (sizeof(*current) - lane->inflight.end_pos);
		} else {
			lane->inflight.end_pos -= sizeof(*current);
		}
		return true;
	}
	return false;
}

static void lane_retire_inflight_frames(struct obs_gpu_encoder_lane *lane)
{
	/*
	 * An asynchronous encoder owns these surfaces until its completion worker
	 * returns them. Do not erase the core lease here: stop_gpu_encode() invokes
	 * the backend drain hook after this worker stops, and that hook must still
	 * be able to complete or explicitly retire each lease. If drain fails, the
	 * libobs cleanup-failure path retains the lane and its textures.
	 */
	if (lane->encoder && lane->encoder->info.async_texture_release)
		return;

	struct obs_tex_frame frame;
	while (lane->inflight.size >= sizeof(frame)) {
		deque_pop_front(&lane->inflight, &frame, sizeof(frame));
		frame.lease_callback_pending = false;
		frame.lease_released = false;
		deque_push_back(&lane->retired, &frame, sizeof(frame));
	}
}

static void lane_return_queued_frames(struct obs_gpu_encoder_lane *lane)
{
	struct obs_tex_frame frame;
	/*
	 * Frames still in the lane queue have never entered the plugin callback.
	 * The dispatcher completed their keyed-mutex release, so their ownership
	 * boundary is known and they can safely return to the available pool even
	 * when this encoder has failed. Only a surface whose callback did not
	 * return ownership belongs in the retired queue.
	 */
	while (lane->queue.size >= sizeof(frame)) {
		deque_pop_front(&lane->queue, &frame, sizeof(frame));
		if (!lane->accepted_frames_abandoned)
			lane->first_abandoned_sequence = frame.sequence;
		lane->accepted_frames_abandoned++;
		lane->last_abandoned_sequence = frame.sequence;
		deque_push_back(&lane->available, &frame, sizeof(frame));
		lane->completed_sequence = frame.sequence;
	}
}

static bool lane_prepare_frame(struct obs_gpu_encoder_lane *lane, struct obs_tex_frame *frame)
{
	obs_encoder_t *encoder = lane->encoder;
	struct obs_encoder_group *group;
	bool ready;
	bool wait_for_audio = false;

	if (encoder->encoder_group && !encoder->start_ts) {
		group = encoder->encoder_group;
		pthread_mutex_lock(&group->mutex);
		ready = group->start_timestamp == frame->timestamp;
		pthread_mutex_unlock(&group->mutex);
		if (!ready)
			return false;
	}

	if (!encoder->first_received && encoder->paired_encoders.num) {
		for (size_t i = 0; !wait_for_audio && i < encoder->paired_encoders.num; i++) {
			obs_encoder_t *paired = obs_weak_encoder_get_encoder(encoder->paired_encoders.array[i]);
			if (!paired)
				continue;
			if (!paired->first_received || paired->first_raw_ts > frame->timestamp)
				wait_for_audio = true;
			obs_encoder_release(paired);
		}
		if (wait_for_audio)
			return false;
	}

	if (video_pause_check(&encoder->pause, frame->timestamp))
		return false;

	const uint32_t skip = encoder->frame_rate_divisor_counter++;
	if (encoder->frame_rate_divisor_counter == encoder->frame_rate_divisor)
		encoder->frame_rate_divisor_counter = 0;
	if (skip)
		return false;

	handle_encoder_group_reconfigure_request(encoder);
	if (encoder->reconfigure_requested) {
		encoder->reconfigure_requested = false;
		encoder->info.update(encoder->context.data, encoder->context.settings);
	}

	if (!encoder->start_ts)
		encoder->start_ts = frame->timestamp;
	return true;
}

static void *gpu_encoder_lane_thread(void *data)
{
	is_gpu_encoder_lane_worker = true;
	struct obs_gpu_encoder_lane *lane = data;
	current_gpu_encoder_lane = lane;
	obs_encoder_t *encoder = lane->encoder;
	const char *profile_name = profile_store_name(obs_get_profiler_name_store(), "gpu_encode_lane(%s)",
						      encoder->context.name);
	struct obs_tex_frame frame;

	os_set_thread_name("obs gpu encoder lane");
	profile_register_root(profile_name, video_output_get_frame_time(lane->video->video));

	for (;;) {
		bool stop = false;
		bool report_failure = false;
		const char *failure_reason = NULL;

		pthread_mutex_lock(&lane->mutex);
		while (!lane->queue.size && !lane->stop_requested && !lane->overflowed && !lane->failed)
			pthread_cond_wait(&lane->cond, &lane->mutex);

		if (lane->failed) {
			lane_return_queued_frames(lane);
			lane_retire_inflight_frames(lane);
			stop = true;
		} else if (lane->queue.size >= sizeof(frame)) {
			const uint64_t queue_dequeue_ns = os_gettime_ns();
			deque_pop_front(&lane->queue, &frame, sizeof(frame));
			if (frame.queued_ns && queue_dequeue_ns >= frame.queued_ns) {
				const uint64_t queue_wait_ns = queue_dequeue_ns - frame.queued_ns;
				lane->queue_wait_ns_total += queue_wait_ns;
				if (queue_wait_ns > lane->queue_wait_ns_max)
					lane->queue_wait_ns_max = queue_wait_ns;
				lane->queue_wait_samples++;
				if (queue_wait_ns > 1000000ULL)
					lane->queue_wait_over_1ms++;
				if (queue_wait_ns > 4000000ULL)
					lane->queue_wait_over_4ms++;
				if (queue_wait_ns > 16000000ULL)
					lane->queue_wait_over_16ms++;
			}
			lane->worker_processing = true;
			pthread_mutex_unlock(&lane->mutex);

			const uint64_t worker_service_start_ns = os_gettime_ns();
			profile_start(profile_name);
			if (!lane_prepare_frame(lane, &frame)) {
				/* No callback acquired this lane surface. Return it at the same key. */
#ifdef _WIN32
				pthread_mutex_lock(&lane->video->gpu_encoder_mutex);
#endif
				pthread_mutex_lock(&lane->mutex);
#ifdef _WIN32
				if (lane->preallocated_pool && !lane->queue.size && !lane->surface_dispatching) {
					while (lane->surface_capacity > GPU_ENCODE_LANE_INITIAL_TEXTURES &&
					       lane->available.size >= sizeof(frame)) {
						struct obs_tex_frame excess = {0};
						deque_pop_back(&lane->available, &excess, sizeof(excess));
						deque_push_back(&lane->video->gpu_encoder_lane_avail_queue, &excess,
								 sizeof(excess));
						lane->surface_capacity--;
					}
				}
#endif
				lane->worker_processing = false;
				deque_push_back(&lane->available, &frame, sizeof(frame));
				lane->completed_sequence = frame.sequence;
				pthread_cond_broadcast(&lane->cond);
				pthread_mutex_unlock(&lane->mutex);
#ifdef _WIN32
				pthread_mutex_unlock(&lane->video->gpu_encoder_mutex);
#endif
				profile_end(profile_name);
				profile_reenable_thread();
				continue;
			}

			struct encoder_packet packet = {0};
			bool received = false;
			bool success = false;
			bool texture_returned = false;
			bool frame_submitted = false;
			const bool async_texture_release = encoder->info.async_texture_release;
			bool async_lease_pending = false;
			bool async_lease_handled = false;
			uint64_t next_key = frame.lock_key + 1;
			const uint64_t encode_start_ns = os_gettime_ns();

			/*
			 * Publish the lease before entering the plugin callback. A fast
			 * submission/completion worker can finish an input before this
			 * callback returns; the lease record must already exist so that
			 * completion cannot race ahead of ownership bookkeeping.
			 */
			if (async_texture_release) {
				frame.lease_callback_pending = true;
				frame.lease_released = false;
				frame.lease_reusable = false;
				frame.lease_next_key = frame.lock_key;
				pthread_mutex_lock(&lane->mutex);
				deque_push_back(&lane->inflight, &frame, sizeof(frame));
				pthread_mutex_unlock(&lane->mutex);
			}

			/* The PTS step includes the divisor; the rational time base remains the source-frame clock. */
			packet.timebase_num = encoder->timebase_num;
			packet.timebase_den = encoder->timebase_den;
			packet.encoder = encoder;

			if (encoder->info.encode_texture3 || encoder->info.encode_texture2) {
				struct encoder_texture texture = {0};
				texture.handle = frame.handle;
				texture.lease_id = async_texture_release ? frame.sequence : 0;
#ifdef _WIN32
				texture.d3d11_texture = frame.dispatch_texture;
				texture.d3d11_keyed_mutex = frame.dispatch_mutex;
#endif
				if (!encoder->info.texture_handle_only) {
					texture.tex[0] = frame.tex;
					texture.tex[1] = frame.tex_uv;
				}
				texture.tex[2] = NULL;

				if (encoder->info.encode_texture3) {
					success = encoder->info.encode_texture3(
						encoder->context.data, &texture, encoder->cur_pts, frame.lock_key, &next_key,
						&packet, &received, &texture_returned, &frame_submitted);
				} else {
					success = encoder->info.encode_texture2(
						encoder->context.data, &texture, encoder->cur_pts, frame.lock_key, &next_key,
						&packet, &received, &texture_returned);
					frame_submitted = success;
				}
			} else {
				success = encoder->info.encode_texture(
					encoder->context.data, frame.handle, encoder->cur_pts, frame.lock_key, &next_key,
					&packet, &received, &texture_returned);
				frame_submitted = success;
			}

			if (frame.timestamp && frame_submitted) {
				struct encoder_packet_time *packet_time = da_push_back_new(encoder->encoder_packet_times);
				packet_time->ferc = success ? os_gettime_ns() : 0;
				packet_time->pts = encoder->cur_pts;
				packet_time->cts = frame.timestamp;
				packet_time->fer = encode_start_ns;
			}

			const uint64_t callback_time_ns = os_gettime_ns() - encode_start_ns;
			bool ownership_returned = texture_returned;

			if (async_texture_release) {
				struct obs_tex_frame leased_frame = {0};
				bool found = false;
				pthread_mutex_lock(&lane->mutex);
				struct obs_tex_frame *lease = lane_find_inflight(lane, frame.sequence);
				if (lease) {
					found = true;
					if (texture_returned) {
						lane_remove_inflight(lane, frame.sequence, &leased_frame);
						async_lease_handled = true;
						leased_frame.lock_key = next_key;
						leased_frame.released = true;
						deque_push_back(&lane->available, &leased_frame, sizeof(leased_frame));
						ownership_returned = true;
					} else if (lease->lease_released) {
						/*
						 * Completion/cancellation may race ahead of callback return.
						 * Its result is authoritative even if the callback reports
						 * a later submit-side error.
						 */
						lane_remove_inflight(lane, frame.sequence, &leased_frame);
						async_lease_handled = true;
						if (leased_frame.lease_reusable) {
							leased_frame.lock_key = leased_frame.lease_next_key;
							leased_frame.released = true;
							deque_push_back(&lane->available, &leased_frame, sizeof(leased_frame));
							ownership_returned = true;
						} else {
							deque_push_back(&lane->retired, &leased_frame, sizeof(leased_frame));
							ownership_returned = false;
						}
					} else if (!success || !frame_submitted) {
						lane_remove_inflight(lane, frame.sequence, &leased_frame);
						async_lease_handled = true;
						deque_push_back(&lane->retired, &leased_frame, sizeof(leased_frame));
						ownership_returned = false;
					} else {
						lease->lease_callback_pending = false;
						async_lease_pending = true;
						ownership_returned = false;
					}
				}
				pthread_cond_broadcast(&lane->cond);
				pthread_mutex_unlock(&lane->mutex);

				if (!found) {
					success = false;
					ownership_returned = false;
					blog(LOG_ERROR, "GPU encoder '%s' lost the core texture lease before callback completion.",
					     encoder->context.name);
					obs_encoder_set_last_error(encoder, "The asynchronous GPU texture lease was not registered.");
				}
			} else if (!texture_returned && success) {
				blog(LOG_ERROR, "GPU texture encoder '%s' reported success without returning texture ownership.",
				     encoder->context.name);
				obs_encoder_set_last_error(
					encoder, "The encoder did not return ownership of its isolated GPU input texture.");
			}

			send_off_encoder_packet_gpu(encoder, success && (texture_returned || async_lease_pending ||
									 ownership_returned), received, &packet);
			const uint64_t worker_service_ns = os_gettime_ns() - worker_service_start_ns;
			if (frame_submitted)
				encoder->cur_pts += encoder->timebase_num * encoder->frame_rate_divisor;

#ifdef _WIN32
			/*
			 * Keep the scheduler-global -> lane lock order used by dispatch.
			 * When the queue has drained, give any burst-only surfaces back to
			 * the shared reserve before publishing this completed surface.
			 */
			pthread_mutex_lock(&lane->video->gpu_encoder_mutex);
#endif
			pthread_mutex_lock(&lane->mutex);
			lane->callback_time_ns_total += callback_time_ns;
			lane->callback_time_samples++;
			if (callback_time_ns > lane->callback_time_ns_max)
				lane->callback_time_ns_max = callback_time_ns;
			lane->worker_service_time_ns_total += worker_service_ns;
			lane->worker_service_time_samples++;
			if (worker_service_ns > lane->worker_service_time_ns_max)
				lane->worker_service_time_ns_max = worker_service_ns;
			if (!success || (!ownership_returned && !async_lease_pending))
				lane->callback_failures++;
			if (!async_lease_handled && !async_lease_pending && ownership_returned) {
				/* A failed encode can still return the keyed-mutex ownership.
				 * Preserve that surface for the shared pool after this lane stops. */
				frame.lock_key = next_key;
				frame.released = true;
#ifdef _WIN32
				if (lane->preallocated_pool && !lane->queue.size && !lane->surface_dispatching) {
					while (lane->surface_capacity > GPU_ENCODE_LANE_INITIAL_TEXTURES &&
					       lane->available.size >= sizeof(frame)) {
						struct obs_tex_frame excess = {0};
						deque_pop_back(&lane->available, &excess, sizeof(excess));
						deque_push_back(&lane->video->gpu_encoder_lane_avail_queue, &excess,
								 sizeof(excess));
						lane->surface_capacity--;
					}
				}
#endif
				deque_push_back(&lane->available, &frame, sizeof(frame));
			} else if (!async_lease_handled && !async_lease_pending) {
				deque_push_back(&lane->retired, &frame, sizeof(frame));
			}
			if (!success || (!ownership_returned && !async_lease_pending)) {
				/*
				 * The callback has already scheduled the encoder's deferred stop.
				 * Close this lane to new fan-out, but keep its worker alive to
				 * attempt every frame that was already accepted into its queue.
				 * The lane exits only after that queue has drained.
				 */
				lane->overflowed = true;
				lane->stop_pending = true;
				lane->failure_reason = "The GPU encoder callback failed or did not return texture ownership.";
				lane->failure_reported = true;
			}
			lane->completed_sequence = frame.sequence;
			lane->worker_processing = false;
			pthread_cond_broadcast(&lane->cond);
			pthread_mutex_unlock(&lane->mutex);
#ifdef _WIN32
			pthread_mutex_unlock(&lane->video->gpu_encoder_mutex);
#endif

			profile_end(profile_name);
			profile_reenable_thread();
			continue;
		} else if (lane->overflowed) {
			lane_return_queued_frames(lane);
			lane_retire_inflight_frames(lane);
			stop = true;
			if (!lane->failure_reported) {
				lane->failure_reported = true;
				report_failure = true;
				failure_reason = lane->failure_reason ? lane->failure_reason
								      : "The isolated GPU encoder lane could not retain another frame.";
			}
		} else if (lane->stop_requested && lane->inflight.size) {
			/*
			 * Accepted asynchronous inputs remain leased until the encoder's
			 * completion worker returns them. Keep this lane worker alive so
			 * stop_gpu_encode() joins only after those completion leases drain.
			 */
			pthread_cond_wait(&lane->cond, &lane->mutex);
		} else if (lane->stop_requested) {
			stop = true;
		}
		pthread_mutex_unlock(&lane->mutex);

		if (report_failure) {
			obs_encoder_set_last_error(encoder, failure_reason);
			obs_encoder_signal_failure(encoder);
		}
		if (stop)
			break;
	}

	pthread_mutex_lock(&lane->mutex);
	lane_return_queued_frames(lane);
	lane_retire_inflight_frames(lane);
	lane->worker_processing = false;
	lane->worker_exited = true;
	pthread_cond_broadcast(&lane->cond);
	const char *encoder_name = lane->encoder ? lane->encoder->context.name : "(released)";
	const uint64_t queue_wait_avg_us = lane->queue_wait_samples
					   ? lane->queue_wait_ns_total / lane->queue_wait_samples / 1000
					   : 0;
	const uint64_t callback_avg_us = lane->callback_time_samples
					 ? lane->callback_time_ns_total / lane->callback_time_samples / 1000
					 : 0;
	const uint64_t service_avg_us = lane->worker_service_time_samples
					? lane->worker_service_time_ns_total / lane->worker_service_time_samples / 1000
					: 0;
	const uint64_t dispatch_copy_avg_us = lane->dispatch_copy_samples
					       ? lane->dispatch_copy_ns_total / lane->dispatch_copy_samples / 1000
				       : 0;
	const uint64_t queue_wait_max_us = lane->queue_wait_ns_max / 1000;
	const uint64_t callback_max_us = lane->callback_time_ns_max / 1000;
	const uint64_t service_max_us = lane->worker_service_time_ns_max / 1000;
	const uint64_t dispatch_copy_max_us = lane->dispatch_copy_ns_max / 1000;
	const uint64_t queue_wait_samples = lane->queue_wait_samples;
	const uint64_t callback_samples = lane->callback_time_samples;
	const uint64_t service_samples = lane->worker_service_time_samples;
	const uint64_t dispatch_copy_samples = lane->dispatch_copy_samples;
	const uint64_t queue_peak = lane->queue_peak;
	const uint64_t drops = lane->backpressure_drops;
	const uint64_t failures = lane->callback_failures;
	const uint64_t queue_wait_over_1ms = lane->queue_wait_over_1ms;
	const uint64_t queue_wait_over_4ms = lane->queue_wait_over_4ms;
	const uint64_t queue_wait_over_16ms = lane->queue_wait_over_16ms;
	pthread_mutex_unlock(&lane->mutex);
	blog(LOG_INFO,
	     "GPU encoder lane '%s' summary: queue_wait_us(avg/max)=%llu/%llu samples=%llu "
	     "over_1ms=%llu over_4ms=%llu over_16ms=%llu dispatch_copy_us(avg/max)=%llu/%llu samples=%llu "
	     "callback_us(avg/max)=%llu/%llu samples=%llu worker_service_us(avg/max)=%llu/%llu samples=%llu "
	     "queue_peak=%llu admission_drops=%llu callback_failures=%llu.",
	     encoder_name, (unsigned long long)queue_wait_avg_us, (unsigned long long)queue_wait_max_us,
	     (unsigned long long)queue_wait_samples, (unsigned long long)queue_wait_over_1ms,
	     (unsigned long long)queue_wait_over_4ms, (unsigned long long)queue_wait_over_16ms,
	     (unsigned long long)dispatch_copy_avg_us, (unsigned long long)dispatch_copy_max_us,
	     (unsigned long long)dispatch_copy_samples, (unsigned long long)callback_avg_us,
	     (unsigned long long)callback_max_us, (unsigned long long)callback_samples,
	     (unsigned long long)service_avg_us, (unsigned long long)service_max_us,
	     (unsigned long long)service_samples, (unsigned long long)queue_peak,
	     (unsigned long long)drops, (unsigned long long)failures);
	current_gpu_encoder_lane = NULL;
	is_gpu_encoder_lane_worker = false;
	return NULL;
}

#ifdef _WIN32
/*
 * The preallocated lane pool uses the same GS-backed shared textures as the
 * source pool. They expose native handles to NVENC and GS texture wrappers to
 * other encoder plugins, without allocating resources during output start.
 */
static bool create_gpu_lane_frame(struct obs_core_video_mix *video, struct obs_tex_frame *frame)
{
	return create_gpu_frame(video, frame);
}
#endif

#ifdef _WIN32
static bool reserve_preallocated_lane_surfaces(struct obs_core_video_mix *video,
					       struct obs_gpu_encoder_lane *lane)
{
	bool success = false;
	struct obs_tex_frame frame;

	pthread_mutex_lock(&video->gpu_encoder_mutex);
	const size_t available = video->gpu_encoder_lane_avail_queue.size / sizeof(frame);
	const size_t capacity = available < GPU_ENCODE_LANE_INITIAL_TEXTURES
				? available
					: GPU_ENCODE_LANE_INITIAL_TEXTURES;
	if (capacity >= GPU_ENCODE_LANE_MIN_TEXTURES) {
		for (size_t i = 0; i < capacity; i++) {
			deque_pop_front(&video->gpu_encoder_lane_avail_queue, &frame, sizeof(frame));
			deque_push_back(&lane->available, &frame, sizeof(frame));
		}
		lane->surface_capacity = (uint32_t)capacity;
		lane->preallocated_pool = true;
		success = true;
	}
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
	return success;
}
#endif


#ifdef _WIN32
static bool gpu_encoder_refresh_memory_budget(struct obs_core_video_mix *video)
{
	uint64_t budget_bytes = 0;
	uint64_t usage_bytes = 0;
	if (!gpu_dispatch_query_memory_budget(video, &budget_bytes, &usage_bytes)) {
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		/* Preserve the last known pool allowance; stale budget data is flagged
		 * invalid, but the UI can still show actual allocation against the last
		 * valid limit and recording does not spuriously collapse its own budget. */
		video->gpu_encoder_memory_budget_valid = false;
		pthread_mutex_unlock(&video->gpu_encoder_mutex);
		return false;
	}

	pthread_mutex_lock(&video->gpu_encoder_mutex);
	video->gpu_encoder_memory_budget_valid = true;
	video->gpu_encoder_adapter_budget_bytes = budget_bytes;
	video->gpu_encoder_adapter_usage_bytes = usage_bytes;
	video->gpu_encoder_adapter_headroom_bytes =
		usage_bytes < budget_bytes ? budget_bytes - usage_bytes : 0;
	video->gpu_encoder_pool_budget_bytes = gpu_encode_select_total_pool_budget(
		GPU_ENCODE_TEXTURE_BUDGET_BYTES, video->gpu_encoder_pool_allocated_bytes,
		budget_bytes, usage_bytes, GPU_ENCODE_MEMORY_RESERVE_BYTES, true);
	const uint64_t max_surface_bytes =
		video->gpu_encoder_frame_bytes > UINT64_MAX / MAX_ENCODE_TEXTURES
			? UINT64_MAX
			: video->gpu_encoder_frame_bytes * MAX_ENCODE_TEXTURES;
	if (video->gpu_encoder_pool_budget_bytes > max_surface_bytes)
		video->gpu_encoder_pool_budget_bytes = max_surface_bytes;
	video->gpu_encoder_surface_budget = video->gpu_encoder_frame_bytes
						    ? (size_t)(video->gpu_encoder_pool_budget_bytes /
							       video->gpu_encoder_frame_bytes)
						    : 0;
	if (video->gpu_encoder_surface_budget > MAX_ENCODE_TEXTURES)
		video->gpu_encoder_surface_budget = MAX_ENCODE_TEXTURES;
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
	return true;
}

static size_t gpu_encoder_idle_lane_target(struct obs_core_video_mix *video)
{
	/* Keep only the minimum two lane surfaces while idle. The eight source
	 * surfaces remain the mix's baseline working set; additional lane surfaces
	 * are re-created on demand by the allocator when a recording needs them. */
	UNUSED_PARAMETER(video);
	return GPU_ENCODE_LANE_MIN_TEXTURES;
}

static void gpu_encoder_trim_lane_reserve(struct obs_core_video_mix *video, size_t target)
{
	struct obs_tex_frame released[MAX_ENCODE_TEXTURES];
	size_t released_count = 0;

	pthread_mutex_lock(&video->gpu_encoder_mutex);
	size_t available = video->gpu_encoder_lane_avail_queue.size / sizeof(struct obs_tex_frame);
	while (available > target && released_count < MAX_ENCODE_TEXTURES) {
		struct obs_tex_frame frame = {0};
		deque_pop_front(&video->gpu_encoder_lane_avail_queue, &frame, sizeof(frame));
		released[released_count++] = frame;
		available--;
		if (video->gpu_encoder_surface_count)
			video->gpu_encoder_surface_count--;
		if (video->gpu_encoder_pool_allocated_bytes >= video->gpu_encoder_frame_bytes)
			video->gpu_encoder_pool_allocated_bytes -= video->gpu_encoder_frame_bytes;
		else
			video->gpu_encoder_pool_allocated_bytes = 0;
		video->gpu_encoder_pool_release_count++;
	}
	/* Surfaces retired during a failed/aborted lane remain isolated from reuse.
	 * At the final-lane boundary all NVENC registrations have been removed, so
	 * these can now be physically released as well. */
	while (video->gpu_encoder_lane_retired_queue.size >= sizeof(struct obs_tex_frame) &&
	       released_count < MAX_ENCODE_TEXTURES) {
		struct obs_tex_frame frame = {0};
		deque_pop_front(&video->gpu_encoder_lane_retired_queue, &frame, sizeof(frame));
		released[released_count++] = frame;
		if (video->gpu_encoder_surface_count)
			video->gpu_encoder_surface_count--;
		if (video->gpu_encoder_pool_allocated_bytes >= video->gpu_encoder_frame_bytes)
			video->gpu_encoder_pool_allocated_bytes -= video->gpu_encoder_frame_bytes;
		else
			video->gpu_encoder_pool_allocated_bytes = 0;
		video->gpu_encoder_pool_release_count++;
	}
	const uint64_t allocated_after = video->gpu_encoder_pool_allocated_bytes;
	const uint64_t budget_bytes = video->gpu_encoder_pool_budget_bytes;
	pthread_mutex_unlock(&video->gpu_encoder_mutex);

	if (!released_count)
		return;

	obs_enter_graphics();
	for (size_t i = 0; i < released_count; i++)
		destroy_gpu_frame(&released[i]);
	obs_leave_graphics();

	blog(LOG_INFO,
	     "GPU encoder allocator reclaimed %zu idle lane surface(s); pool now %llu MiB / %llu MiB.",
	     released_count, (unsigned long long)(allocated_after / (1024ULL * 1024ULL)),
	     (unsigned long long)(budget_bytes / (1024ULL * 1024ULL)));
}

static void gpu_encoder_process_trim(struct obs_core_video_mix *video)
{
	if (!os_atomic_load_bool(&video->gpu_encoder_pool_trim_requested))
		return;

	pthread_mutex_lock(&video->gpu_encoder_mutex);
	const bool safe_to_trim =
		video->gpu_encoder_lanes.num == 0 && video->gpu_encoder_retired_lanes.num == 0 &&
		os_atomic_load_long(&video->gpu_encoder_active) == 0 && video->gpu_encoder_producers == 0 &&
		video->gpu_encoder_dispatching == 0 && video->gpu_encoder_queue.size == 0 &&
		video->gpu_encoder_retired_queue.size == 0;
	os_atomic_set_bool(&video->gpu_encoder_pool_trim_requested, false);
	pthread_mutex_unlock(&video->gpu_encoder_mutex);

	if (!safe_to_trim) {
		blog(LOG_DEBUG, "GPU encoder pool trim deferred because a lane or source sequence still owns resources.");
		return;
	}

	(void)gpu_encoder_refresh_memory_budget(video);
	gpu_encoder_trim_lane_reserve(video, gpu_encoder_idle_lane_target(video));
}

static void gpu_encoder_process_growth(struct obs_core_video_mix *video)
{
	/*
	 * Keep the allocator request pending while a bounded batch is produced.
	 * The dispatcher never waits for these allocations; it can consume the
	 * remaining reserve while this worker replenishes it.
	 */
	if (!gpu_encoder_refresh_memory_budget(video)) {
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		video->gpu_encoder_pool_growth_failures++;
		video->gpu_encoder_allocator_growth_pending = false;
		pthread_mutex_unlock(&video->gpu_encoder_mutex);
		return;
	}

	for (size_t created_count = 0; created_count < GPU_ENCODE_LANE_GROWTH_BATCH; created_count++) {
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		const bool active = os_atomic_load_long(&video->gpu_encoder_active) > 0;
		const size_t reserve_available =
			video->gpu_encoder_lane_avail_queue.size / sizeof(struct obs_tex_frame);
		const bool reserve_needed = active && reserve_available < GPU_ENCODE_PREALLOCATED_LANE_TEXTURES;
		const uint64_t frame_bytes = video->gpu_encoder_frame_bytes;
		const bool within_hard_cap =
			frame_bytes && frame_bytes <= GPU_ENCODE_TEXTURE_BUDGET_BYTES &&
			video->gpu_encoder_pool_allocated_bytes <= GPU_ENCODE_TEXTURE_BUDGET_BYTES - frame_bytes;
		const bool within_current_budget =
			frame_bytes && video->gpu_encoder_surface_count < video->gpu_encoder_surface_budget &&
			within_hard_cap && video->gpu_encoder_pool_allocated_bytes + frame_bytes <=
						   video->gpu_encoder_pool_budget_bytes;
		pthread_mutex_unlock(&video->gpu_encoder_mutex);

		if (!reserve_needed)
			break;
		if (!within_current_budget) {
			pthread_mutex_lock(&video->gpu_encoder_mutex);
			video->gpu_encoder_pool_growth_budget_denials++;
			pthread_mutex_unlock(&video->gpu_encoder_mutex);
			break;
		}

		struct obs_tex_frame frame = {0};
		/* Release the graphics context between allocations so rendering can
		 * make progress instead of holding it across an entire refill batch. */
		obs_enter_graphics();
		const bool created = create_gpu_lane_frame(video, &frame);
		obs_leave_graphics();
		if (!created) {
			pthread_mutex_lock(&video->gpu_encoder_mutex);
			video->gpu_encoder_pool_growth_failures++;
			pthread_mutex_unlock(&video->gpu_encoder_mutex);
			blog(LOG_WARNING, "GPU encoder allocator could not allocate an additional D3D11 lane surface.");
			break;
		}

		bool retained = false;
		bool budget_denied = false;
		bool still_needed = false;
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		const size_t reserve_now =
			video->gpu_encoder_lane_avail_queue.size / sizeof(struct obs_tex_frame);
		still_needed =
			os_atomic_load_long(&video->gpu_encoder_active) > 0 &&
			reserve_now < GPU_ENCODE_PREALLOCATED_LANE_TEXTURES;
		const bool still_allowed =
			still_needed && video->gpu_encoder_surface_count < video->gpu_encoder_surface_budget &&
			frame_bytes <= GPU_ENCODE_TEXTURE_BUDGET_BYTES &&
			video->gpu_encoder_pool_allocated_bytes <= GPU_ENCODE_TEXTURE_BUDGET_BYTES - frame_bytes &&
			video->gpu_encoder_pool_allocated_bytes + frame_bytes <= video->gpu_encoder_pool_budget_bytes;
		if (still_allowed) {
			deque_push_back(&video->gpu_encoder_lane_avail_queue, &frame, sizeof(frame));
			video->gpu_encoder_surface_count++;
			video->gpu_encoder_pool_allocated_bytes += frame_bytes;
			video->gpu_encoder_pool_allocation_count++;
			video->gpu_encoder_pool_growth_successes++;
			if (video->gpu_encoder_pool_allocated_bytes > video->gpu_encoder_pool_peak_allocated_bytes)
				video->gpu_encoder_pool_peak_allocated_bytes = video->gpu_encoder_pool_allocated_bytes;
			retained = true;
		} else if (still_needed) {
			video->gpu_encoder_pool_growth_budget_denials++;
			budget_denied = true;
		}
		pthread_mutex_unlock(&video->gpu_encoder_mutex);

		if (!retained) {
			obs_enter_graphics();
			destroy_gpu_frame(&frame);
			obs_leave_graphics();
			if (budget_denied || !still_needed)
				break;
		}
	}

	pthread_mutex_lock(&video->gpu_encoder_mutex);
	video->gpu_encoder_allocator_growth_pending = false;
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
}

static void *gpu_encoder_allocator_thread(void *data)
{
	struct obs_core_video_mix *video = data;
	os_set_thread_name("obs gpu resource allocator");
	HANDLE events[4];
	DWORD event_count = 0;
	events[event_count++] = (HANDLE)video->gpu_encoder_allocator_stop_event;
	events[event_count++] = (HANDLE)video->gpu_encoder_allocator_growth_event;
	events[event_count++] = (HANDLE)video->gpu_encoder_allocator_trim_event;
	if (video->gpu_encoder_memory_budget_event)
		events[event_count++] = (HANDLE)video->gpu_encoder_memory_budget_event;

	for (;;) {
		const DWORD wait = WaitForMultipleObjects(event_count, events, FALSE, INFINITE);
		if (wait == WAIT_OBJECT_0)
			break;
		if (wait == WAIT_OBJECT_0 + 1) {
			gpu_encoder_process_growth(video);
		} else if (wait == WAIT_OBJECT_0 + 2) {
			gpu_encoder_process_trim(video);
		} else if (video->gpu_encoder_memory_budget_event && wait == WAIT_OBJECT_0 + 3) {
			(void)gpu_encoder_refresh_memory_budget(video);
		} else {
			blog(LOG_ERROR,
			     "GPU encoder allocator wait failed (%lu); dynamic pool growth is disabled.",
			     (unsigned long)GetLastError());
			break;
		}
	}
	return NULL;
}

static bool gpu_encoder_start_allocator_thread(struct obs_core_video_mix *video)
{
	if (!video->gpu_encoder_allocator_growth_event || !video->gpu_encoder_allocator_stop_event ||
	    !video->gpu_encoder_allocator_trim_event)
		return false;
	if (pthread_create(&video->gpu_encoder_allocator_thread, NULL, gpu_encoder_allocator_thread, video) != 0) {
		blog(LOG_WARNING, "GPU encoder allocator thread could not start; the initial lane reserve remains available.");
		return false;
	}
	video->gpu_encoder_allocator_thread_initialized = true;
	return true;
}

static bool gpu_encoder_stop_allocator_thread(struct obs_core_video_mix *video)
{
	if (!video->gpu_encoder_allocator_thread_initialized)
		return true;
	if (pthread_equal(pthread_self(), video->gpu_encoder_allocator_thread)) {
		blog(LOG_ERROR, "GPU encoder allocator attempted to join itself.");
		return false;
	}
	SetEvent((HANDLE)video->gpu_encoder_allocator_stop_event);
	const int result = pthread_join(video->gpu_encoder_allocator_thread, NULL);
	if (result != 0) {
		blog(LOG_ERROR, "GPU encoder allocator join failed (%d); retaining its resources.", result);
		return false;
	}
	video->gpu_encoder_allocator_thread_initialized = false;
	video->gpu_encoder_allocator_growth_pending = false;
	return true;
}

static void gpu_encoder_request_lane_growth_locked(struct obs_core_video_mix *video)
{
	if (!video->gpu_encoder_allocator_thread_initialized || video->gpu_encoder_allocator_growth_pending ||
	    os_atomic_load_long(&video->gpu_encoder_active) <= 0 || !video->gpu_encoder_frame_bytes ||
	    video->gpu_encoder_frame_bytes > GPU_ENCODE_TEXTURE_BUDGET_BYTES ||
	    video->gpu_encoder_surface_count >= video->gpu_encoder_surface_budget ||
	    video->gpu_encoder_pool_allocated_bytes > GPU_ENCODE_TEXTURE_BUDGET_BYTES -
							 video->gpu_encoder_frame_bytes ||
	    video->gpu_encoder_pool_allocated_bytes + video->gpu_encoder_frame_bytes >
		    video->gpu_encoder_pool_budget_bytes)
		return;
	video->gpu_encoder_allocator_growth_pending = true;
	video->gpu_encoder_pool_growth_requests++;
	SetEvent((HANDLE)video->gpu_encoder_allocator_growth_event);
}
#endif

void request_gpu_encoder_pool_trim(struct obs_core_video_mix *video)
{
#ifdef _WIN32
	if (!video || !video->gpu_encoder_allocator_thread_initialized ||
	    !video->gpu_encoder_allocator_trim_event)
		return;
	os_atomic_set_bool(&video->gpu_encoder_pool_trim_requested, true);
	SetEvent((HANDLE)video->gpu_encoder_allocator_trim_event);
#else
	UNUSED_PARAMETER(video);
#endif
}

#ifdef _WIN32
static bool return_preallocated_lane_surfaces(struct obs_core_video_mix *video,
					      struct obs_gpu_encoder_lane *lane)
{
	struct obs_tex_frame frame;
	pthread_mutex_lock(&video->gpu_encoder_mutex);
	while (lane->available.size >= sizeof(frame)) {
		deque_pop_front(&lane->available, &frame, sizeof(frame));
		deque_push_back(&video->gpu_encoder_lane_avail_queue, &frame, sizeof(frame));
	}
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
	return true;
}

#endif

#ifndef _WIN32
static bool reserve_lane_surface_budget(struct obs_core_video_mix *video, size_t *count)
{
	bool success = false;
	pthread_mutex_lock(&video->gpu_encoder_mutex);
	if (video->gpu_encoder_surface_count < video->gpu_encoder_surface_budget) {
		const size_t remaining = video->gpu_encoder_surface_budget - video->gpu_encoder_surface_count;
		const size_t capacity =
			remaining < GPU_ENCODE_LANE_MAX_TEXTURES ? remaining : GPU_ENCODE_LANE_MAX_TEXTURES;
		if (capacity >= GPU_ENCODE_LANE_MIN_TEXTURES) {
			video->gpu_encoder_surface_count += capacity;
			*count = capacity;
			success = true;
		}
	}
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
	return success;
}

#endif

struct obs_gpu_encoder_lane *create_gpu_encoder_lane(struct obs_core_video_mix *video, obs_encoder_t *encoder)
{
	struct obs_gpu_encoder_lane *lane = bzalloc(sizeof(*lane));
	if (!lane)
		return NULL;

	lane->video = video;
	lane->encoder = obs_encoder_get_ref(encoder);
	if (!lane->encoder)
		goto fail;

	pthread_mutex_init_value(&lane->mutex);
	if (pthread_mutex_init(&lane->mutex, NULL) != 0)
		goto fail;
	lane->mutex_initialized = true;

	if (pthread_cond_init(&lane->cond, NULL) != 0)
		goto fail;
	lane->cond_initialized = true;

#ifndef _WIN32
	size_t surface_count = 0;
#endif
	/* Reserve the full per-lane limit before frame dispatch. The dispatcher
	 * may lease more of the mix-wide preallocated reserve when a lane's initial
	 * two surfaces are occupied; that growth must never allocate on the
	 * dispatcher or render threads. */
	deque_reserve(&lane->available, GPU_ENCODE_LANE_MAX_TEXTURES);
	deque_reserve(&lane->queue, GPU_ENCODE_LANE_MAX_TEXTURES);
	deque_reserve(&lane->retired, GPU_ENCODE_LANE_MAX_TEXTURES);
	deque_reserve(&lane->inflight, GPU_ENCODE_LANE_MAX_TEXTURES * sizeof(struct obs_tex_frame));

#ifdef _WIN32
	/*
	 * Every Windows encoder leases from the mix-wide GS-backed shared pool.
	 * Handle-only encoders consume frame.handle; other plugins also receive
	 * the GS texture wrappers. No driver allocations occur on output start.
	 */
	if (!reserve_preallocated_lane_surfaces(video, lane)) {
		obs_encoder_set_last_error(
			encoder, "The preallocated shared GPU lane pool cannot reserve two independent input surfaces.");
		goto fail;
	}
#else
	if (!reserve_lane_surface_budget(video, &surface_count)) {
		obs_encoder_set_last_error(
			encoder, "The shared GPU retention budget cannot reserve two isolated input surfaces for this encoder.");
		goto fail;
	}
	lane->surface_capacity = (uint32_t)surface_count;

	for (size_t i = 0; i < surface_count; i++) {
		struct obs_tex_frame frame = {0};
		if (!create_gpu_frame(video, &frame)) {
			blog(LOG_ERROR, "Failed to allocate isolated GPU input surface %zu for encoder '%s'.", i,
			     encoder->context.name);
			goto fail_budget;
		}
		deque_push_back(&lane->available, &frame, sizeof(frame));
	}
#endif

	if (pthread_create(&lane->thread, NULL, gpu_encoder_lane_thread, lane) != 0) {
		blog(LOG_ERROR, "Failed to start the isolated GPU worker for encoder '%s'.", encoder->context.name);
#ifdef _WIN32
		goto fail;
#else
		goto fail_budget;
#endif
	}
	pthread_mutex_lock(&lane->mutex);
	lane->thread_started = true;
	pthread_mutex_unlock(&lane->mutex);
	return lane;

#ifndef _WIN32
fail_budget:
	while (lane->available.size >= sizeof(struct obs_tex_frame)) {
		struct obs_tex_frame frame = {0};
		deque_pop_front(&lane->available, &frame, sizeof(frame));
		destroy_gpu_frame(&frame);
	}
	pthread_mutex_lock(&video->gpu_encoder_mutex);
	if (video->gpu_encoder_surface_count >= surface_count)
		video->gpu_encoder_surface_count -= surface_count;
	else
		video->gpu_encoder_surface_count = video->gpu_encoder_source_capacity;
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
#endif
fail:
#ifdef _WIN32
	if (lane->preallocated_pool)
		return_preallocated_lane_surfaces(video, lane);
#endif
	if (lane->cond_initialized)
		pthread_cond_destroy(&lane->cond);
	if (lane->mutex_initialized)
		pthread_mutex_destroy(&lane->mutex);
	deque_free(&lane->available);
	deque_free(&lane->queue);
	deque_free(&lane->retired);
	deque_free(&lane->inflight);
	if (lane->encoder)
		obs_encoder_release(lane->encoder);
	bfree(lane);
	return NULL;
}

void gpu_encoder_lane_activate(struct obs_gpu_encoder_lane *lane)
{
	pthread_mutex_lock(&lane->mutex);
	lane->active = true;
	pthread_cond_broadcast(&lane->cond);
	pthread_mutex_unlock(&lane->mutex);
}

void gpu_encoder_lane_request_stop(struct obs_gpu_encoder_lane *lane)
{
	pthread_mutex_lock(&lane->mutex);
	lane->active = false;
	lane->stop_requested = true;
	pthread_cond_broadcast(&lane->cond);
	pthread_mutex_unlock(&lane->mutex);
}

bool gpu_encoder_lane_join(struct obs_gpu_encoder_lane *lane)
{
	if (!lane)
		return true;

	pthread_mutex_lock(&lane->mutex);
	const bool started = lane->thread_started;
	pthread_mutex_unlock(&lane->mutex);
	if (!started)
		return true;

	if (pthread_equal(pthread_self(), lane->thread)) {
		blog(LOG_ERROR, "GPU encoder lane attempted to join its own worker.");
		return false;
	}

	const int result = pthread_join(lane->thread, NULL);
	if (result != 0) {
		blog(LOG_ERROR, "GPU encoder worker join returned %d; waiting for its explicit exit boundary.", result);
		pthread_mutex_lock(&lane->mutex);
		while (!lane->worker_exited)
			pthread_cond_wait(&lane->cond, &lane->mutex);
		pthread_mutex_unlock(&lane->mutex);

		/* The worker has stopped touching the lane. Detach if the failed join
		 * left a joinable thread object behind. An already-detached/invalid
		 * thread object is also safe now because its worker has exited. */
		const int detach_result = pthread_detach(lane->thread);
		if (detach_result != 0 && detach_result != EINVAL)
			blog(LOG_WARNING, "Unable to detach exited GPU encoder worker (%d).", detach_result);
	}

	pthread_mutex_lock(&lane->mutex);
	lane->thread_started = false;
	pthread_cond_broadcast(&lane->cond);
	pthread_mutex_unlock(&lane->mutex);
	return true;
}

obs_encoder_t *destroy_gpu_encoder_lane(struct obs_core_video_mix *video, struct obs_gpu_encoder_lane *lane)
{
	if (!lane)
		return NULL;

	pthread_mutex_lock(&lane->mutex);
	const bool thread_started = lane->thread_started;
	pthread_mutex_unlock(&lane->mutex);
	if (thread_started) {
		blog(LOG_ERROR, "Refusing to destroy a GPU encoder lane before its worker join completes.");
		return NULL;
	}

	struct obs_tex_frame frame;
	size_t destroyed_surfaces = 0;
#ifdef _WIN32
	if (lane->preallocated_pool) {
		/*
		 * Safe surfaces return to the preallocated mix pool. A surface whose
		 * keyed-mutex ownership was lost is retained separately and destroyed
		 * only after the video mix has stopped rendering. Output stop therefore
		 * never enters the shared OBS graphics context for D3D11 lane cleanup.
		 */
		while (lane->queue.size >= sizeof(frame)) {
			deque_pop_front(&lane->queue, &frame, sizeof(frame));
			deque_push_back(&lane->available, &frame, sizeof(frame));
		}
		return_preallocated_lane_surfaces(video, lane);
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		while (lane->retired.size >= sizeof(frame)) {
			deque_pop_front(&lane->retired, &frame, sizeof(frame));
			deque_push_back(&video->gpu_encoder_lane_retired_queue, &frame, sizeof(frame));
		}
		pthread_mutex_unlock(&video->gpu_encoder_mutex);
	} else
#endif
	{
		while (lane->available.size >= sizeof(frame)) {
			deque_pop_front(&lane->available, &frame, sizeof(frame));
			destroy_gpu_frame(&frame);
			destroyed_surfaces++;
		}
		while (lane->retired.size >= sizeof(frame)) {
			deque_pop_front(&lane->retired, &frame, sizeof(frame));
			destroy_gpu_frame(&frame);
			destroyed_surfaces++;
		}
		while (lane->queue.size >= sizeof(frame)) {
			deque_pop_front(&lane->queue, &frame, sizeof(frame));
			destroy_gpu_frame(&frame);
			destroyed_surfaces++;
		}
	}

	if (destroyed_surfaces) {
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		if (video->gpu_encoder_surface_count >= destroyed_surfaces)
			video->gpu_encoder_surface_count -= destroyed_surfaces;
		else
			video->gpu_encoder_surface_count = video->gpu_encoder_source_capacity;
		pthread_mutex_unlock(&video->gpu_encoder_mutex);
	}

	deque_free(&lane->available);
	deque_free(&lane->retired);
	deque_free(&lane->queue);
	deque_free(&lane->inflight);
	if (lane->cond_initialized)
		pthread_cond_destroy(&lane->cond);
	if (lane->mutex_initialized)
		pthread_mutex_destroy(&lane->mutex);
	obs_encoder_t *encoder_ref = lane->encoder;
	lane->encoder = NULL;
	bfree(lane);
	return encoder_ref;
}

static void mark_lane_overflow(struct obs_gpu_encoder_lane *lane, uint64_t sequence, const char *reason,
				 bool queue_saturation)
{
	if (!lane || !lane->video)
		return;

	/*
	 * Lock in the scheduler's global-then-lane order so the diagnostic is one
	 * coherent snapshot of this lane and the unleased mix-wide lane reserve.
	 * The dispatcher calls this only after releasing both locks from surface
	 * acquisition/copy, so this remains a short bookkeeping section.
	 */
	struct obs_core_video_mix *video = lane->video;
	pthread_mutex_lock(&video->gpu_encoder_mutex);
	pthread_mutex_lock(&lane->mutex);
	bool report = false;
	size_t available = lane->available.size / sizeof(struct obs_tex_frame);
	size_t queued = lane->queue.size / sizeof(struct obs_tex_frame);
	size_t retired = lane->retired.size / sizeof(struct obs_tex_frame);
	uint32_t surface_dispatching = lane->surface_dispatching;
	size_t shared_reserve = video->gpu_encoder_lane_avail_queue.size / sizeof(struct obs_tex_frame);
	uint64_t callback_avg_us = lane->callback_time_samples
				   ? lane->callback_time_ns_total / lane->callback_time_samples / 1000
				   : 0;
	uint64_t service_avg_us = lane->worker_service_time_samples
				  ? lane->worker_service_time_ns_total / lane->worker_service_time_samples / 1000
				  : 0;
	const char *encoder_name = lane->encoder ? lane->encoder->context.name : "(released)";
	const uint32_t leased_capacity = lane->surface_capacity;
	const uint32_t queue_peak = lane->queue_peak;
	const bool worker_processing = lane->worker_processing;
	const uint64_t callback_max_us = lane->callback_time_ns_max / 1000;
	const uint64_t service_max_us = lane->worker_service_time_ns_max / 1000;
	const uint64_t service_samples = lane->worker_service_time_samples;
	const uint64_t backpressure_drops = lane->backpressure_drops;
	const uint64_t last_backpressure_drop_sequence = lane->last_backpressure_drop_sequence;

	if (!lane->overflowed && !lane->failed) {
		if (queue_saturation)
			lane->queue_saturations++;
		else
			lane->dispatch_failures++;
		lane->overflowed = true;
		lane->stop_pending = true;
		lane->stop_sequence = sequence ? sequence - 1 : 0;
		lane->failure_reason = reason;
		pthread_cond_broadcast(&lane->cond);
		report = true;
	}
	pthread_mutex_unlock(&lane->mutex);
	pthread_mutex_unlock(&video->gpu_encoder_mutex);

	if (report) {
		blog(LOG_ERROR,
		     "GPU encoder lane '%s' entering draining failure: reason='%s' source_sequence=%llu "
		     "available=%zu queued=%zu retired=%zu dispatcher_owned=%u leased_capacity=%u/%u shared_lane_reserve=%zu "
		     "worker_processing=%s queue_peak=%u callback_us(avg/max)=%llu/%llu "
		     "service_us(avg/max)=%llu/%llu service_samples=%llu admission_drops=%llu last_drop_sequence=%llu.",
		     encoder_name, reason ? reason : "(unspecified)",
		     (unsigned long long)sequence, available, queued, retired, surface_dispatching, leased_capacity,
		     GPU_ENCODE_LANE_MAX_TEXTURES, shared_reserve, worker_processing ? "true" : "false",
		     queue_peak, (unsigned long long)callback_avg_us, (unsigned long long)callback_max_us,
		     (unsigned long long)service_avg_us, (unsigned long long)service_max_us,
		     (unsigned long long)service_samples, (unsigned long long)backpressure_drops,
		     (unsigned long long)last_backpressure_drop_sequence);
	}
}

/*
 * Pool exhaustion is not automatically an encoder failure. A frame is
 * accepted for a lane only after a dedicated surface credit is reserved.
 * When no credit exists, explicitly account for this unaccepted source frame
 * and keep the lane alive so it can resume as soon as a completion returns a
 * surface. Log periodically rather than flooding logs during sustained load.
 */
static void mark_lane_backpressure_drop(struct obs_gpu_encoder_lane *lane, uint64_t sequence,
					 const char *reason)
{
	if (!lane)
		return;

	uint64_t drops = 0;
	bool report = false;
	const char *encoder_name;
	pthread_mutex_lock(&lane->mutex);
	if (!lane->overflowed && !lane->failed) {
		drops = ++lane->backpressure_drops;
		lane->last_backpressure_drop_sequence = sequence;
		lane->completed_sequence = sequence;
		report = drops == 1 || (drops % 60) == 0;
	}
	encoder_name = lane->encoder ? lane->encoder->context.name : "(released)";
	pthread_mutex_unlock(&lane->mutex);

	if (report) {
		blog(LOG_WARNING,
		     "GPU encoder lane '%s' did not admit source frame %llu because %s. "
		     "The recording lane remains active; this is unaccepted backpressure, not an encoder failure "
		     "(total admission drops=%llu).",
		     encoder_name, (unsigned long long)sequence, reason ? reason : "bounded texture credits were unavailable",
		     (unsigned long long)drops);
	}
}

#ifdef _WIN32
/*
 * Acquire an already leased lane surface first. If the lane is temporarily
 * using every surface in its initial two-texture allotment, grow it from the
 * mix-wide preallocated reserve. This is descriptor movement only: no GPU
 * resource creation, queue allocation, waiting, or graphics-context entry.
 *
 * Lock order is the scheduler mutex followed by the lane mutex, matching
 * dispatcher snapshots and mix-wide failure handling.
 */
static bool try_acquire_lane_surface(struct obs_core_video_mix *video, struct obs_gpu_encoder_lane *lane,
				     struct obs_tex_frame *surface, uint64_t sequence, bool *eligible)
{
	bool acquired = false;
	pthread_mutex_lock(&video->gpu_encoder_mutex);
	pthread_mutex_lock(&lane->mutex);
	*eligible = !lane->overflowed && !lane->failed &&
		    (lane->active || (lane->stop_pending && sequence <= lane->stop_sequence));
	if (*eligible) {
		if (lane->available.size >= sizeof(*surface)) {
			deque_pop_front(&lane->available, surface, sizeof(*surface));
			lane->surface_dispatching++;
			acquired = true;
		} else if (lane->preallocated_pool && lane->surface_capacity < GPU_ENCODE_LANE_MAX_TEXTURES &&
			   video->gpu_encoder_lane_avail_queue.size >= sizeof(*surface)) {
			deque_pop_front(&video->gpu_encoder_lane_avail_queue, surface, sizeof(*surface));
			lane->surface_capacity++;
			lane->surface_dispatching++;
			acquired = true;
#ifdef _WIN32
			const size_t reserve_remaining =
				video->gpu_encoder_lane_avail_queue.size / sizeof(struct obs_tex_frame);
			if (reserve_remaining <= GPU_ENCODE_LANE_GROWTH_LOW_WATERMARK)
				gpu_encoder_request_lane_growth_locked(video);
#endif
		} else {
#ifdef _WIN32
			if (*eligible)
				gpu_encoder_request_lane_growth_locked(video);
#endif
		}
	}
	pthread_mutex_unlock(&lane->mutex);
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
	return acquired;
}

static bool dispatch_source_to_lane(struct obs_core_video_mix *video, struct obs_gpu_encoder_lane *lane,
				    const struct obs_tex_frame *source)
{
	struct obs_tex_frame surface = {0};
	bool eligible = false;
	if (!try_acquire_lane_surface(video, lane, &surface, source->sequence, &eligible)) {
		if (!eligible)
			return true;
		/*
		 * No lane surface is available and the preallocated mix reserve is
		 * exhausted. Do not stop the encoder for ordinary queue pressure:
		 * reject this source frame before it is accepted, account for it, and
		 * let later frames resume when an NVENC completion returns a credit.
		 */
		mark_lane_backpressure_drop(lane, source->sequence, "all bounded lane texture credits were occupied");
		return true;
	}

	IDXGIKeyedMutex *keyed_mutex = (IDXGIKeyedMutex *)surface.dispatch_mutex;
	/*
	 * create_gpu_frame releases the GS constructor's initial key-zero
	 * acquisition and records the resulting free ownership boundary. Every
	 * later use returns the same resource to its next key before re-entering
	 * this pool. Reject a descriptor that is not at that released boundary.
	 */
	if (!surface.released || !keyed_mutex || !surface.dispatch_texture || surface.lock_key == UINT64_MAX) {
		pthread_mutex_lock(&lane->mutex);
		if (lane->surface_dispatching)
			lane->surface_dispatching--;
		deque_push_back(&lane->retired, &surface, sizeof(surface));
		pthread_cond_broadcast(&lane->cond);
		pthread_mutex_unlock(&lane->mutex);
		mark_lane_overflow(lane, source->sequence,
				   "The isolated GPU input texture has invalid ownership state.", false);
		return false;
	}

	const HRESULT acquire_hr = keyed_mutex->lpVtbl->AcquireSync(keyed_mutex, surface.lock_key, 0);
	if (acquire_hr == WAIT_TIMEOUT) {
		const uint64_t now_ns = os_gettime_ns();
		if (!surface.dispatch_mutex_timeout_started_ns)
			surface.dispatch_mutex_timeout_started_ns = now_ns ? now_ns : 1;
		if (surface.dispatch_mutex_timeout_count < UINT32_MAX)
			surface.dispatch_mutex_timeout_count++;

		const uint64_t started_ns = surface.dispatch_mutex_timeout_started_ns;
		const uint64_t elapsed_ns = now_ns >= started_ns ? now_ns - started_ns : 0;
		if (!gpu_encode_keyed_mutex_recovery_expired(started_ns, now_ns)) {
			/*
			 * This is a non-blocking poll miss, not an ownership transfer. Keep
			 * the exact descriptor and key, rotate it to the back of this lane's
			 * available queue, and let later source frames retry without stalling
			 * fan-out to other encoders.
			 */
			pthread_mutex_lock(&lane->mutex);
			if (lane->surface_dispatching)
				lane->surface_dispatching--;
			deque_push_back(&lane->available, &surface, sizeof(surface));
			pthread_cond_broadcast(&lane->cond);
			pthread_mutex_unlock(&lane->mutex);

			mark_lane_backpressure_drop(
				lane, source->sequence,
				"the expected keyed-mutex handoff was not ready; its surface is retained for retry");
			if (surface.dispatch_mutex_timeout_count == 1 ||
			    (surface.dispatch_mutex_timeout_count % 60) == 0) {
				blog(LOG_WARNING,
				     "GPU encoder lane '%s' is retrying isolated input texture key %llu after WAIT_TIMEOUT "
				     "(source_sequence=%llu handle=0x%08lX texture=%p keyed_mutex=%p retries=%u "
				     "unavailable_ms=%llu).",
				     lane->encoder->context.name, (unsigned long long)surface.lock_key,
				     (unsigned long long)source->sequence, (unsigned long)surface.handle,
				     surface.dispatch_texture, surface.dispatch_mutex, surface.dispatch_mutex_timeout_count,
				     (unsigned long long)(elapsed_ns / 1000000ULL));
			}
			return true;
		}

		blog(LOG_ERROR,
		     "GPU encoder lane '%s' input texture key %llu remained unavailable for %llu ms "
		     "after %u non-blocking retries (source_sequence=%llu); retiring the surface.",
		     lane->encoder->context.name, (unsigned long long)surface.lock_key,
		     (unsigned long long)(elapsed_ns / 1000000ULL), surface.dispatch_mutex_timeout_count,
		     (unsigned long long)source->sequence);
	}

	if (acquire_hr != S_OK) {
		if (acquire_hr != WAIT_TIMEOUT) {
			blog(LOG_ERROR,
			     "GPU encoder lane '%s' could not acquire input texture key %llu for sequence %llu "
			     "(handle=0x%08lX texture=%p keyed_mutex=%p HRESULT 0x%08lX).",
			     lane->encoder->context.name, (unsigned long long)surface.lock_key,
			     (unsigned long long)source->sequence, (unsigned long)surface.handle,
			     surface.dispatch_texture, surface.dispatch_mutex, (unsigned long)acquire_hr);
		}
		pthread_mutex_lock(&lane->mutex);
		if (lane->surface_dispatching)
			lane->surface_dispatching--;
		deque_push_back(&lane->retired, &surface, sizeof(surface));
		pthread_cond_broadcast(&lane->cond);
		pthread_mutex_unlock(&lane->mutex);
		mark_lane_overflow(lane, source->sequence,
				   acquire_hr == WAIT_TIMEOUT
					   ? "The isolated GPU input texture remained unavailable beyond its five-second keyed-mutex recovery window."
					   : "The isolated GPU input texture could not be acquired at its expected keyed-mutex boundary.",
				   false);
		return false;
	}

	/* A successful acquisition closes any earlier transient timeout episode. */
	surface.dispatch_mutex_timeout_started_ns = 0;
	surface.dispatch_mutex_timeout_count = 0;
	ID3D11DeviceContext *context = (ID3D11DeviceContext *)video->gpu_dispatch_context;
	const uint64_t dispatch_copy_start_ns = os_gettime_ns();
	context->lpVtbl->CopyResource(context, (ID3D11Resource *)surface.dispatch_texture,
				      (ID3D11Resource *)source->dispatch_texture);

	const uint64_t next_key = surface.lock_key + 1;
	const HRESULT release_hr = keyed_mutex->lpVtbl->ReleaseSync(keyed_mutex, next_key);
	const uint64_t dispatch_copy_ns = os_gettime_ns() - dispatch_copy_start_ns;
	if (source->sequence < 8) {
		blog(release_hr == S_OK ? LOG_INFO : LOG_ERROR,
		     "GPU encoder lane '%s' dispatcher handoff: sequence=%llu handle=0x%08lX "
		     "texture=%p keyed_mutex=%p acquired_key=%llu released_key=%llu result=0x%08lX.",
		     lane->encoder->context.name, (unsigned long long)source->sequence,
		     (unsigned long)surface.handle, surface.dispatch_texture, surface.dispatch_mutex,
		     (unsigned long long)surface.lock_key, (unsigned long long)next_key, (unsigned long)release_hr);
	}
	if (release_hr != S_OK) {
		pthread_mutex_lock(&lane->mutex);
		if (lane->surface_dispatching)
			lane->surface_dispatching--;
		deque_push_back(&lane->retired, &surface, sizeof(surface));
		pthread_cond_broadcast(&lane->cond);
		pthread_mutex_unlock(&lane->mutex);
		mark_lane_overflow(lane, source->sequence,
				   "The isolated GPU input texture could not return ownership after fan-out.", false);
		return false;
	}

	surface.lock_key = next_key;
	surface.released = true;
	surface.timestamp = source->timestamp;
	surface.sequence = source->sequence;
	surface.queued_ns = os_gettime_ns();
	surface.count = 1;

	pthread_mutex_lock(&lane->mutex);
	lane->dispatch_copy_ns_total += dispatch_copy_ns;
	if (dispatch_copy_ns > lane->dispatch_copy_ns_max)
		lane->dispatch_copy_ns_max = dispatch_copy_ns;
	lane->dispatch_copy_samples++;
	if (lane->surface_dispatching)
		lane->surface_dispatching--;
	if (lane->overflowed || lane->failed || (lane->stop_pending && source->sequence > lane->stop_sequence)) {
		deque_push_back(&lane->available, &surface, sizeof(surface));
	} else {
		deque_push_back(&lane->queue, &surface, sizeof(surface));
		lane->dispatched_sequence = source->sequence;
		const uint32_t queued = (uint32_t)(lane->queue.size / sizeof(surface));
		if (queued > lane->queue_peak)
			lane->queue_peak = queued;
		pthread_cond_signal(&lane->cond);
	}
	pthread_mutex_unlock(&lane->mutex);
	return true;
}
#else
static bool dispatch_source_to_lane(struct obs_core_video_mix *video, struct obs_gpu_encoder_lane *lane,
				    const struct obs_tex_frame *source)
{
	struct obs_tex_frame surface = {0};
	pthread_mutex_lock(&lane->mutex);
	const bool eligible = !lane->overflowed && !lane->failed &&
			      (lane->active || (lane->stop_pending && source->sequence <= lane->stop_sequence));
	if (!eligible) {
		pthread_mutex_unlock(&lane->mutex);
		return true;
	}
	if (lane->available.size < sizeof(surface)) {
		pthread_mutex_unlock(&lane->mutex);
		mark_lane_backpressure_drop(lane, source->sequence, "all bounded lane texture credits were occupied");
		return true;
	}
	deque_pop_front(&lane->available, &surface, sizeof(surface));
	pthread_mutex_unlock(&lane->mutex);

	obs_enter_graphics();
	const uint64_t dispatch_copy_start_ns = os_gettime_ns();
	gs_copy_texture(surface.tex, source->tex);
	if (surface.tex_uv != surface.tex)
		gs_copy_texture(surface.tex_uv, source->tex_uv);
	obs_leave_graphics();
	const uint64_t dispatch_copy_ns = os_gettime_ns() - dispatch_copy_start_ns;

	surface.timestamp = source->timestamp;
	surface.sequence = source->sequence;
	surface.queued_ns = os_gettime_ns();
	surface.count = 1;

	pthread_mutex_lock(&lane->mutex);
	lane->dispatch_copy_ns_total += dispatch_copy_ns;
	if (dispatch_copy_ns > lane->dispatch_copy_ns_max)
		lane->dispatch_copy_ns_max = dispatch_copy_ns;
	lane->dispatch_copy_samples++;
	if (lane->overflowed || lane->failed || (lane->stop_pending && source->sequence > lane->stop_sequence)) {
		deque_push_back(&lane->available, &surface, sizeof(surface));
	} else {
		deque_push_back(&lane->queue, &surface, sizeof(surface));
		lane->dispatched_sequence = source->sequence;
		const uint32_t queued = (uint32_t)(lane->queue.size / sizeof(surface));
		if (queued > lane->queue_peak)
			lane->queue_peak = queued;
		pthread_cond_signal(&lane->cond);
	}
	pthread_mutex_unlock(&lane->mutex);
	return true;
}
#endif

static bool dispatch_source_frame(struct obs_core_video_mix *video, struct obs_tex_frame *frame,
				  struct obs_gpu_encoder_lane **lanes, size_t lane_count)
{
	bool source_acquired = false;
	bool source_reusable = true;
	bool fanout_attempted = false;

#ifdef _WIN32
	IDXGIKeyedMutex *source_mutex = (IDXGIKeyedMutex *)frame->dispatch_mutex;
	if (!frame->released || !source_mutex || !frame->dispatch_texture || frame->lock_key == UINT64_MAX) {
		blog(LOG_ERROR, "GPU fan-out received a source texture with invalid ownership state.");
		source_reusable = false;
	} else {
		/* The producer publishes only after ReleaseSync succeeds. Poll rather
		 * than wait indefinitely: a broken keyed-mutex handoff is a mix-wide
		 * retention failure, not a reason to pin every encoder lane. */
		const HRESULT hr = source_mutex->lpVtbl->AcquireSync(source_mutex, frame->lock_key, 0);
		if (hr != S_OK) {
			blog(LOG_ERROR, "GPU fan-out could not acquire a retained source texture (0x%08lX).",
			     (unsigned long)hr);
			source_reusable = false;
		} else {
			source_acquired = true;
		}
	}
#endif

	if (source_reusable && lane_count) {
		/* Rotate the first shared-pool credit opportunity across encoder lanes. */
		fanout_attempted = true;
		const size_t first_lane = gpu_encode_round_robin_start(lane_count, frame->sequence);
		for (size_t i = 0; i < lane_count; i++) {
			const size_t lane_index = (first_lane + i) % lane_count;
			dispatch_source_to_lane(video, lanes[lane_index], frame);
		}
	}

#ifdef _WIN32
	if (source_reusable && source_acquired) {
		const uint64_t next_key = frame->lock_key + 1;
		const HRESULT hr = source_mutex->lpVtbl->ReleaseSync(source_mutex, next_key);
		if (hr != S_OK) {
			blog(LOG_ERROR, "GPU fan-out could not return a retained source texture (0x%08lX).",
			     (unsigned long)hr);
			source_reusable = false;
		} else {
			frame->lock_key = next_key;
			frame->released = true;
		}
	}
#endif

	if (!source_reusable) {
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		deque_push_back(&video->gpu_encoder_retired_queue, frame, sizeof(*frame));
		os_atomic_set_bool(&video->gpu_encoder_overflowed, true);

		/*
		 * The source descriptor was accepted by queue_frame(). If AcquireSync
		 * failed, none of its intervals reached a lane. If ReleaseSync failed,
		 * the current interval was already offered to every lane, but any
		 * coalesced intervals after it could not be dispatched.
		 */
		const uint64_t already_fanned_out = fanout_attempted ? 1 : 0;
		const uint64_t abandoned_intervals =
			frame->count > already_fanned_out ? frame->count - already_fanned_out : 0;
		if (lane_count)
			video->gpu_encoder_source_fanout_failures++;
		if (abandoned_intervals && lane_count) {
			const uint64_t first_sequence = frame->sequence + already_fanned_out;
			if (!video->gpu_encoder_source_frames_abandoned)
				video->gpu_encoder_source_first_abandoned_sequence = first_sequence;
			video->gpu_encoder_source_frames_abandoned += abandoned_intervals;
			video->gpu_encoder_source_last_abandoned_sequence = first_sequence + abandoned_intervals - 1;
		}
		video->gpu_encoder_completed_sequence =
			frame->sequence + (uint64_t)(frame->count > 0 ? frame->count - 1 : 0);
		video->gpu_encoder_active_sequence = 0;
		video->gpu_encoder_active_since_ns = 0;
		if (video->gpu_encoder_dispatching)
			video->gpu_encoder_dispatching--;
		pthread_cond_broadcast(&video->gpu_encoder_cond);
		pthread_mutex_unlock(&video->gpu_encoder_mutex);
		return false;
	}

	video_output_inc_texture_frames(video->video);

	pthread_mutex_lock(&video->gpu_encoder_mutex);
	if (--frame->count) {
		frame->timestamp += video_output_get_frame_time(video->video);
		frame->sequence++;
		deque_push_front(&video->gpu_encoder_queue, frame, sizeof(*frame));
		video_output_inc_texture_skipped_frames(video->video);
		video->gpu_encoder_completed_sequence = frame->sequence - 1;
	} else {
		if (frame->lane_reserve_loan) {
			frame->lane_reserve_loan = false;
			deque_push_back(&video->gpu_encoder_lane_avail_queue, frame, sizeof(*frame));
		} else {
			deque_push_back(&video->gpu_encoder_avail_queue, frame, sizeof(*frame));
		}
		video->gpu_encoder_completed_sequence = frame->sequence;
	}
	video->gpu_encoder_active_sequence = 0;
	video->gpu_encoder_active_since_ns = 0;
	if (video->gpu_encoder_dispatching)
		video->gpu_encoder_dispatching--;
	pthread_cond_broadcast(&video->gpu_encoder_cond);
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
	return true;
}

static void report_shared_source_overflow(struct obs_core_video_mix *video)
{
	bool report_failure = false;
	uint64_t abandoned_frames = 0;
	uint64_t first_abandoned_sequence = 0;
	uint64_t last_abandoned_sequence = 0;
	uint64_t fanout_failures = 0;
	pthread_mutex_lock(&video->gpu_encoder_mutex);

	/*
	 * queue_frame() may have reserved a source surface before overflow was
	 * detected. Do not freeze the mix-wide drain boundary until every such
	 * producer has either published its accepted descriptor or retired it.
	 */
	while ((os_atomic_load_bool(&video->gpu_encoder_overflowed) ||
		os_atomic_load_bool(&video->gpu_encode_stop)) &&
	       video->gpu_encoder_producers)
		pthread_cond_wait(&video->gpu_encoder_cond, &video->gpu_encoder_mutex);

	/* A producer may have published while the dispatcher was waiting. Let
	 * the normal FIFO path drain those accepted descriptors before stopping. */
	if (video->gpu_encoder_queue.size >= sizeof(struct obs_tex_frame)) {
		pthread_mutex_unlock(&video->gpu_encoder_mutex);
		return;
	}

	if (os_atomic_load_bool(&video->gpu_encoder_overflowed) && !video->gpu_encoder_failure_reported) {
		video->gpu_encoder_failure_reported = true;
		report_failure = true;
		abandoned_frames = video->gpu_encoder_source_frames_abandoned;
		first_abandoned_sequence = video->gpu_encoder_source_first_abandoned_sequence;
		last_abandoned_sequence = video->gpu_encoder_source_last_abandoned_sequence;
		fanout_failures = video->gpu_encoder_source_fanout_failures;
		for (size_t i = 0; i < video->gpu_encoder_lanes.num; i++) {
			struct obs_gpu_encoder_lane *lane = video->gpu_encoder_lanes.array[i];
			pthread_mutex_lock(&lane->mutex);
			if (!lane->failed && !lane->overflowed) {
				lane->overflowed = true;
				lane->stop_pending = true;
				lane->stop_sequence = video->gpu_encoder_completed_sequence;
				lane->failure_reason =
					"The shared GPU source-texture pool was exhausted. This recording was stopped after its accepted lane frames drained.";
				pthread_cond_broadcast(&lane->cond);
			}
			pthread_mutex_unlock(&lane->mutex);
		}
	}
	pthread_mutex_unlock(&video->gpu_encoder_mutex);

	if (report_failure) {
		blog(LOG_ERROR,
		     "Shared GPU source failed during fan-out: fanout_failures=%llu accepted_intervals_abandoned=%llu "
		     "source_sequence_range=%llu..%llu. Pre-admission backpressure drops are counted separately.",
		     (unsigned long long)fanout_failures, (unsigned long long)abandoned_frames,
		     (unsigned long long)first_abandoned_sequence, (unsigned long long)last_abandoned_sequence);
	}
}

static void *gpu_encode_thread(void *data)
{
	struct obs_core_video_mix *video = data;
	DARRAY(struct obs_gpu_encoder_lane *) lanes;
	da_init(lanes);
	const size_t max_lanes =
		(video->gpu_encoder_surface_budget - video->gpu_encoder_source_capacity) /
		GPU_ENCODE_LANE_MIN_TEXTURES;
	/* This allocation happens once on the dispatcher thread, never while the
	 * render producer holds the scheduler mutex. Subsequent snapshots resize
	 * only within this reserved capacity. */
	da_reserve(lanes, max_lanes);

	os_set_thread_name("obs gpu fan-out dispatcher");
	const uint64_t interval = video_output_get_frame_time(video->video);
	const char *profile_name = profile_store_name(
		obs_get_profiler_name_store(), "obs_gpu_fanout_dispatch(%g" NBSP "ms)", interval / 1000000.);
	profile_register_root(profile_name, interval);

	for (;;) {
		if (!os_atomic_load_bool(&video->gpu_encode_stop) && os_sem_wait(video->gpu_encode_semaphore) != 0) {
			/*
			 * A permanent semaphore failure must not abandon descriptors that
			 * producers already accepted. Close the producer, mark the shared
			 * scheduler failed, and enter the normal FIFO drain path; once the
			 * queue is empty report_shared_source_overflow() stops every lane.
			 */
			blog(LOG_ERROR, "GPU fan-out dispatcher semaphore wait failed; draining accepted source descriptors before stopping.");
			os_atomic_set_bool(&video->gpu_encoder_overflowed, true);
			os_atomic_set_bool(&video->gpu_encode_stop, true);
		}

		for (;;) {
			struct obs_tex_frame frame = {0};
			bool should_exit = false;

			pthread_mutex_lock(&video->gpu_encoder_mutex);
			if (video->gpu_encoder_queue.size < sizeof(frame)) {
				pthread_mutex_unlock(&video->gpu_encoder_mutex);
				report_shared_source_overflow(video);

				/*
				 * The overflow/stop reporter may have waited for producer
				 * reservations. Those producers can publish accepted descriptors
				 * while it waits, so the pre-wait empty-queue observation is stale.
				 * Recheck under the queue mutex before deciding to exit.
				 */
				pthread_mutex_lock(&video->gpu_encoder_mutex);
				const bool queue_pending = video->gpu_encoder_queue.size >= sizeof(frame);
				should_exit = os_atomic_load_bool(&video->gpu_encode_stop) &&
					      !queue_pending && !video->gpu_encoder_producers &&
					      !video->gpu_encoder_dispatching;
				pthread_mutex_unlock(&video->gpu_encoder_mutex);
				os_event_signal(video->gpu_encode_inactive);
				if (queue_pending)
					continue;
				if (should_exit)
					goto exit;
				break;
			}

			deque_pop_front(&video->gpu_encoder_queue, &frame, sizeof(frame));
			video->gpu_encoder_active_sequence = frame.sequence;
			video->gpu_encoder_active_since_ns = os_gettime_ns();
			video->gpu_encoder_dispatching++;
			da_resize(lanes, video->gpu_encoder_lanes.num);
			if (lanes.num) {
				memcpy(lanes.array, video->gpu_encoder_lanes.array,
				       lanes.num * sizeof(struct obs_gpu_encoder_lane *));
				for (size_t i = 0; i < lanes.num; i++) {
					pthread_mutex_lock(&lanes.array[i]->mutex);
					lanes.array[i]->dispatch_references++;
					pthread_mutex_unlock(&lanes.array[i]->mutex);
				}
			}
			pthread_mutex_unlock(&video->gpu_encoder_mutex);

			profile_start(profile_name);
			os_event_reset(video->gpu_encode_inactive);
			const uint64_t fanout_start_ns = os_gettime_ns();
			const bool frame_dispatched = dispatch_source_frame(video, &frame, lanes.array, lanes.num);
			const uint64_t fanout_time_ns = os_gettime_ns() - fanout_start_ns;
			pthread_mutex_lock(&video->gpu_encoder_mutex);
			video->gpu_encoder_fanout_time_ns_total += fanout_time_ns;
			video->gpu_encoder_fanout_samples++;
			if (fanout_time_ns > video->gpu_encoder_fanout_time_ns_max)
				video->gpu_encoder_fanout_time_ns_max = fanout_time_ns;
			if (!frame_dispatched)
				video->gpu_encoder_fanout_failures++;
			pthread_mutex_unlock(&video->gpu_encoder_mutex);
			for (size_t i = 0; i < lanes.num; i++) {
				pthread_mutex_lock(&lanes.array[i]->mutex);
				if (lanes.array[i]->dispatch_references)
					lanes.array[i]->dispatch_references--;
				pthread_cond_broadcast(&lanes.array[i]->cond);
				pthread_mutex_unlock(&lanes.array[i]->mutex);
			}
			profile_end(profile_name);
			profile_reenable_thread();
			os_event_signal(video->gpu_encode_inactive);

			if (os_atomic_load_bool(&video->gpu_encoder_overflowed))
				os_sem_post(video->gpu_encode_semaphore);
		}
	}

exit:
	/* Complete all uses of dispatcher-owned resources before publishing the
	 * exit boundary observed by stop_gpu_encoding_thread(). */
	os_event_signal(video->gpu_encode_inactive);
	da_free(lanes);
	pthread_mutex_lock(&video->gpu_encoder_mutex);
	video->gpu_encoder_active_sequence = 0;
	video->gpu_encoder_active_since_ns = 0;
	video->gpu_encode_thread_exited = true;
	pthread_cond_broadcast(&video->gpu_encoder_cond);
	pthread_mutex_unlock(&video->gpu_encoder_mutex);
	return NULL;
}

bool init_gpu_encoding(struct obs_core_video_mix *video)
{
	const struct video_output_info *info = video_output_get_info(video->video);
	bool semaphore_initialized = false;
	bool inactive_event_initialized = false;
	const uint64_t pixels = (uint64_t)info->width * (uint64_t)info->height;
	const uint64_t bytes_per_pixel_x2 = info->format == VIDEO_FORMAT_P010 ? 6ULL : 3ULL;
	if (!pixels || pixels > UINT64_MAX / bytes_per_pixel_x2)
		return false;

	const uint64_t payload_bytes_x2 = pixels * bytes_per_pixel_x2;
	const uint64_t frame_bytes = payload_bytes_x2 / 2ULL + payload_bytes_x2 % 2ULL;
	if (!frame_bytes)
		return false;

	uint64_t selected_budget_bytes = GPU_ENCODE_TEXTURE_BUDGET_BYTES;
#ifdef _WIN32
	/*
	 * Query the adapter backing OBS's D3D11 device, not a separately selected
	 * adapter. DXGI reports this process's local-memory usage and budget, so
	 * the recording pools share headroom with OBS rendering and other GPU work.
	 */
	video->gpu_encoder_memory_budget_valid = false;
	video->gpu_encoder_adapter_budget_bytes = 0;
	video->gpu_encoder_adapter_usage_bytes = 0;
	video->gpu_encoder_adapter_headroom_bytes = 0;
	video->gpu_encoder_pool_budget_bytes = 0;

	if (info->format == VIDEO_FORMAT_P010) {
		if (!gs_p010_available()) {
			blog(LOG_ERROR, "P010 shared-texture encoding is unavailable on this D3D11 device.");
			goto fail;
		}
	} else if (info->format == VIDEO_FORMAT_NV12) {
		if (!gs_nv12_available()) {
			blog(LOG_ERROR, "NV12 shared-texture encoding is unavailable on this D3D11 device.");
			goto fail;
		}
	} else {
		blog(LOG_ERROR, "The D3D11 GPU encoder dispatcher received an unsupported video format (%d).",
		     info->format);
		goto fail;
	}
	if (!gpu_dispatch_initialize_device(video))
		goto fail;
	if (!gpu_dispatch_init_budget_monitor(video))
		blog(LOG_WARNING,
		     "DXGI budget notifications are unavailable; the resource allocator will only use the initial lane reserve.");

	uint64_t adapter_budget_bytes = 0;
	uint64_t current_usage_bytes = 0;
	if (gpu_dispatch_query_memory_budget(video, &adapter_budget_bytes, &current_usage_bytes)) {
		video->gpu_encoder_memory_budget_valid = true;
		video->gpu_encoder_adapter_budget_bytes = adapter_budget_bytes;
		video->gpu_encoder_adapter_usage_bytes = current_usage_bytes;
		video->gpu_encoder_adapter_headroom_bytes =
			current_usage_bytes < adapter_budget_bytes ? adapter_budget_bytes - current_usage_bytes : 0;
		selected_budget_bytes = gpu_encode_select_memory_budget(
			GPU_ENCODE_TEXTURE_BUDGET_BYTES, adapter_budget_bytes, current_usage_bytes,
			GPU_ENCODE_MEMORY_RESERVE_BYTES, true);
		blog(LOG_INFO,
		     "GPU encoder texture budget: DXGI local budget=%llu MiB usage=%llu MiB headroom=%llu MiB; "
		     "reserving 64 MiB for OBS rendering/other allocations; encoder pool cap=%llu MiB.",
		     (unsigned long long)(adapter_budget_bytes / (1024ULL * 1024ULL)),
		     (unsigned long long)(current_usage_bytes / (1024ULL * 1024ULL)),
		     (unsigned long long)(video->gpu_encoder_adapter_headroom_bytes / (1024ULL * 1024ULL)),
		     (unsigned long long)(selected_budget_bytes / (1024ULL * 1024ULL)));
	} else {
		blog(LOG_WARNING,
		     "DXGI local-memory budget query is unavailable; using the fixed %llu MiB GPU encoder texture cap.",
		     (unsigned long long)(GPU_ENCODE_TEXTURE_BUDGET_BYTES / (1024ULL * 1024ULL)));
	}
#endif

	size_t surface_budget = (size_t)(selected_budget_bytes / frame_bytes);
	if (surface_budget > MAX_ENCODE_TEXTURES)
		surface_budget = MAX_ENCODE_TEXTURES;
	if (surface_budget < GPU_ENCODE_SOURCE_TEXTURE_COUNT_MIN + GPU_ENCODE_LANE_MIN_TEXTURES) {
		blog(LOG_ERROR,
		     "The available GPU memory budget cannot retain the minimum source and encoder lane textures "
		     "(available pool budget=%llu MiB, frame=%llu MiB).",
		     (unsigned long long)(selected_budget_bytes / (1024ULL * 1024ULL)),
		     (unsigned long long)(frame_bytes / (1024ULL * 1024ULL)));
		goto fail;
	}
	video->gpu_encoder_pool_budget_bytes = (uint64_t)surface_budget * frame_bytes;
	video->gpu_encoder_frame_bytes = frame_bytes;
	video->gpu_encoder_pool_allocated_bytes = 0;
	video->gpu_encoder_pool_peak_allocated_bytes = 0;
	video->gpu_encoder_pool_allocation_count = 0;
	video->gpu_encoder_pool_release_count = 0;
	video->gpu_encoder_pool_growth_requests = 0;
	video->gpu_encoder_pool_growth_successes = 0;
	video->gpu_encoder_pool_growth_failures = 0;
	video->gpu_encoder_pool_growth_budget_denials = 0;
	video->gpu_encoder_pool_trim_requested = false;
	video->gpu_encoder_allocator_growth_pending = false;

	/*
	 * Keep the source working set at eight frames and preallocate only a small
	 * shared lane reserve. The remaining pool budget is a ceiling for elastic
	 * growth, not an eager GPU allocation target.
	 */
	const size_t source_capacity = GPU_ENCODE_SOURCE_TEXTURE_COUNT_MIN;

	video->gpu_encode_stop = false;
	video->gpu_encode_thread_exited = false;
	video->gpu_encoder_next_sequence = 0;
	video->gpu_encoder_completed_sequence = 0;
	video->gpu_encoder_active_sequence = 0;
	video->gpu_encoder_active_since_ns = 0;
	video->gpu_encoder_producers = 0;
	video->gpu_encoder_dispatching = 0;
	video->gpu_encoder_fanout_time_ns_total = 0;
	video->gpu_encoder_fanout_time_ns_max = 0;
	video->gpu_encoder_fanout_samples = 0;
	video->gpu_encoder_fanout_failures = 0;
	video->gpu_encoder_source_backpressure_drops = 0;
	video->gpu_encoder_source_coalesced_intervals = 0;
	video->gpu_encoder_source_lane_reserve_loans = 0;
	video->gpu_encoder_source_backpressure_last_ns = 0;
	video->gpu_encoder_source_frames_abandoned = 0;
	video->gpu_encoder_source_first_abandoned_sequence = 0;
	video->gpu_encoder_source_last_abandoned_sequence = 0;
	video->gpu_encoder_source_fanout_failures = 0;
#ifdef _WIN32
	if (!video->gpu_encoder_memory_budget_valid) {
		video->gpu_encoder_adapter_budget_bytes = 0;
		video->gpu_encoder_adapter_usage_bytes = 0;
		video->gpu_encoder_adapter_headroom_bytes = 0;
	}
#endif
	video->gpu_encoder_surface_budget = surface_budget;
	video->gpu_encoder_surface_count = 0;
	video->gpu_encoder_source_capacity = source_capacity;

	/*
	 * Registry growth also occurs under gpu_encoder_mutex. Reserve the
	 * maximum possible lane count now, while the mix is initializing, so
	 * frame publication and lane start/stop never trigger heap growth there.
	 */
	const size_t max_lanes =
		(surface_budget - source_capacity) / GPU_ENCODE_LANE_MIN_TEXTURES;
	da_reserve(video->gpu_encoder_lanes, max_lanes);
	da_reserve(video->gpu_encoder_retired_lanes, max_lanes);
	da_reserve(video->gpu_encoders, max_lanes);

	os_atomic_set_bool(&video->gpu_encoder_overflowed, false);
	os_atomic_set_bool(&video->gpu_encoder_drain_requested, false);
	video->gpu_encoder_failure_reported = false;



	deque_reserve(&video->gpu_encoder_avail_queue, source_capacity);
	deque_reserve(&video->gpu_encoder_queue, source_capacity);
	deque_reserve(&video->gpu_encoder_retired_queue, source_capacity);
	for (size_t i = 0; i < source_capacity; i++) {
		struct obs_tex_frame frame = {0};
		if (!create_gpu_frame(video, &frame))
			goto fail;
		deque_push_back(&video->gpu_encoder_avail_queue, &frame, sizeof(frame));
		video->gpu_encoder_surface_count++;
		video->gpu_encoder_pool_allocated_bytes += frame_bytes;
		video->gpu_encoder_pool_allocation_count++;
	}
	video->gpu_encoder_pool_peak_allocated_bytes = video->gpu_encoder_pool_allocated_bytes;

size_t lane_surfaces_created = 0;
#ifdef _WIN32
	/*
	 * Preallocate a shared GS-backed lane pool with the mix. NVENC consumes
	 * each surface's native handle, while other encoder plugins can also use
	 * its GS wrappers. Output start only leases descriptors from this pool.
	 */
	const size_t lane_budget = surface_budget - source_capacity;
	size_t preallocated_lane_count = lane_budget < GPU_ENCODE_PREALLOCATED_LANE_TEXTURES
					 ? lane_budget
					 : GPU_ENCODE_PREALLOCATED_LANE_TEXTURES;
	if (preallocated_lane_count < GPU_ENCODE_LANE_MIN_TEXTURES) {
		blog(LOG_ERROR, "The GPU retention budget cannot reserve the minimum isolated NVENC lane pool.");
		goto fail;
	}
	deque_reserve(&video->gpu_encoder_lane_avail_queue, lane_budget);
	deque_reserve(&video->gpu_encoder_lane_retired_queue, lane_budget);
	for (; lane_surfaces_created < preallocated_lane_count; lane_surfaces_created++) {
		struct obs_tex_frame frame = {0};
		if (!create_gpu_lane_frame(video, &frame)) {
			blog(LOG_WARNING,
			     "Shared GPU lane preallocation stopped at %zu of %zu surfaces; keeping the successfully allocated reserve.",
			     lane_surfaces_created, preallocated_lane_count);
			break;
		}
		deque_push_back(&video->gpu_encoder_lane_avail_queue, &frame, sizeof(frame));
		video->gpu_encoder_surface_count++;
		video->gpu_encoder_pool_allocated_bytes += frame_bytes;
		video->gpu_encoder_pool_allocation_count++;
	}
	video->gpu_encoder_pool_peak_allocated_bytes = video->gpu_encoder_pool_allocated_bytes;
	if (lane_surfaces_created < GPU_ENCODE_LANE_MIN_TEXTURES) {
		blog(LOG_ERROR, "The graphics device could not allocate the minimum two shared GPU lane surfaces.");
		goto fail;
	}
#endif

	blog(LOG_INFO,
	     "GPU encoder texture pools: total=%zu source=%zu lane_reserve=%zu preallocated_lane=%zu "
	     "frame_bytes=%llu allocated_bytes=%llu peak_bytes=%llu budget_bytes=%llu (elastic lane reserve).",
	     surface_budget, source_capacity,
	     video->gpu_encoder_lane_avail_queue.size / sizeof(struct obs_tex_frame), lane_surfaces_created,
	     (unsigned long long)frame_bytes, (unsigned long long)video->gpu_encoder_pool_allocated_bytes,
	     (unsigned long long)video->gpu_encoder_pool_peak_allocated_bytes,
	     (unsigned long long)video->gpu_encoder_pool_budget_bytes);

	if (os_sem_init(&video->gpu_encode_semaphore, 0) != 0)
		goto fail;
	semaphore_initialized = true;
	if (os_event_init(&video->gpu_encode_inactive, OS_EVENT_TYPE_MANUAL) != 0)
		goto fail;
	inactive_event_initialized = true;
	if (pthread_create(&video->gpu_encode_thread, NULL, gpu_encode_thread, video) != 0)
		goto fail;

	os_event_signal(video->gpu_encode_inactive);
	video->gpu_encode_thread_initialized = true;
#ifdef _WIN32
	if (!gpu_encoder_start_allocator_thread(video))
		blog(LOG_WARNING,
		     "GPU encoder dynamic growth is disabled; the small preallocated lane reserve remains available.");
#endif
	return true;

fail:
	if (inactive_event_initialized) {
		os_event_destroy(video->gpu_encode_inactive);
		video->gpu_encode_inactive = NULL;
	}
	if (semaphore_initialized) {
		os_sem_destroy(video->gpu_encode_semaphore);
		video->gpu_encode_semaphore = NULL;
	}
	while (video->gpu_encoder_lane_avail_queue.size >= sizeof(struct obs_tex_frame)) {
		struct obs_tex_frame frame = {0};
		deque_pop_front(&video->gpu_encoder_lane_avail_queue, &frame, sizeof(frame));
		destroy_gpu_frame(&frame);
	}
	deque_free(&video->gpu_encoder_lane_avail_queue);
	while (video->gpu_encoder_avail_queue.size >= sizeof(struct obs_tex_frame)) {
		struct obs_tex_frame frame = {0};
		deque_pop_front(&video->gpu_encoder_avail_queue, &frame, sizeof(frame));
		destroy_gpu_frame(&frame);
	}
	deque_free(&video->gpu_encoder_avail_queue);
	deque_free(&video->gpu_encoder_queue);
	deque_free(&video->gpu_encoder_retired_queue);
	deque_free(&video->gpu_encoder_lane_retired_queue);
#ifdef _WIN32
	gpu_dispatch_cleanup_budget_monitor(video);
	if (video->gpu_dispatch_context) {
		((ID3D11DeviceContext *)video->gpu_dispatch_context)->lpVtbl->Release(
			(ID3D11DeviceContext *)video->gpu_dispatch_context);
		video->gpu_dispatch_context = NULL;
	}
	if (video->gpu_dispatch_device) {
		((ID3D11Device *)video->gpu_dispatch_device)->lpVtbl->Release(
			(ID3D11Device *)video->gpu_dispatch_device);
		video->gpu_dispatch_device = NULL;
	}
	if (video->gpu_dispatch_module) {
		FreeLibrary((HMODULE)video->gpu_dispatch_module);
		video->gpu_dispatch_module = NULL;
	}
#endif
	video->gpu_encoder_surface_count = 0;
	video->gpu_encoder_surface_budget = 0;
	video->gpu_encoder_source_capacity = 0;
	video->gpu_encoder_pool_budget_bytes = 0;
	video->gpu_encoder_frame_bytes = 0;
	video->gpu_encoder_pool_allocated_bytes = 0;
	video->gpu_encoder_pool_peak_allocated_bytes = 0;
	video->gpu_encoder_pool_allocation_count = 0;
	video->gpu_encoder_pool_release_count = 0;
	video->gpu_encoder_pool_growth_requests = 0;
	video->gpu_encoder_pool_growth_successes = 0;
	video->gpu_encoder_pool_growth_failures = 0;
	video->gpu_encoder_pool_growth_budget_denials = 0;
	video->gpu_encoder_pool_trim_requested = false;
	return false;
}

bool stop_gpu_encoding_thread(struct obs_core_video_mix *video)
{
	if (!video->gpu_encode_thread_initialized) {
#ifdef _WIN32
		return gpu_encoder_stop_allocator_thread(video);
#else
		return true;
#endif
	}

	if (pthread_equal(pthread_self(), video->gpu_encode_thread)) {
		blog(LOG_ERROR, "GPU fan-out dispatcher attempted to join itself.");
		return false;
	}

	os_atomic_set_bool(&video->gpu_encode_stop, true);
	os_sem_post(video->gpu_encode_semaphore);
	const int result = pthread_join(video->gpu_encode_thread, NULL);
	if (result != 0) {
		blog(LOG_ERROR, "GPU fan-out dispatcher join returned %d; waiting for its explicit exit boundary.", result);
		pthread_mutex_lock(&video->gpu_encoder_mutex);
		while (!video->gpu_encode_thread_exited)
			pthread_cond_wait(&video->gpu_encoder_cond, &video->gpu_encoder_mutex);
		pthread_mutex_unlock(&video->gpu_encoder_mutex);

		const int detach_result = pthread_detach(video->gpu_encode_thread);
		if (detach_result != 0 && detach_result != EINVAL)
			blog(LOG_WARNING, "Unable to detach exited GPU fan-out dispatcher (%d).", detach_result);
	}

	video->gpu_encode_thread_initialized = false;
#ifdef _WIN32
	if (!gpu_encoder_stop_allocator_thread(video))
		return false;
#endif
	return true;
}

/* Caller holds gpu_encoder_mutex so the pool counters form one snapshot. */
void log_gpu_encoder_source_pool_stats_locked(struct obs_core_video_mix *video, const char *reason)
{
	if (!video)
		return;

	const uint64_t fanout_average_us = video->gpu_encoder_fanout_samples
					 ? video->gpu_encoder_fanout_time_ns_total /
						   video->gpu_encoder_fanout_samples / 1000
					 : 0;
	blog(LOG_INFO,
	     "GPU encoder source-pool summary (%s): total=%zu source_capacity=%zu source_available=%zu "
	     "source_queued=%zu source_retired=%zu lane_reserve_available=%zu lane_retired=%zu loans=%llu "
	     "preacceptance_drops=%llu coalesced_intervals=%llu accepted_abandoned=%llu "
	     "fanout_failures=%llu sequence=%llu/%llu dispatching=%zu producers=%zu "
	     "fanout_us(avg/max)=%llu/%llu · pool_MiB(current/peak/cap)=%llu/%llu/%llu "
	     "DXGI_MiB(budget/usage/headroom)=%llu/%llu/%llu alloc/free=%llu/%llu "
	     "growth(request/success/fail/denied)=%llu/%llu/%llu/%llu.",
	     reason ? reason : "snapshot", video->gpu_encoder_surface_budget,
	     video->gpu_encoder_source_capacity,
	     video->gpu_encoder_avail_queue.size / sizeof(struct obs_tex_frame),
	     video->gpu_encoder_queue.size / sizeof(struct obs_tex_frame),
	     video->gpu_encoder_retired_queue.size / sizeof(struct obs_tex_frame),
	     video->gpu_encoder_lane_avail_queue.size / sizeof(struct obs_tex_frame),
	     video->gpu_encoder_lane_retired_queue.size / sizeof(struct obs_tex_frame),
	     (unsigned long long)video->gpu_encoder_source_lane_reserve_loans,
	     (unsigned long long)video->gpu_encoder_source_backpressure_drops,
	     (unsigned long long)video->gpu_encoder_source_coalesced_intervals,
	     (unsigned long long)video->gpu_encoder_source_frames_abandoned,
	     (unsigned long long)video->gpu_encoder_source_fanout_failures,
	     (unsigned long long)video->gpu_encoder_completed_sequence,
	     (unsigned long long)video->gpu_encoder_next_sequence,
	     video->gpu_encoder_dispatching, video->gpu_encoder_producers,
	     (unsigned long long)fanout_average_us,
	     (unsigned long long)(video->gpu_encoder_fanout_time_ns_max / 1000),
	     (unsigned long long)(video->gpu_encoder_pool_allocated_bytes / (1024ULL * 1024ULL)),
	     (unsigned long long)(video->gpu_encoder_pool_peak_allocated_bytes / (1024ULL * 1024ULL)),
	     (unsigned long long)(video->gpu_encoder_pool_budget_bytes / (1024ULL * 1024ULL)),
	     (unsigned long long)(video->gpu_encoder_adapter_budget_bytes / (1024ULL * 1024ULL)),
	     (unsigned long long)(video->gpu_encoder_adapter_usage_bytes / (1024ULL * 1024ULL)),
	     (unsigned long long)(video->gpu_encoder_adapter_headroom_bytes / (1024ULL * 1024ULL)),
	     (unsigned long long)video->gpu_encoder_pool_allocation_count,
	     (unsigned long long)video->gpu_encoder_pool_release_count,
	     (unsigned long long)video->gpu_encoder_pool_growth_requests,
	     (unsigned long long)video->gpu_encoder_pool_growth_successes,
	     (unsigned long long)video->gpu_encoder_pool_growth_failures,
	     (unsigned long long)video->gpu_encoder_pool_growth_budget_denials);
}

void free_gpu_encoding(struct obs_core_video_mix *video)
{
	if (video->gpu_encode_thread_initialized || video->gpu_encoder_allocator_thread_initialized) {
		blog(LOG_ERROR, "Refusing to free GPU encoder resources while the dispatcher or resource allocator is still running.");
		return;
	}
	log_gpu_encoder_source_pool_stats_locked(video, "mix_teardown");

	if (video->gpu_encode_semaphore) {
		os_sem_destroy(video->gpu_encode_semaphore);
		video->gpu_encode_semaphore = NULL;
	}
	if (video->gpu_encode_inactive) {
		os_event_destroy(video->gpu_encode_inactive);
		video->gpu_encode_inactive = NULL;
	}

#define free_deque(x)                                                                    \
	do {                                                                             \
		while (x.size >= sizeof(struct obs_tex_frame)) {                         \
			struct obs_tex_frame frame = {0};                                   \
			deque_pop_front(&x, &frame, sizeof(frame));                          \
			destroy_gpu_frame(&frame);                                            \
		}                                                                        \
		deque_free(&x);                                                          \
	} while (false)

	free_deque(video->gpu_encoder_queue);
	free_deque(video->gpu_encoder_avail_queue);
	free_deque(video->gpu_encoder_retired_queue);
	free_deque(video->gpu_encoder_lane_avail_queue);
	free_deque(video->gpu_encoder_lane_retired_queue);
#undef free_deque

#ifdef _WIN32
	gpu_dispatch_cleanup_budget_monitor(video);
	if (video->gpu_dispatch_context) {
		((ID3D11DeviceContext *)video->gpu_dispatch_context)->lpVtbl->Release(
			(ID3D11DeviceContext *)video->gpu_dispatch_context);
		video->gpu_dispatch_context = NULL;
	}
	if (video->gpu_dispatch_device) {
		((ID3D11Device *)video->gpu_dispatch_device)->lpVtbl->Release(
			(ID3D11Device *)video->gpu_dispatch_device);
		video->gpu_dispatch_device = NULL;
	}
	if (video->gpu_dispatch_module) {
		FreeLibrary((HMODULE)video->gpu_dispatch_module);
		video->gpu_dispatch_module = NULL;
	}
#endif
	video->gpu_encoder_surface_count = 0;
	video->gpu_encoder_surface_budget = 0;
	video->gpu_encoder_source_capacity = 0;
	video->gpu_encoder_adapter_budget_bytes = 0;
	video->gpu_encoder_adapter_usage_bytes = 0;
	video->gpu_encoder_adapter_headroom_bytes = 0;
	video->gpu_encoder_pool_budget_bytes = 0;
	video->gpu_encoder_frame_bytes = 0;
	video->gpu_encoder_pool_allocated_bytes = 0;
	video->gpu_encoder_pool_peak_allocated_bytes = 0;
	video->gpu_encoder_pool_allocation_count = 0;
	video->gpu_encoder_pool_release_count = 0;
	video->gpu_encoder_pool_growth_requests = 0;
	video->gpu_encoder_pool_growth_successes = 0;
	video->gpu_encoder_pool_growth_failures = 0;
	video->gpu_encoder_pool_growth_budget_denials = 0;
	video->gpu_encoder_pool_trim_requested = false;
	video->gpu_encoder_memory_budget_valid = false;
	da_free(video->gpu_encoder_lanes);
	da_free(video->gpu_encoder_retired_lanes);
	da_free(video->gpu_encoders);
}

