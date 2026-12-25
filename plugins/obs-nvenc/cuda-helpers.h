#pragma once

#include <obs-module.h>

#include <ffnvcodec/dynlink_cuda.h>

/* Missing from FFmpeg headers */
typedef CUresult CUDAAPI tcuMemHostRegister(void *p, size_t bytesize, unsigned int Flags);
typedef CUresult CUDAAPI tcuMemHostUnregister(void *p);

#define CUDA_ERROR_INVALID_GRAPHICS_CONTEXT 219
#define CUDA_ARRAY3D_SURFACE_LDST 0x02
#ifndef CUDA_ARRAY3D_VIDEO_ENCODE_DECODE
#define CUDA_ARRAY3D_VIDEO_ENCODE_DECODE 0x100
#endif

typedef struct CudaFunctions {
	tcuInit *cuInit;

	tcuDeviceGetCount *cuDeviceGetCount;
	tcuDeviceGet *cuDeviceGet;
	tcuDeviceGetAttribute *cuDeviceGetAttribute;

	tcuCtxCreate_v2 *cuCtxCreate;
	tcuCtxDestroy_v2 *cuCtxDestroy;
	tcuCtxPushCurrent_v2 *cuCtxPushCurrent;
	tcuCtxPopCurrent_v2 *cuCtxPopCurrent;

	tcuArray3DCreate *cuArray3DCreate;
	tcuArrayDestroy *cuArrayDestroy;
	tcuMemcpy2D_v2 *cuMemcpy2D;
	tcuMemcpy2DAsync_v2 *cuMemcpy2DAsync;
	tcuStreamCreate *cuStreamCreate;
	tcuStreamDestroy_v2 *cuStreamDestroy;
	tcuStreamSynchronize *cuStreamSynchronize;
	tcuMemAllocPitch_v2 *cuMemAllocPitch;
	tcuMemFree_v2 *cuMemFree;

	tcuGetErrorName *cuGetErrorName;
	tcuGetErrorString *cuGetErrorString;

	tcuMemHostRegister *cuMemHostRegister;
	tcuMemHostUnregister *cuMemHostUnregister;

#ifndef _WIN32
	tcuGLGetDevices_v2 *cuGLGetDevices;
	tcuGraphicsGLRegisterImage *cuGraphicsGLRegisterImage;
	tcuGraphicsUnregisterResource *cuGraphicsUnregisterResource;
	tcuGraphicsMapResources *cuGraphicsMapResources;
	tcuGraphicsUnmapResources *cuGraphicsUnmapResources;
	tcuGraphicsSubResourceGetMappedArray *cuGraphicsSubResourceGetMappedArray;
#endif
} CudaFunctions;

extern CudaFunctions *cu;

bool init_cuda(obs_encoder_t *encoder);
bool cuda_get_error_desc(CUresult res, const char **name, const char **desc);

struct nvenc_data;
bool cuda_error_check(struct nvenc_data *enc, CUresult res, const char *func, const char *call);

/* CUDA error handling */
#define CU_FAILED(call)                                        \
	if (!cuda_error_check(enc, call, __FUNCTION__, #call)) \
		return false;

#define CU_CHECK(call)                                           \
	if (!cuda_error_check(enc, call, __FUNCTION__, #call)) { \
		success = false;                                 \
		goto unmap;                                      \
	}
