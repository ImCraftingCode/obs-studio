#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * IDXGIKeyedMutex::AcquireSync reports these wait results directly rather than
 * wrapping them in a failing HRESULT. Keep this classifier platform-neutral so
 * its result handling can be exercised without a D3D11 device.
 */
enum nvenc_d3d11_keyed_mutex_result {
	NVENC_D3D11_KEYED_MUTEX_ACQUIRED,
	NVENC_D3D11_KEYED_MUTEX_TIMEOUT,
	NVENC_D3D11_KEYED_MUTEX_ABANDONED,
	NVENC_D3D11_KEYED_MUTEX_DEVICE_LOST,
	NVENC_D3D11_KEYED_MUTEX_ERROR,
};

static inline enum nvenc_d3d11_keyed_mutex_result
nvenc_d3d11_classify_keyed_mutex_result(uint32_t result)
{
	switch (result) {
	case UINT32_C(0x00000000): /* WAIT_OBJECT_0 / S_OK */
		return NVENC_D3D11_KEYED_MUTEX_ACQUIRED;
	case UINT32_C(0x00000102): /* WAIT_TIMEOUT */
		return NVENC_D3D11_KEYED_MUTEX_TIMEOUT;
	case UINT32_C(0x00000080): /* WAIT_ABANDONED */
		return NVENC_D3D11_KEYED_MUTEX_ABANDONED;
	case UINT32_C(0x887A0005): /* DXGI_ERROR_DEVICE_REMOVED */
	case UINT32_C(0x887A0006): /* DXGI_ERROR_DEVICE_HUNG */
	case UINT32_C(0x887A0007): /* DXGI_ERROR_DEVICE_RESET */
	case UINT32_C(0x887A0020): /* DXGI_ERROR_DRIVER_INTERNAL_ERROR */
		return NVENC_D3D11_KEYED_MUTEX_DEVICE_LOST;
	default:
		return NVENC_D3D11_KEYED_MUTEX_ERROR;
	}
}

static inline bool nvenc_d3d11_keyed_mutex_retryable(uint32_t result, uint32_t attempts,
						     uint32_t maximum_attempts)
{
	return nvenc_d3d11_classify_keyed_mutex_result(result) == NVENC_D3D11_KEYED_MUTEX_TIMEOUT &&
	       maximum_attempts != 0 && attempts < maximum_attempts;
}
