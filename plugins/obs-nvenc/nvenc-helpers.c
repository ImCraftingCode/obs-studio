#include "obs-nvenc.h"
#include "nvenc-helpers.h"

#include <stdio.h>

#include <util/config-file.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/pipe.h>
#include <util/threading.h>

static void *nvenc_lib = NULL;
static pthread_mutex_t init_mutex = PTHREAD_MUTEX_INITIALIZER;
NV_ENCODE_API_FUNCTION_LIST nv = {NV_ENCODE_API_FUNCTION_LIST_VER};
NV_CREATE_INSTANCE_FUNC nv_create_instance = NULL;

/* Will be populated with results from obs-nvenc-test */
static struct encoder_caps encoder_capabilities[3];
static struct encoder_caps *encoder_device_capabilities;
static bool codec_supported[3];
static int num_devices;
static int *encoder_device_indices;
static int driver_version_major;
static int driver_version_minor;

#define error(format, ...) blog(LOG_ERROR, "[obs-nvenc] " format, ##__VA_ARGS__)

bool nv_fail2(obs_encoder_t *encoder, void *session, const char *format, ...)
{
	UNUSED_PARAMETER(session);

	struct dstr message = {0};
	struct dstr error_message = {0};

	va_list args;
	va_start(args, format);
	dstr_vprintf(&message, format, args);
	va_end(args);

	dstr_printf(&error_message, "NVENC Error: %s", message.array);
	obs_encoder_set_last_error(encoder, error_message.array);
	error("%s", error_message.array);

	dstr_free(&error_message);
	dstr_free(&message);

	return true;
}

bool nv_failed2(obs_encoder_t *encoder, void *session, NVENCSTATUS err, const char *func, const char *call)
{
	struct dstr error_message = {0};
	const char *nvenc_error = NULL;

	if (err == NV_ENC_SUCCESS)
		return false;

	if (session) {
		nvenc_error = nv.nvEncGetLastErrorString(session);
		if (nvenc_error) {
			// Some NVENC errors begin with :: which looks
			// odd to users. Strip it off.
			while (*nvenc_error == ':')
				nvenc_error++;
		}
	}

	switch (err) {
	case NV_ENC_ERR_OUT_OF_MEMORY:
	case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY:
		obs_encoder_set_last_error(encoder, obs_module_text("TooManySessions"));
		break;

	case NV_ENC_ERR_NO_ENCODE_DEVICE:
	case NV_ENC_ERR_UNSUPPORTED_DEVICE:
		obs_encoder_set_last_error(encoder, obs_module_text("UnsupportedDevice"));
		break;

	case NV_ENC_ERR_INVALID_VERSION:
		obs_encoder_set_last_error(encoder, obs_module_text("OutdatedDriver"));
		break;

	default:
		if (nvenc_error && *nvenc_error) {
			dstr_printf(&error_message, "NVENC Error: %s (%s)", nvenc_error, nv_error_name(err));
		} else {

			dstr_printf(&error_message, "NVENC Error: %s: %s failed: %d (%s)", func, call, (int)err,
				    nv_error_name(err));
		}
		obs_encoder_set_last_error(encoder, error_message.array);
		dstr_free(&error_message);
		break;
	}

	if (nvenc_error && *nvenc_error) {
		error("%s: %s failed: %d (%s): %s", func, call, (int)err, nv_error_name(err), nvenc_error);
	} else {
		error("%s: %s failed: %d (%s)", func, call, (int)err, nv_error_name(err));
	}
	return true;
}

#define NV_FAILED(e, x) nv_failed2(e, NULL, x, __FUNCTION__, #x)

bool load_nvenc_lib(void)
{
#if defined(_M_ARM64)
	nvenc_lib = os_dlopen("nvEncodeAPI.dll");
#elif defined(_WIN32)
	nvenc_lib = os_dlopen("nvEncodeAPI64.dll");
#else
	nvenc_lib = os_dlopen("libnvidia-encode.so.1");
#endif
	return nvenc_lib != NULL;
}

static void *load_nv_func(const char *func)
{
	void *func_ptr = os_dlsym(nvenc_lib, func);
	if (!func_ptr) {
		error("Could not load function: %s", func);
	}
	return func_ptr;
}

typedef NVENCSTATUS(NVENCAPI *NV_MAX_VER_FUNC)(uint32_t *);

static uint32_t get_nvenc_ver(void)
{
	static NV_MAX_VER_FUNC nv_max_ver = NULL;
	static bool failed = false;
	static uint32_t ver = 0;

	if (!failed && ver)
		return ver;

	if (!nv_max_ver) {
		if (failed)
			return 0;

		nv_max_ver = (NV_MAX_VER_FUNC)load_nv_func("NvEncodeAPIGetMaxSupportedVersion");
		if (!nv_max_ver) {
			failed = true;
			return 0;
		}
	}

	if (nv_max_ver(&ver) != NV_ENC_SUCCESS) {
		return 0;
	}
	return ver;
}

const char *nv_error_name(NVENCSTATUS err)
{
#define RETURN_CASE(x) \
	case x:        \
		return #x

	switch (err) {
		RETURN_CASE(NV_ENC_SUCCESS);
		RETURN_CASE(NV_ENC_ERR_NO_ENCODE_DEVICE);
		RETURN_CASE(NV_ENC_ERR_UNSUPPORTED_DEVICE);
		RETURN_CASE(NV_ENC_ERR_INVALID_ENCODERDEVICE);
		RETURN_CASE(NV_ENC_ERR_INVALID_DEVICE);
		RETURN_CASE(NV_ENC_ERR_DEVICE_NOT_EXIST);
		RETURN_CASE(NV_ENC_ERR_INVALID_PTR);
		RETURN_CASE(NV_ENC_ERR_INVALID_EVENT);
		RETURN_CASE(NV_ENC_ERR_INVALID_PARAM);
		RETURN_CASE(NV_ENC_ERR_INVALID_CALL);
		RETURN_CASE(NV_ENC_ERR_OUT_OF_MEMORY);
		RETURN_CASE(NV_ENC_ERR_ENCODER_NOT_INITIALIZED);
		RETURN_CASE(NV_ENC_ERR_UNSUPPORTED_PARAM);
		RETURN_CASE(NV_ENC_ERR_LOCK_BUSY);
		RETURN_CASE(NV_ENC_ERR_NOT_ENOUGH_BUFFER);
		RETURN_CASE(NV_ENC_ERR_INVALID_VERSION);
		RETURN_CASE(NV_ENC_ERR_MAP_FAILED);
		RETURN_CASE(NV_ENC_ERR_NEED_MORE_INPUT);
		RETURN_CASE(NV_ENC_ERR_ENCODER_BUSY);
		RETURN_CASE(NV_ENC_ERR_EVENT_NOT_REGISTERD);
		RETURN_CASE(NV_ENC_ERR_GENERIC);
		RETURN_CASE(NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY);
		RETURN_CASE(NV_ENC_ERR_UNIMPLEMENTED);
		RETURN_CASE(NV_ENC_ERR_RESOURCE_REGISTER_FAILED);
		RETURN_CASE(NV_ENC_ERR_RESOURCE_NOT_REGISTERED);
		RETURN_CASE(NV_ENC_ERR_RESOURCE_NOT_MAPPED);
		RETURN_CASE(NV_ENC_ERR_NEED_MORE_OUTPUT);
	}
#undef RETURN_CASE

	return "Unknown Error";
}

static inline bool init_nvenc_internal(obs_encoder_t *encoder)
{
	static bool initialized = false;
	static bool success = false;

	if (initialized)
		return success;
	initialized = true;

	uint32_t ver = get_nvenc_ver();
	if (ver == 0) {
		obs_encoder_set_last_error(encoder, "Missing NvEncodeAPIGetMaxSupportedVersion, check "
						    "your video card drivers are up to date.");
		return false;
	}

	if (ver < NVCODEC_CONFIGURED_VERSION) {
		obs_encoder_set_last_error(encoder, obs_module_text("OutdatedDriver"));

		error("Current driver version does not support this NVENC "
		      "version, please upgrade your driver");
		return false;
	}

	nv_create_instance = (NV_CREATE_INSTANCE_FUNC)load_nv_func("NvEncodeAPICreateInstance");
	if (!nv_create_instance) {
		obs_encoder_set_last_error(encoder, "Missing NvEncodeAPICreateInstance, check "
						    "your video card drivers are up to date.");
		return false;
	}

	if (NV_FAILED(encoder, nv_create_instance(&nv))) {
		return false;
	}

	success = true;
	return true;
}

bool init_nvenc(obs_encoder_t *encoder)
{
	bool success;

	pthread_mutex_lock(&init_mutex);
	success = init_nvenc_internal(encoder);
	pthread_mutex_unlock(&init_mutex);

	return success;
}

struct encoder_caps *get_encoder_caps(enum codec_type codec)
{
	if (codec < CODEC_H264 || codec > CODEC_AV1)
		return NULL;
	return &encoder_capabilities[codec];
}

struct encoder_caps *get_encoder_caps_for_device(enum codec_type codec, int encoder_device_index)
{
	if (codec < CODEC_H264 || codec > CODEC_AV1 || !encoder_device_capabilities ||
	    encoder_device_index < 0 || encoder_device_index >= num_devices)
		return NULL;

	return &encoder_device_capabilities[(size_t)encoder_device_index * 3 + (size_t)codec];
}

int num_encoder_devices(void)
{
	return num_devices;
}

int encoder_cuda_device_index(int encoder_device_index)
{
	if (!encoder_device_indices || encoder_device_index < 0 || encoder_device_index >= num_devices)
		return -1;

	return encoder_device_indices[encoder_device_index];
}

bool is_codec_supported(enum codec_type codec)
{
	return codec >= CODEC_H264 && codec <= CODEC_AV1 && codec_supported[codec];
}

bool is_codec_supported_for_device(enum codec_type codec, int encoder_device_index)
{
	struct encoder_caps *caps = get_encoder_caps_for_device(codec, encoder_device_index);
	return caps && caps->codec_supported;
}

bool has_broken_split_encoding(void)
{
	/* CBR padding and tearing artifacts with split encoding are fixed in
	 * driver versions 555+, previous ones should be considered broken. */
	return driver_version_major < 555;
}

static void read_codec_caps(config_t *config, const char *section, struct encoder_caps *caps,
			    bool update_global_support, enum codec_type codec)
{
	memset(caps, 0, sizeof(*caps));
	caps->codec_supported = config_has_user_value(config, section, "codec_supported") &&
				config_get_bool(config, section, "codec_supported");
	if (update_global_support)
		codec_supported[codec] = caps->codec_supported;
	if (!caps->codec_supported)
		return;

	caps->rate_control_modes = (int)config_get_int(config, section, "rate_control_modes");
	caps->profile_mask = (uint32_t)config_get_int(config, section, "profile_mask");
	caps->bframes = (int)config_get_int(config, section, "bframes");
	caps->bref_modes = (int)config_get_int(config, section, "bref");
	caps->engines = (int)config_get_int(config, section, "engines");
	caps->max_width = (int)config_get_int(config, section, "max_width");
	caps->max_height = (int)config_get_int(config, section, "max_height");
	caps->temporal_filter = (int)config_get_int(config, section, "temporal_filter");
	caps->lookahead_level = (int)config_get_int(config, section, "lookahead_level");

	caps->dyn_bitrate = config_get_bool(config, section, "dynamic_bitrate");
	caps->lookahead = config_get_bool(config, section, "lookahead");
	caps->lossless = config_get_bool(config, section, "lossless");
	caps->temporal_aq = config_get_bool(config, section, "temporal_aq");
	caps->iterative_encoding = config_get_bool(config, section, "iterative_encoding");
	caps->recon_output = config_get_bool(config, section, "recon_output");
	static const char *const tune_mask_keys[] = {
		"hq_preset_mask", "ll_preset_mask", "ull_preset_mask",
	};
	static const char *const zero_reorder_mask_keys[] = {
		"hq_zero_reorder_delay_mask", "ll_zero_reorder_delay_mask", "ull_zero_reorder_delay_mask",
	};
	for (size_t i = 0; i < 3; i++) {
		caps->tune_preset_mask[i] = (uint32_t)config_get_int(config, section, tune_mask_keys[i]);
		caps->zero_reorder_delay_preset_mask[i] =
			(uint32_t)config_get_int(config, section, zero_reorder_mask_keys[i]);
	}
	caps->uhq_preset_mask = (uint32_t)config_get_int(config, section, "uhq_preset_mask");
	caps->uhq_hierarchical_preset_mask =
		(uint32_t)config_get_int(config, section, "uhq_hierarchical_preset_mask");
	static const char *const uhq_bframe_keys[] = {
		"uhq_p1_bframes", "uhq_p2_bframes", "uhq_p3_bframes", "uhq_p4_bframes",
		"uhq_p5_bframes", "uhq_p6_bframes", "uhq_p7_bframes",
	};
	for (size_t i = 0; i < sizeof(uhq_bframe_keys) / sizeof(uhq_bframe_keys[0]); i++)
		caps->uhq_bframes[i] = (int)config_get_int(config, section, uhq_bframe_keys[i]);
	caps->ten_bit = config_get_bool(config, section, "10bit");
	caps->four_four_four = config_get_bool(config, section, "yuv_444");
	caps->four_two_two = config_get_bool(config, section, "yuv_422");
	caps->uhq = config_get_bool(config, section, "uhq");
}

static bool nvenc_check(void)
{
#ifdef _WIN32
	char *test_exe = os_get_executable_path_ptr("obs-nvenc-test.exe");
#else
	char *test_exe = os_get_executable_path_ptr("obs-nvenc-test");
#endif
	os_process_args_t *args;
	struct dstr caps_str = {0};
	config_t *config = NULL;
	bool success = false;

	blog(LOG_INFO, "[obs-nvenc] Launching capability test: %s", test_exe);

	args = os_process_args_create(test_exe);

	os_process_pipe_t *pp = os_process_pipe_create2(args, "r");
	if (!pp) {
		blog(LOG_WARNING, "[NVENC] Failed to launch the NVENC "
				  "test process I guess");
		goto fail;
	}

	for (;;) {
		char data[2048];
		size_t len = os_process_pipe_read(pp, (uint8_t *)data, sizeof(data));
		if (!len)
			break;

		dstr_ncat(&caps_str, data, len);
	}

	int test_exit_code = os_process_pipe_destroy(pp);
	pp = NULL;

	blog(LOG_INFO,
	     "[obs-nvenc] Capability test exited with code %d (0x%08X), stdout: %zu bytes.",
	     test_exit_code, (unsigned int)test_exit_code, caps_str.len);

	if (dstr_is_empty(&caps_str)) {
		blog(LOG_WARNING,
		     "[NVENC] Capability test returned no stdout (exit code %d / 0x%08X).",
		     test_exit_code, (unsigned int)test_exit_code);
		goto fail;
	}

	if (config_open_string(&config, caps_str.array) != 0) {
		blog(LOG_WARNING, "[NVENC] Failed to open config string");
		goto fail;
	}

	success = config_get_bool(config, "general", "nvenc_supported");
	if (!success) {
		const char *error = config_get_string(config, "general", "reason");
		blog(LOG_WARNING, "[NVENC] Test process failed: %s", error ? error : "unknown");
		goto fail;
	}

	const int supported_devices = (int)config_get_int(config, "general", "nvenc_devices");
	const int cuda_devices = (int)config_get_int(config, "general", "cuda_devices");
	if (supported_devices <= 0 || supported_devices > cuda_devices) {
		error("NVENC test returned an invalid supported-device count (%d of %d CUDA devices).",
		      supported_devices, cuda_devices);
		success = false;
		goto fail;
	}

	int *device_indices = bzalloc(sizeof(*device_indices) * (size_t)supported_devices);
	struct encoder_caps *device_capabilities =
		bzalloc(sizeof(*device_capabilities) * (size_t)supported_devices * 3);
	if (!device_indices || !device_capabilities) {
		error("Failed to allocate NVENC device capability data.");
		bfree(device_indices);
		bfree(device_capabilities);
		success = false;
		goto fail;
	}
	for (int idx = 0; idx < supported_devices; idx++) {
		char key[64];
		snprintf(key, sizeof(key), "nvenc_device_%d_cuda_index", idx);
		if (!config_has_user_value(config, "general", key)) {
			error("NVENC test did not report the CUDA index for supported device %d.", idx);
			bfree(device_indices);
			bfree(device_capabilities);
			success = false;
			goto fail;
		}

		const int cuda_index = (int)config_get_int(config, "general", key);
		if (cuda_index < 0 || cuda_index >= cuda_devices) {
			error("NVENC test reported an invalid CUDA index (%d) for supported device %d.", cuda_index, idx);
			bfree(device_indices);
			bfree(device_capabilities);
			success = false;
			goto fail;
		}

		for (int previous = 0; previous < idx; previous++) {
			if (device_indices[previous] == cuda_index) {
				error("NVENC test reported duplicate CUDA index %d.", cuda_index);
				bfree(device_indices);
				bfree(device_capabilities);
				success = false;
				goto fail;
			}
		}

		device_indices[idx] = cuda_index;
	}

	for (int device_idx = 0; device_idx < supported_devices; device_idx++) {
		const int cuda_index = device_indices[device_idx];
		for (int codec_idx = CODEC_H264; codec_idx <= CODEC_AV1; codec_idx++) {
			char section[64];
			const char *codec_name = codec_idx == CODEC_H264 ? "h264" :
						 (codec_idx == CODEC_HEVC ? "hevc" : "av1");
			snprintf(section, sizeof(section), "device.%d.%s", cuda_index, codec_name);
			read_codec_caps(config, section,
					&device_capabilities[(size_t)device_idx * 3 + (size_t)codec_idx],
					false, (enum codec_type)codec_idx);
		}
	}

	bfree(encoder_device_indices);
	bfree(encoder_device_capabilities);
	encoder_device_indices = device_indices;
	encoder_device_capabilities = device_capabilities;
	num_devices = supported_devices;

	read_codec_caps(config, "h264", &encoder_capabilities[CODEC_H264], true, CODEC_H264);
	read_codec_caps(config, "hevc", &encoder_capabilities[CODEC_HEVC], true, CODEC_HEVC);
	read_codec_caps(config, "av1", &encoder_capabilities[CODEC_AV1], true, CODEC_AV1);

	const char *nvenc_ver = config_get_string(config, "general", "nvenc_ver");
	const char *cuda_ver = config_get_string(config, "general", "cuda_ver");
	const char *driver_ver = config_get_string(config, "general", "driver_ver");
	/* Parse out major/minor for some brokenness checks  */
	sscanf(driver_ver, "%d.%d", &driver_version_major, &driver_version_minor);

	blog(LOG_INFO,
	     "[obs-nvenc] NVENC version: %d.%d (compiled) / %s (driver), "
	     "CUDA driver version: %s, AV1 supported: %s",
	     NVCODEC_CONFIGURED_VERSION >> 4, NVCODEC_CONFIGURED_VERSION & 0xf, nvenc_ver, cuda_ver,
	     codec_supported[CODEC_AV1] ? "true" : "false");

fail:
	if (config)
		config_close(config);

	bfree(test_exe);
	dstr_free(&caps_str);
	os_process_args_destroy(args);

	return success;
}

static const char *nvenc_check_name = "nvenc_check";
bool nvenc_supported(void)
{
	bool success;

	profile_start(nvenc_check_name);
	success = load_nvenc_lib() && nvenc_check();
	profile_end(nvenc_check_name);

	return success;
}

void obs_nvenc_load(void)
{
	pthread_mutex_init(&init_mutex, NULL);
	register_encoders();
	register_compat_encoders();
}

void obs_nvenc_unload(void)
{
	bfree(encoder_device_indices);
	encoder_device_indices = NULL;
	bfree(encoder_device_capabilities);
	encoder_device_capabilities = NULL;
	num_devices = 0;
	pthread_mutex_destroy(&init_mutex);
}
