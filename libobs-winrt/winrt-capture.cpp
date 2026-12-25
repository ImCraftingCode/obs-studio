#include "winrt-capture.h"

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <util/platform.h>

#if defined(WDK_NTDDI_VERSION) && (WDK_NTDDI_VERSION >= 0x0A000010)
#define WINRT_MIN_UPDATE_INTERVAL
#endif

extern "C" EXPORT BOOL winrt_capture_supported()
try {
	/* no contract for IGraphicsCaptureItemInterop, verify 10.0.18362.0 */
	return winrt::Windows::Foundation::Metadata::ApiInformation::IsApiContractPresent(
		L"Windows.Foundation.UniversalApiContract", 8);
} catch (const winrt::hresult_error &err) {
	blog(LOG_ERROR, "winrt_capture_supported (0x%08X): %s", err.code().value,
	     winrt::to_string(err.message()).c_str());
	return false;
} catch (...) {
	blog(LOG_ERROR, "winrt_capture_supported (0x%08X)", winrt::to_hresult().value);
	return false;
}

#ifdef WINRT_MIN_UPDATE_INTERVAL
static inline winrt::Windows::Foundation::TimeSpan calculate_min_interval()
{
	obs_video_info ovi{};
	if (!obs_get_video_info(&ovi) || !ovi.fps_num)
		return winrt::Windows::Foundation::TimeSpan{0};

	const uint64_t frame_interval_hns = util_mul_div64(ovi.fps_den, 10000000ULL, ovi.fps_num);
	return winrt::Windows::Foundation::TimeSpan{static_cast<int64_t>(frame_interval_hns / 2)};
}
#endif

extern "C" EXPORT BOOL winrt_capture_cursor_toggle_supported()
try {
	return winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
		L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled");
} catch (const winrt::hresult_error &err) {
	blog(LOG_ERROR, "winrt_capture_cursor_toggle_supported (0x%08X): %s", err.code().value,
	     winrt::to_string(err.message()).c_str());
	return false;
} catch (...) {
	blog(LOG_ERROR, "winrt_capture_cursor_toggle_supported (0x%08X)", winrt::to_hresult().value);
	return false;
}

template<typename T>
static winrt::com_ptr<T> GetDXGIInterfaceFromObject(winrt::Windows::Foundation::IInspectable const &object)
{
	auto access = object.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
	winrt::com_ptr<T> result;
	winrt::check_hresult(access->GetInterface(winrt::guid_of<T>(), result.put_void()));
	return result;
}

static bool get_client_box(HWND window, uint32_t width, uint32_t height, D3D11_BOX *client_box)
{
	RECT client_rect{}, window_rect{};
	POINT upper_left{};

	/* check iconic (minimized) twice, ABA is very unlikely */
	bool client_box_available = !IsIconic(window) && GetClientRect(window, &client_rect) && !IsIconic(window) &&
				    (client_rect.right > 0) && (client_rect.bottom > 0) &&
				    (DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &window_rect,
							   sizeof(window_rect)) == S_OK) &&
				    ClientToScreen(window, &upper_left);
	if (client_box_available) {
		const uint32_t left = (upper_left.x > window_rect.left) ? (upper_left.x - window_rect.left) : 0;
		client_box->left = left;

		const uint32_t top = (upper_left.y > window_rect.top) ? (upper_left.y - window_rect.top) : 0;
		client_box->top = top;

		uint32_t texture_width = 1;
		if (width > left) {
			texture_width = std::min(width - left, (uint32_t)client_rect.right);
		}

		uint32_t texture_height = 1;
		if (height > top) {
			texture_height = std::min(height - top, (uint32_t)client_rect.bottom);
		}

		client_box->right = left + texture_width;
		client_box->bottom = top + texture_height;

		client_box->front = 0;
		client_box->back = 1;

		client_box_available = (client_box->right <= width) && (client_box->bottom <= height);
	}

	return client_box_available;
}

static DXGI_FORMAT get_pixel_format(HWND window, HMONITOR monitor, BOOL force_sdr)
{
	static constexpr DXGI_FORMAT sdr_format = DXGI_FORMAT_B8G8R8A8_UNORM;

	if (force_sdr) {
		return sdr_format;
	}

	if (window) {
		monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
	}

	return (monitor && gs_is_monitor_hdr(monitor)) ? DXGI_FORMAT_R16G16B16A16_FLOAT : sdr_format;
}

static constexpr int frame_pool_buffer_count = 2;
static constexpr uint64_t wgc_stats_log_interval_ns = 5000000000ULL;

struct winrt_capture {
	HWND window;
	BOOL client_area;
	BOOL force_sdr;
	HMONITOR monitor;
	DXGI_FORMAT format;

	bool capture_cursor;
	BOOL cursor_visible;

	gs_texture_t *texture;
	bool texture_written;
	uint64_t last_poll_time = 0;
	std::atomic<uint64_t> wgc_polls{0};
	std::atomic<uint64_t> wgc_empty_polls{0};
	std::atomic<uint64_t> wgc_frames_dequeued{0};
	std::atomic<uint64_t> wgc_frames_superseded{0};
	std::atomic<uint64_t> wgc_compositor_age_samples{0};
	std::atomic<uint64_t> wgc_compositor_age_total_ns{0};
	std::atomic<uint64_t> wgc_compositor_age_max_ns{0};
	std::atomic<uint64_t> wgc_compositor_age_last_ns{0};
	std::atomic<uint64_t> wgc_invalid_compositor_times{0};
	std::atomic<uint64_t> wgc_last_stats_log_ns{0};
	winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
	winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice device{nullptr};
	ComPtr<ID3D11DeviceContext> context;
	winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool frame_pool{nullptr};
	winrt::Windows::Graphics::Capture::GraphicsCaptureSession session{nullptr};
	winrt::Windows::Graphics::SizeInt32 last_size;
	winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker closed;

	uint32_t texture_width;
	uint32_t texture_height;
	D3D11_BOX client_box;

	std::shared_ptr<std::atomic_bool> active = std::make_shared<std::atomic_bool>(false);
	struct winrt_capture *next;

	static void update_atomic_max(std::atomic<uint64_t> &current_max, uint64_t value)
	{
		uint64_t current = current_max.load(std::memory_order_relaxed);
		while (current < value &&
		       !current_max.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
		}
	}

	void log_stats_if_due(bool force = false)
	{
		const uint64_t now_ns = os_gettime_ns();
		uint64_t last_log_ns = wgc_last_stats_log_ns.load(std::memory_order_relaxed);
		if (!force && last_log_ns && now_ns >= last_log_ns &&
		    now_ns - last_log_ns < wgc_stats_log_interval_ns)
			return;
		if (!force && !wgc_last_stats_log_ns.compare_exchange_strong(last_log_ns, now_ns,
									      std::memory_order_relaxed))
			return;
		if (force)
			wgc_last_stats_log_ns.store(now_ns, std::memory_order_relaxed);

		const uint64_t age_samples = wgc_compositor_age_samples.load(std::memory_order_relaxed);
		const uint64_t age_total_ns = wgc_compositor_age_total_ns.load(std::memory_order_relaxed);
		blog(LOG_INFO,
		     "WGC capture stats: polls=%llu empty_polls=%llu frames_dequeued=%llu "
		     "locally_superseded=%llu compositor_to_copy_age_us(avg/max/last)=%llu/%llu/%llu "
		     "age_samples=%llu invalid_compositor_times=%llu.",
		     (unsigned long long)wgc_polls.load(std::memory_order_relaxed),
		     (unsigned long long)wgc_empty_polls.load(std::memory_order_relaxed),
		     (unsigned long long)wgc_frames_dequeued.load(std::memory_order_relaxed),
		     (unsigned long long)wgc_frames_superseded.load(std::memory_order_relaxed),
		     (unsigned long long)(age_samples ? age_total_ns / age_samples / 1000ULL : 0),
		     (unsigned long long)(wgc_compositor_age_max_ns.load(std::memory_order_relaxed) / 1000ULL),
		     (unsigned long long)(wgc_compositor_age_last_ns.load(std::memory_order_relaxed) / 1000ULL),
		     (unsigned long long)age_samples,
		     (unsigned long long)wgc_invalid_compositor_times.load(std::memory_order_relaxed));
	}

	void copy_next_frame()
	{
		const uint64_t frame_time = obs_get_video_frame_time();
		if (frame_time == last_poll_time)
			return;
		last_poll_time = frame_time;

		if (!frame_pool)
			return;

		wgc_polls.fetch_add(1, std::memory_order_relaxed);
		bool recreate_frame_pool = false;
		winrt::Windows::Graphics::SizeInt32 frame_content_size{};
		DXGI_FORMAT frame_format = format;

		try {
			{
				auto frame = frame_pool.TryGetNextFrame();
				if (!frame) {
					wgc_empty_polls.fetch_add(1, std::memory_order_relaxed);
					log_stats_if_due();
					return;
				}
				wgc_frames_dequeued.fetch_add(1, std::memory_order_relaxed);

				/* Drain the bounded pool and retain only its newest frame. */
				for (int i = 1; i < frame_pool_buffer_count; ++i) {
					auto next_frame = frame_pool.TryGetNextFrame();
					if (!next_frame)
						break;

					wgc_frames_dequeued.fetch_add(1, std::memory_order_relaxed);
					wgc_frames_superseded.fetch_add(1, std::memory_order_relaxed);
					frame = next_frame;
				}

				frame_content_size = frame.ContentSize();
				winrt::com_ptr<ID3D11Texture2D> frame_surface =
					GetDXGIInterfaceFromObject<ID3D11Texture2D>(frame.Surface());

				/* GetDesc provides the backing surface size; ContentSize bounds valid content. */
				D3D11_TEXTURE2D_DESC desc{};
				frame_surface->GetDesc(&desc);

				/* SystemRelativeTime and os_gettime_ns share the QPC clock domain. */
				const int64_t compositor_time_100ns = frame.SystemRelativeTime().count();
				const uint64_t now_time_100ns = os_gettime_ns() / 100ULL;
				if (compositor_time_100ns > 0 && (uint64_t)compositor_time_100ns <= now_time_100ns &&
				    now_time_100ns - (uint64_t)compositor_time_100ns <=
						std::numeric_limits<uint64_t>::max() / 100ULL) {
					const uint64_t age_ns =
						(now_time_100ns - (uint64_t)compositor_time_100ns) * 100ULL;
					wgc_compositor_age_samples.fetch_add(1, std::memory_order_relaxed);
					wgc_compositor_age_total_ns.fetch_add(age_ns, std::memory_order_relaxed);
					wgc_compositor_age_last_ns.store(age_ns, std::memory_order_relaxed);
					update_atomic_max(wgc_compositor_age_max_ns, age_ns);
				} else {
					wgc_invalid_compositor_times.fetch_add(1, std::memory_order_relaxed);
				}

				if (frame_content_size.Width <= 0 || frame_content_size.Height <= 0)
					return;

				const uint32_t frame_width =
					std::min(desc.Width, static_cast<uint32_t>(frame_content_size.Width));
				const uint32_t frame_height =
					std::min(desc.Height, static_cast<uint32_t>(frame_content_size.Height));

				if (desc.Format != get_pixel_format(window, monitor, force_sdr)) {
					active->store(false);
					return;
				}

				if (!client_area || get_client_box(window, frame_width, frame_height, &client_box)) {
					if (client_area) {
						texture_width = client_box.right - client_box.left;
						texture_height = client_box.bottom - client_box.top;
					} else {
						texture_width = frame_width;
						texture_height = frame_height;
					}

					if (texture && (texture_width != gs_texture_get_width(texture) ||
							texture_height != gs_texture_get_height(texture))) {
						gs_texture_destroy(texture);
						texture = nullptr;
						texture_written = false;
					}

					if (!texture) {
						const gs_color_format color_format =
							desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? GS_RGBA16F : GS_BGRA;
						texture = gs_texture_create(texture_width, texture_height, color_format, 1, NULL, 0);
					}

					if (texture) {
						if (client_area) {
							context->CopySubresourceRegion((ID3D11Texture2D *)gs_texture_get_obj(texture), 0, 0, 0,
										       0, frame_surface.get(), 0, &client_box);
						} else if (frame_width == desc.Width && frame_height == desc.Height) {
							context->CopyResource((ID3D11Texture2D *)gs_texture_get_obj(texture),
									      frame_surface.get());
						} else {
							const D3D11_BOX content_box = {0, 0, 0, frame_width, frame_height, 1};
							context->CopySubresourceRegion((ID3D11Texture2D *)gs_texture_get_obj(texture), 0,
										       0, 0, 0, frame_surface.get(), 0, &content_box);
						}

						texture_written = true;
					}
				}

				recreate_frame_pool = frame_content_size.Width != last_size.Width ||
						      frame_content_size.Height != last_size.Height;
				frame_format = desc.Format;
			}

			/* Return checked-out frames before Recreate discards pending frames. */
			if (recreate_frame_pool) {
				frame_pool.Recreate(
					device, static_cast<winrt::Windows::Graphics::DirectX::DirectXPixelFormat>(frame_format),
					frame_pool_buffer_count, frame_content_size);
				format = frame_format;
				last_size = frame_content_size;
			}
			log_stats_if_due();
		} catch (const winrt::hresult_error &err) {
			log_stats_if_due();
			blog(LOG_ERROR, "WGC frame processing (0x%08X): %s", err.code().value,
			     winrt::to_string(err.message()).c_str());
			active->store(false);
		} catch (...) {
			log_stats_if_due();
			blog(LOG_ERROR, "WGC frame processing (0x%08X)", winrt::to_hresult().value);
			active->store(false);
		}
	}

};

static struct winrt_capture *capture_list;

static void winrt_capture_device_loss_release(void *data)
{
	winrt_capture *capture = static_cast<winrt_capture *>(data);
	capture->active->store(false);
	capture->texture_written = false;
	capture->closed.revoke();

	try {
		capture->frame_pool.Close();
	} catch (winrt::hresult_error &err) {
		blog(LOG_ERROR, "Direct3D11CaptureFramePool::Close (0x%08X): %s", err.code().value,
		     winrt::to_string(err.message()).c_str());
	} catch (...) {
		blog(LOG_ERROR, "Direct3D11CaptureFramePool::Close (0x%08X)", winrt::to_hresult().value);
	}

	try {
		capture->session.Close();
	} catch (winrt::hresult_error &err) {
		blog(LOG_ERROR, "GraphicsCaptureSession::Close (0x%08X): %s", err.code().value,
		     winrt::to_string(err.message()).c_str());
	} catch (...) {
		blog(LOG_ERROR, "GraphicsCaptureSession::Close (0x%08X)", winrt::to_hresult().value);
	}

	capture->session = nullptr;
	capture->frame_pool = nullptr;
	capture->context = nullptr;
	capture->device = nullptr;
	capture->item = nullptr;
}

static bool winrt_capture_border_toggle_supported()
try {
	return winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
		L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired");
} catch (const winrt::hresult_error &err) {
	blog(LOG_ERROR, "winrt_capture_border_toggle_supported (0x%08X): %s", err.code().value,
	     winrt::to_string(err.message()).c_str());
	return false;
} catch (...) {
	blog(LOG_ERROR, "winrt_capture_border_toggle_supported (0x%08X)", winrt::to_hresult().value);
	return false;
}

static winrt::Windows::Graphics::Capture::GraphicsCaptureItem
winrt_capture_create_item(IGraphicsCaptureItemInterop *const interop_factory, HWND window, HMONITOR monitor)
{
	winrt::Windows::Graphics::Capture::GraphicsCaptureItem item = {nullptr};
	if (window) {
		try {
			const HRESULT hr = interop_factory->CreateForWindow(
				window, winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
				reinterpret_cast<void **>(winrt::put_abi(item)));
			if (FAILED(hr)) {
				blog(LOG_ERROR, "CreateForWindow (0x%08X)", hr);
			}
		} catch (winrt::hresult_error &err) {
			blog(LOG_ERROR, "CreateForWindow (0x%08X): %s", err.code().value,
			     winrt::to_string(err.message()).c_str());
		} catch (...) {
			blog(LOG_ERROR, "CreateForWindow (0x%08X)", winrt::to_hresult().value);
		}
	} else {
		assert(monitor);

		try {
			const HRESULT hr = interop_factory->CreateForMonitor(
				monitor, winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
				reinterpret_cast<void **>(winrt::put_abi(item)));
			if (FAILED(hr)) {
				blog(LOG_ERROR, "CreateForMonitor (0x%08X)", hr);
			}
		} catch (winrt::hresult_error &err) {
			blog(LOG_ERROR, "CreateForMonitor (0x%08X): %s", err.code().value,
			     winrt::to_string(err.message()).c_str());
		} catch (...) {
			blog(LOG_ERROR, "CreateForMonitor (0x%08X)", winrt::to_hresult().value);
		}
	}

	return item;
}

static void winrt_capture_device_loss_rebuild(void *device_void, void *data)
try {
	winrt_capture *capture = static_cast<winrt_capture *>(data);
	if (!capture || !device_void)
		return;

	auto activation_factory =
		winrt::get_activation_factory<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>();
	auto interop_factory = activation_factory.as<IGraphicsCaptureItemInterop>();
	winrt::Windows::Graphics::Capture::GraphicsCaptureItem item =
		winrt_capture_create_item(interop_factory.get(), capture->window, capture->monitor);
	if (!item)
		return;

	ID3D11Device *const d3d_device = static_cast<ID3D11Device *>(device_void);
	ComPtr<IDXGIDevice> dxgi_device;
	HRESULT hr = d3d_device->QueryInterface(&dxgi_device);
	if (FAILED(hr)) {
		blog(LOG_ERROR, "Failed to get DXGI device (0x%08X)", hr);
		return;
	}

	winrt::com_ptr<IInspectable> inspectable;
	hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(), inspectable.put());
	if (FAILED(hr)) {
		blog(LOG_ERROR, "Failed to get WinRT device (0x%08X)", hr);
		return;
	}

	const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice device =
		inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
	const winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool frame_pool =
		winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
			device, static_cast<winrt::Windows::Graphics::DirectX::DirectXPixelFormat>(capture->format),
			frame_pool_buffer_count, capture->last_size);
	const winrt::Windows::Graphics::Capture::GraphicsCaptureSession session = frame_pool.CreateCaptureSession(item);

#ifdef WINRT_MIN_UPDATE_INTERVAL
	if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
		    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
		try {
			session.MinUpdateInterval(calculate_min_interval());
		} catch (const winrt::hresult_error &err) {
			blog(LOG_WARNING, "GraphicsCaptureSession::MinUpdateInterval (0x%08X): %s", err.code().value,
			     winrt::to_string(err.message()).c_str());
		}
	}
#endif

	if (winrt_capture_border_toggle_supported()) {
		winrt::Windows::Graphics::Capture::GraphicsCaptureAccess::RequestAccessAsync(
			winrt::Windows::Graphics::Capture::GraphicsCaptureAccessKind::Borderless)
			.get();
		session.IsBorderRequired(false);
	}

	if (winrt_capture_cursor_toggle_supported())
		session.IsCursorCaptureEnabled(capture->capture_cursor && capture->cursor_visible);

	capture->item = item;
	capture->active->store(true);
	capture->closed = item.Closed(winrt::auto_revoke,
		[active = capture->active](
			winrt::Windows::Graphics::Capture::GraphicsCaptureItem const &,
			winrt::Windows::Foundation::IInspectable const &) { active->store(false); });
	capture->device = device;
	d3d_device->GetImmediateContext(&capture->context);
	capture->frame_pool = frame_pool;
	capture->session = session;

	try {
		session.StartCapture();
	} catch (const winrt::hresult_error &err) {
		capture->active->store(false);
		blog(LOG_ERROR, "StartCapture (0x%08X): %s", err.code().value, winrt::to_string(err.message()).c_str());
	} catch (...) {
		capture->active->store(false);
		blog(LOG_ERROR, "StartCapture (0x%08X)", winrt::to_hresult().value);
	}
} catch (const winrt::hresult_error &err) {
	if (data)
		static_cast<winrt_capture *>(data)->active->store(false);
	blog(LOG_ERROR, "winrt_capture_device_loss_rebuild (0x%08X): %s", err.code().value,
	     winrt::to_string(err.message()).c_str());
} catch (...) {
	if (data)
		static_cast<winrt_capture *>(data)->active->store(false);
	blog(LOG_ERROR, "winrt_capture_device_loss_rebuild (0x%08X)", winrt::to_hresult().value);
}

static struct winrt_capture *winrt_capture_init_internal(BOOL cursor, HWND window, BOOL client_area, BOOL force_sdr,
							 HMONITOR monitor)
try {
	ID3D11Device *const d3d_device = (ID3D11Device *)gs_get_device_obj();
	ComPtr<IDXGIDevice> dxgi_device;

	HRESULT hr = d3d_device->QueryInterface(&dxgi_device);
	if (FAILED(hr)) {
		blog(LOG_ERROR, "Failed to get DXGI device");
		return nullptr;
	}

	winrt::com_ptr<IInspectable> inspectable;
	hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(), inspectable.put());
	if (FAILED(hr)) {
		blog(LOG_ERROR, "Failed to get WinRT device");
		return nullptr;
	}

	auto activation_factory =
		winrt::get_activation_factory<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>();
	auto interop_factory = activation_factory.as<IGraphicsCaptureItemInterop>();
	winrt::Windows::Graphics::Capture::GraphicsCaptureItem item =
		winrt_capture_create_item(interop_factory.get(), window, monitor);
	if (!item) {
		return nullptr;
	}

	const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice device =
		inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
	const winrt::Windows::Graphics::SizeInt32 size = item.Size();
	const DXGI_FORMAT format = get_pixel_format(window, monitor, force_sdr);
	const winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool frame_pool =
		winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
			device, static_cast<winrt::Windows::Graphics::DirectX::DirectXPixelFormat>(format), frame_pool_buffer_count, size);
	const winrt::Windows::Graphics::Capture::GraphicsCaptureSession session = frame_pool.CreateCaptureSession(item);

#ifdef WINRT_MIN_UPDATE_INTERVAL
	if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
		    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
		try {
			session.MinUpdateInterval(calculate_min_interval());
		} catch (const winrt::hresult_error &err) {
			blog(LOG_WARNING, "GraphicsCaptureSession::MinUpdateInterval (0x%08X): %s", err.code().value,
			     winrt::to_string(err.message()).c_str());
		}
	}
#endif

	if (winrt_capture_border_toggle_supported()) {
		winrt::Windows::Graphics::Capture::GraphicsCaptureAccess::RequestAccessAsync(
			winrt::Windows::Graphics::Capture::GraphicsCaptureAccessKind::Borderless)
			.get();
		session.IsBorderRequired(false);
	}

	/* disable cursor capture if possible since ours performs better */
	const BOOL cursor_toggle_supported = winrt_capture_cursor_toggle_supported();
	if (cursor_toggle_supported) {
		session.IsCursorCaptureEnabled(cursor);
	}

	auto capture = std::make_unique<winrt_capture>();
	capture->window = window;
	capture->client_area = client_area;
	capture->force_sdr = force_sdr;
	capture->monitor = monitor;
	capture->format = format;
	capture->capture_cursor = cursor && cursor_toggle_supported;
	capture->cursor_visible = cursor;
	capture->item = item;
	capture->device = device;
	d3d_device->GetImmediateContext(&capture->context);
	capture->frame_pool = frame_pool;
	capture->session = session;
	capture->last_size = size;
	capture->active->store(true);
	capture->closed = item.Closed(winrt::auto_revoke,
		[active = capture->active](
			winrt::Windows::Graphics::Capture::GraphicsCaptureItem const &,
			winrt::Windows::Foundation::IInspectable const &) { active->store(false); });
	session.StartCapture();

	capture->next = capture_list;
	capture_list = capture.get();

	gs_device_loss callbacks;
	callbacks.device_loss_release = winrt_capture_device_loss_release;
	callbacks.device_loss_rebuild = winrt_capture_device_loss_rebuild;
	callbacks.data = capture.get();
	gs_register_loss_callbacks(&callbacks);

	return capture.release();

} catch (const winrt::hresult_error &err) {
	blog(LOG_ERROR, "winrt_capture_init (0x%08X): %s", err.code().value, winrt::to_string(err.message()).c_str());
	return nullptr;
} catch (...) {
	blog(LOG_ERROR, "winrt_capture_init (0x%08X)", winrt::to_hresult().value);
	return nullptr;
}

extern "C" EXPORT struct winrt_capture *winrt_capture_init_window(BOOL cursor, HWND window, BOOL client_area,
								  BOOL force_sdr)
{
	return winrt_capture_init_internal(cursor, window, client_area, force_sdr, NULL);
}

extern "C" EXPORT struct winrt_capture *winrt_capture_init_monitor(BOOL cursor, HMONITOR monitor, BOOL force_sdr)
{
	return winrt_capture_init_internal(cursor, NULL, false, force_sdr, monitor);
}

extern "C" EXPORT void winrt_capture_free(struct winrt_capture *capture)
{
	if (!capture)
		return;

	/* Pointer-to-pointer walk so head and interior removal share one path.
	 * Stop at the end of the list; a missing live pointer is not torn down. */
	struct winrt_capture **link = &capture_list;
	while (*link && *link != capture)
		link = &(*link)->next;

	if (!*link) {
		blog(LOG_WARNING, "winrt_capture_free: capture %p is not in the capture list",
		     static_cast<void *>(capture));
		return;
	}

	*link = capture->next;
	capture->next = nullptr;
	capture->log_stats_if_due(true);

	obs_enter_graphics();
	gs_unregister_loss_callbacks(capture);
	gs_texture_destroy(capture->texture);
	obs_leave_graphics();

	capture->closed.revoke();

	try {
		if (capture->frame_pool) {
			capture->frame_pool.Close();
		}
	} catch (winrt::hresult_error &err) {
		blog(LOG_ERROR, "Direct3D11CaptureFramePool::Close (0x%08X): %s", err.code().value,
		     winrt::to_string(err.message()).c_str());
	} catch (...) {
		blog(LOG_ERROR, "Direct3D11CaptureFramePool::Close (0x%08X)", winrt::to_hresult().value);
	}

	try {
		if (capture->session) {
			capture->session.Close();
		}
	} catch (winrt::hresult_error &err) {
		blog(LOG_ERROR, "GraphicsCaptureSession::Close (0x%08X): %s", err.code().value,
		     winrt::to_string(err.message()).c_str());
	} catch (...) {
		blog(LOG_ERROR, "GraphicsCaptureSession::Close (0x%08X)", winrt::to_hresult().value);
	}

	delete capture;
}

extern "C" EXPORT BOOL winrt_capture_active(const struct winrt_capture *capture)
{
	return capture && capture->active->load() ? TRUE : FALSE;
}

extern "C" EXPORT BOOL winrt_capture_show_cursor(struct winrt_capture *capture, BOOL visible)
{
	BOOL success = FALSE;

	try {
		if (capture->capture_cursor) {
			if (capture->cursor_visible != visible) {
				capture->session.IsCursorCaptureEnabled(visible);
				capture->cursor_visible = visible;
			}
		}

		success = TRUE;
	} catch (winrt::hresult_error &err) {
		blog(LOG_ERROR, "GraphicsCaptureSession::IsCursorCaptureEnabled (0x%08X): %s", err.code().value,
		     winrt::to_string(err.message()).c_str());
	} catch (...) {
		blog(LOG_ERROR, "GraphicsCaptureSession::IsCursorCaptureEnabled (0x%08X)", winrt::to_hresult().value);
	}

	return success;
}

extern "C" EXPORT enum gs_color_space winrt_capture_get_color_space(const struct winrt_capture *capture)
{
	return (capture->format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? GS_CS_709_EXTENDED : GS_CS_SRGB;
}

extern "C" EXPORT void winrt_capture_render(struct winrt_capture *capture)
{
	if (!capture || !capture->active->load())
		return;

	capture->copy_next_frame();

	if (capture->texture_written) {
		const char *tech_name = "Draw";
		float multiplier = 1.f;
		const gs_color_space current_space = gs_get_color_space();
		if (capture->format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
			switch (current_space) {
			case GS_CS_SRGB:
			case GS_CS_SRGB_16F:
				tech_name = "DrawMultiplyTonemap";
				multiplier = 80.f / obs_get_video_sdr_white_level();
				break;
			case GS_CS_709_EXTENDED:
				tech_name = "DrawMultiply";
				multiplier = 80.f / obs_get_video_sdr_white_level();
			}
		} else if (current_space == GS_CS_709_SCRGB) {
			tech_name = "DrawMultiply";
			multiplier = obs_get_video_sdr_white_level() / 80.f;
		}

		gs_effect_t *const effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
		gs_technique_t *tech = gs_effect_get_technique(effect, tech_name);

		const bool previous = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(true);

		gs_blend_state_push();
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

		gs_texture_t *const texture = capture->texture;
		gs_effect_set_texture_srgb(gs_effect_get_param_by_name(effect, "image"), texture);
		gs_effect_set_float(gs_effect_get_param_by_name(effect, "multiplier"), multiplier);

		const size_t passes = gs_technique_begin(tech);
		for (size_t i = 0; i < passes; i++) {
			if (gs_technique_begin_pass(tech, i)) {
				gs_draw_sprite(texture, 0, 0, 0);

				gs_technique_end_pass(tech);
			}
		}
		gs_technique_end(tech);

		gs_blend_state_pop();

		gs_enable_framebuffer_srgb(previous);
	}
}

extern "C" EXPORT uint32_t winrt_capture_width(const struct winrt_capture *capture)
{
	return capture ? capture->texture_width : 0;
}

extern "C" EXPORT uint32_t winrt_capture_height(const struct winrt_capture *capture)
{
	return capture ? capture->texture_height : 0;
}

extern "C" EXPORT void winrt_capture_thread_start()
{
	struct winrt_capture *capture = capture_list;
	void *const device = gs_get_device_obj();
	while (capture) {
		winrt_capture_device_loss_rebuild(device, capture);
		capture = capture->next;
	}
}

extern "C" EXPORT void winrt_capture_thread_stop()
{
	struct winrt_capture *capture = capture_list;
	while (capture) {
		winrt_capture_device_loss_release(capture);
		capture = capture->next;
	}
}
