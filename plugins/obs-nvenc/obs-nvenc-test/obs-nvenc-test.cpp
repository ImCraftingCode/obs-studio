#include <string_view>
#include <unordered_map>
#include <vector>
#include <chrono>
#include <future>
#include <cstring>
#include "../nvenc-codec-helpers.h"
#include "../nvenc-iterative-selection.h"
#include "../nvenc-capability-helpers.h"
#include "../nvenc-busy-policy.h"
#include "../nvenc-d3d11-ownership.h"

#include <ffnvcodec/nvEncodeAPI.h>
#include <ffnvcodec/dynlink_loader.h>

/*
 * Utility to check for NVENC support and capabilities.
 * Will check all GPUs and return INI-formatted results based on highest capability of all devices.
 */

using namespace std;
using namespace std::chrono_literals;

static CudaFunctions *cu = nullptr;
static NvencFunctions *nvenc = nullptr;

NV_ENCODE_API_FUNCTION_LIST nv = {NV_ENCODE_API_FUNCTION_LIST_VER};
static constexpr uint32_t NVENC_CONFIGURED_VERSION = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;

#if NVENCAPI_MAJOR_VERSION > 13 || (NVENCAPI_MAJOR_VERSION == 13 && NVENCAPI_MINOR_VERSION >= 1)
#define NVENC_13_1_OR_LATER
#endif

/* NVML stuff */
#define NVML_SUCCESS 0
#define NVML_DEVICE_UUID_V2_BUFFER_SIZE 96
#define NVML_DEVICE_NAME_V2_BUFFER_SIZE 96
#define NVML_SYSTEM_DRIVER_VERSION_BUFFER_SIZE 80

typedef int nvmlReturn_t;
typedef struct nvmlDevice *nvmlDevice_t;

typedef enum nvmlEncoderType {
	NVML_ENCODER_QUERY_H264,
	NVML_ENCODER_QUERY_HEVC,
	NVML_ENCODER_QUERY_AV1,
	NVML_ENCODER_QUERY_UNKNOWN
} nvmlEncoderType_t;

typedef nvmlReturn_t (*NVML_GET_DRIVER_VER_FUNC)(char *, unsigned int);
typedef nvmlReturn_t (*NVML_INIT_V2)();
typedef nvmlReturn_t (*NVML_SHUTDOWN)();
typedef nvmlReturn_t (*NVML_GET_HANDLE_BY_BUS_ID)(const char *, nvmlDevice_t *);
typedef nvmlReturn_t (*NVML_GET_DEVICE_UUID)(nvmlDevice_t, char *, unsigned);
typedef nvmlReturn_t (*NVML_GET_DEVICE_NAME)(nvmlDevice_t, char *, unsigned);
typedef nvmlReturn_t (*NVML_GET_DEVICE_PCIE_GEN)(nvmlDevice_t, unsigned *);
typedef nvmlReturn_t (*NVML_GET_DEVICE_PCIE_WIDTH)(nvmlDevice_t, unsigned *);
typedef nvmlReturn_t (*NVML_GET_DEVICE_NAME)(nvmlDevice_t, char *, unsigned);
typedef nvmlReturn_t (*NVML_GET_DEVICE_ARCHITECTURE)(nvmlDevice_t, unsigned *);
typedef nvmlReturn_t (*NVML_GET_ENCODER_SESSIONS)(nvmlDevice_t, unsigned *, void *);
typedef nvmlReturn_t (*NVML_GET_ENCODER_CAPACITY)(nvmlDevice_t, nvmlEncoderType, unsigned *);
typedef nvmlReturn_t (*NVML_GET_ENCODER_UTILISATION)(nvmlDevice_t, unsigned *, unsigned *);

/* Values from NVML's public nvmlDeviceArchitecture_t definitions. */
constexpr uint32_t NVML_DEVICE_ARCH_KEPLER = 2;

const unordered_map<uint32_t, const string_view> arch_to_name = {
	{NVML_DEVICE_ARCH_KEPLER, "Kepler"},
	{3, "Maxwell"},
	{4, "Pascal"},
	{5, "Volta"},
	{6, "Turing"},
	{7, "Ampere"},
	{8, "Ada"},
	{9, "Hopper"},
	{10, "Blackwell"},
	{13, "Rubin"},
};

/* List of capabilities to be queried per codec */
static const vector<pair<NV_ENC_CAPS, string>> capabilities = {
	{NV_ENC_CAPS_NUM_MAX_BFRAMES, "bframes"},
	{NV_ENC_CAPS_SUPPORTED_RATECONTROL_MODES, "rate_control_modes"},
	{NV_ENC_CAPS_SUPPORT_LOSSLESS_ENCODE, "lossless"},
	{NV_ENC_CAPS_SUPPORT_LOOKAHEAD, "lookahead"},
	{NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ, "temporal_aq"},
	{NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE, "dynamic_bitrate"},
	{NV_ENC_CAPS_SUPPORT_10BIT_ENCODE, "10bit"},
	{NV_ENC_CAPS_SUPPORT_BFRAME_REF_MODE, "bref"},
	{NV_ENC_CAPS_NUM_ENCODER_ENGINES, "engines"},
	{NV_ENC_CAPS_SUPPORT_YUV444_ENCODE, "yuv_444"},
	{NV_ENC_CAPS_WIDTH_MAX, "max_width"},
	{NV_ENC_CAPS_HEIGHT_MAX, "max_height"},
#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 2)
	/* SDK 12.2+ features */
	{NV_ENC_CAPS_SUPPORT_TEMPORAL_FILTER, "temporal_filter"},
	{NV_ENC_CAPS_SUPPORT_LOOKAHEAD_LEVEL, "lookahead_level"},
	{NV_ENC_CAPS_SUPPORT_UNIDIRECTIONAL_B, "unidirectional_b"},
#endif
#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 1)
	/* SDK 12.1+ iterative-encoding/reconstruction support. */
	{NV_ENC_CAPS_DISABLE_ENC_STATE_ADVANCE, "iterative_encoding"},
	{NV_ENC_CAPS_OUTPUT_RECON_SURFACE, "recon_output"},
#endif
#if NVENCAPI_MAJOR_VERSION >= 13
	/* SDK 13.0+ features */
	{NV_ENC_CAPS_SUPPORT_YUV422_ENCODE, "yuv_422"},
#endif
};

static const vector<pair<string_view, GUID>> codecs = {{"h264", NV_ENC_CODEC_H264_GUID},
						       {"hevc", NV_ENC_CODEC_HEVC_GUID},
						       {"av1", NV_ENC_CODEC_AV1_GUID}};

typedef unordered_map<string, unordered_map<string, int>> codec_caps_map;

static uint32_t nvenc_profile_mask_for_guid(const string &codec_name, const GUID &profile_guid)
{
	if (codec_name == "h264") {
		if (memcmp(&profile_guid, &NV_ENC_H264_PROFILE_BASELINE_GUID, sizeof(GUID)) == 0)
			return NVENC_PROFILE_BASELINE;
		if (memcmp(&profile_guid, &NV_ENC_H264_PROFILE_MAIN_GUID, sizeof(GUID)) == 0)
			return NVENC_PROFILE_MAIN;
		if (memcmp(&profile_guid, &NV_ENC_H264_PROFILE_HIGH_GUID, sizeof(GUID)) == 0)
			return NVENC_PROFILE_HIGH;
		if (memcmp(&profile_guid, &NV_ENC_H264_PROFILE_HIGH_10_GUID, sizeof(GUID)) == 0)
			return NVENC_PROFILE_HIGH10;
	} else if (codec_name == "hevc") {
		if (memcmp(&profile_guid, &NV_ENC_HEVC_PROFILE_MAIN_GUID, sizeof(GUID)) == 0)
			return NVENC_PROFILE_MAIN;
		if (memcmp(&profile_guid, &NV_ENC_HEVC_PROFILE_MAIN10_GUID, sizeof(GUID)) == 0)
			return NVENC_PROFILE_MAIN10;
	} else if (codec_name == "av1") {
		if (memcmp(&profile_guid, &NV_ENC_AV1_PROFILE_MAIN_GUID, sizeof(GUID)) == 0)
			return NVENC_PROFILE_MAIN;
	}

	return 0;
}

struct device_info {
	string pci_id;
	string nvml_uuid;
	string cuda_uuid;
	string name;

	uint32_t architecture;
	uint32_t pcie_gen;
	uint32_t pcie_width;

	uint32_t encoder_sessions;
	uint32_t utilisation;
	uint32_t sample_period;
	uint32_t capacity_h264;
	uint32_t capacity_hevc;
	uint32_t capacity_av1;

	codec_caps_map caps;
};

/* RAII wrappers to make my life a little easier. */
struct NVML {
	NVML_INIT_V2 init;
	NVML_SHUTDOWN shutdown;
	NVML_GET_DRIVER_VER_FUNC getDriverVersion;
	NVML_GET_HANDLE_BY_BUS_ID getDeviceHandleByPCIBusId;
	NVML_GET_DEVICE_UUID getDeviceUUID;
	NVML_GET_DEVICE_NAME getDeviceName;
	NVML_GET_DEVICE_PCIE_GEN getDevicePCIeGen;
	NVML_GET_DEVICE_PCIE_WIDTH getDevicePCIeWidth;
	NVML_GET_DEVICE_ARCHITECTURE getDeviceArchitecture;
	NVML_GET_ENCODER_SESSIONS getEncoderSessions;
	NVML_GET_ENCODER_CAPACITY getEncoderCapacity;
	NVML_GET_ENCODER_UTILISATION getEncoderUtilisation;

	NVML() = default;

	~NVML()
	{
		if (initialised && shutdown) {
			shutdown();
		}
	}

	bool Init()
	{
		if (!load_nvml_lib()) {
			printf("reason=nvml_lib\n");
			return false;
		}

		init = (NVML_INIT_V2)load_nvml_func("nvmlInit_v2");
		shutdown = (NVML_SHUTDOWN)load_nvml_func("nvmlShutdown");
		getDriverVersion = (NVML_GET_DRIVER_VER_FUNC)load_nvml_func("nvmlSystemGetDriverVersion");
		getDeviceHandleByPCIBusId =
			(NVML_GET_HANDLE_BY_BUS_ID)load_nvml_func("nvmlDeviceGetHandleByPciBusId_v2");
		getDeviceUUID = (NVML_GET_DEVICE_UUID)load_nvml_func("nvmlDeviceGetUUID");
		getDeviceName = (NVML_GET_DEVICE_NAME)load_nvml_func("nvmlDeviceGetName");
		getDevicePCIeGen = (NVML_GET_DEVICE_PCIE_GEN)load_nvml_func("nvmlDeviceGetCurrPcieLinkGeneration");
		getDevicePCIeWidth = (NVML_GET_DEVICE_PCIE_WIDTH)load_nvml_func("nvmlDeviceGetCurrPcieLinkWidth");
		getDeviceArchitecture = (NVML_GET_DEVICE_ARCHITECTURE)load_nvml_func("nvmlDeviceGetArchitecture");
		getEncoderSessions = (NVML_GET_ENCODER_SESSIONS)load_nvml_func("nvmlDeviceGetEncoderSessions");
		getEncoderCapacity = (NVML_GET_ENCODER_CAPACITY)load_nvml_func("nvmlDeviceGetEncoderCapacity");
		getEncoderUtilisation = (NVML_GET_ENCODER_UTILISATION)load_nvml_func("nvmlDeviceGetEncoderUtilization");

		if (!init || !shutdown || !getDriverVersion || !getDeviceHandleByPCIBusId || !getDeviceUUID ||
		    !getDeviceName || !getDevicePCIeGen || !getDevicePCIeWidth || !getEncoderSessions ||
		    !getEncoderCapacity || !getEncoderUtilisation || !getDeviceArchitecture) {
			return false;
		}

		nvmlReturn_t res = init();
		if (res != 0) {
			printf("reason=nvml_init_%d\n", res);
			return false;
		}

		initialised = true;
		return true;
	}

private:
	bool initialised = false;
	static inline void *nvml_lib = nullptr;

	bool load_nvml_lib()
	{
#ifdef _WIN32
		nvml_lib = LoadLibraryA("nvml.dll");
#else
		nvml_lib = dlopen("libnvidia-ml.so.1", RTLD_LAZY);
#endif
		return nvml_lib != nullptr;
	}

	static void *load_nvml_func(const char *func)
	{
#ifdef _WIN32
		void *func_ptr = (void *)GetProcAddress((HMODULE)nvml_lib, func);
#else
		void *func_ptr = dlsym(nvml_lib, func);
#endif
		return func_ptr;
	}
};

struct CUDACtx {
	CUcontext ctx = nullptr;

	CUDACtx() = default;

	~CUDACtx()
	{
		if (ctx && cu)
			cu->cuCtxDestroy(ctx);
	}

	bool Init(int adapter_idx)
	{
		CUdevice dev;
		if (cu->cuDeviceGet(&dev, adapter_idx) != CUDA_SUCCESS) {
			return false;
		}

		CUcontext created_ctx = nullptr;
		if (cu->cuCtxCreate(&created_ctx, 0, dev) != CUDA_SUCCESS)
			return false;

		ctx = created_ctx;
		return true;
	}

	string GetPCIBusId()
	{
		CUdevice dev;
		string bus_id;
		bus_id.resize(16);

		cu->cuCtxGetDevice(&dev);
		cu->cuDeviceGetPCIBusId(bus_id.data(), (int)bus_id.capacity(), dev);
		return bus_id;
	}

	string GetUUID()
	{
		CUdevice dev;
		CUuuid uuid;
		string uuid_str;

		cu->cuCtxGetDevice(&dev);
		cu->cuDeviceGetUuid_v2(&uuid, dev);

		uuid_str.resize(32);
		for (size_t idx = 0; idx < 16; idx++) {
			sprintf(uuid_str.data() + idx * 2, "%02x", uuid.bytes[idx] & 0xFF);
		}

		return uuid_str;
	}
};

struct NVSession {
	void *ptr = nullptr;

	NVSession() = default;

	~NVSession()
	{
		if (ptr && nv.nvEncDestroyEncoder)
			nv.nvEncDestroyEncoder(ptr);
	}

	NVENCSTATUS OpenSession(const CUDACtx &ctx)
	{
		NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS params = {};
		params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
		params.apiVersion = NVENCAPI_VERSION;
		params.device = ctx.ctx;
		params.deviceType = NV_ENC_DEVICE_TYPE_CUDA;

		void *created_session = nullptr;
		const NVENCSTATUS status = nv.nvEncOpenEncodeSessionEx(&params, &created_session);
		if (status == NV_ENC_SUCCESS)
			ptr = created_session;

		return status;
	}
};

static bool init_nvenc()
{
	if (nvenc_load_functions(&nvenc, nullptr)) {
		printf("reason=nvenc_lib\n");
		return false;
	}

	NVENCSTATUS res = nvenc->NvEncodeAPICreateInstance(&nv);
	if (res != NV_ENC_SUCCESS) {
		printf("reason=nvenc_init_%d\n", res);
		return false;
	}

	return true;
}

static bool init_cuda()
{
	if (cuda_load_functions(&cu, nullptr)) {
		printf("reason=cuda_lib\n");
		return false;
	}

	CUresult res = cu->cuInit(0);
	if (res != CUDA_SUCCESS) {
		printf("reason=cuda_init_%d\n", res);
		return false;
	}

	return true;
}

static bool get_adapter_caps(int adapter_idx, codec_caps_map &caps, device_info &device_info, NVML &nvml,
			     bool &session_limit)
{
	CUDACtx cudaCtx;
	NVSession nvSession;

	if (!cudaCtx.Init(adapter_idx)) {
		return false;
	}

	device_info.pci_id = cudaCtx.GetPCIBusId();
	device_info.cuda_uuid = cudaCtx.GetUUID();

	nvmlDevice_t dev;
	if (nvml.getDeviceHandleByPCIBusId(device_info.pci_id.data(), &dev) == NVML_SUCCESS) {
		char uuid[NVML_DEVICE_UUID_V2_BUFFER_SIZE];
		nvml.getDeviceUUID(dev, uuid, sizeof(uuid));
		device_info.nvml_uuid = uuid;

		char name[NVML_DEVICE_NAME_V2_BUFFER_SIZE];
		nvml.getDeviceName(dev, name, sizeof(name));
		device_info.name = name;

		nvml.getDevicePCIeGen(dev, &device_info.pcie_gen);
		nvml.getDevicePCIeWidth(dev, &device_info.pcie_width);
		nvml.getEncoderSessions(dev, &device_info.encoder_sessions, nullptr);
		nvml.getDeviceArchitecture(dev, &device_info.architecture);
		nvml.getEncoderUtilisation(dev, &device_info.utilisation, &device_info.sample_period);
		nvml.getEncoderCapacity(dev, NVML_ENCODER_QUERY_H264, &device_info.capacity_h264);
		nvml.getEncoderCapacity(dev, NVML_ENCODER_QUERY_HEVC, &device_info.capacity_hevc);
		nvml.getEncoderCapacity(dev, NVML_ENCODER_QUERY_AV1, &device_info.capacity_av1);
	}

	auto res = nvSession.OpenSession(cudaCtx);
	session_limit = session_limit || res == NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY ||
			res == NV_ENC_ERR_OUT_OF_MEMORY;
	if (res != NV_ENC_SUCCESS) {
		return false;
	}

	uint32_t guid_count = 0;
	if (nv.nvEncGetEncodeGUIDCount(nvSession.ptr, &guid_count) != NV_ENC_SUCCESS) {
		return false;
	}

	vector<GUID> guids;
	guids.resize(guid_count);
	NVENCSTATUS stat = nv.nvEncGetEncodeGUIDs(nvSession.ptr, guids.data(), guid_count, &guid_count);
	if (stat != NV_ENC_SUCCESS) {
		return false;
	}

	NV_ENC_CAPS_PARAM param = {NV_ENC_CAPS_PARAM_VER};

	for (uint32_t i = 0; i < guid_count; i++) {
		GUID *guid = &guids[i];

		std::string codec_name = "unknown";
		for (const auto &[name, codec_guid] : codecs) {
			if (memcmp(&codec_guid, guid, sizeof(GUID)) == 0) {
				codec_name = name;
				break;
			}
		}

		caps[codec_name]["codec_supported"] = 1;
		device_info.caps[codec_name]["codec_supported"] = 1;

		uint32_t profile_count = 0;
		if (nv.nvEncGetEncodeProfileGUIDCount(nvSession.ptr, *guid, &profile_count) == NV_ENC_SUCCESS &&
		    profile_count > 0) {
			vector<GUID> profile_guids(profile_count);
			if (nv.nvEncGetEncodeProfileGUIDs(nvSession.ptr, *guid, profile_guids.data(), profile_count,
							 &profile_count) == NV_ENC_SUCCESS) {
				uint32_t profile_mask = 0;
				for (const GUID &profile_guid : profile_guids)
					profile_mask |= nvenc_profile_mask_for_guid(codec_name, profile_guid);
				device_info.caps[codec_name]["profile_mask"] = (int)profile_mask;
				/* Profiles are bitmasks and are unioned across devices. */
				caps[codec_name]["profile_mask"] |= (int)profile_mask;
			}
		}

		for (const auto &[cap, name] : capabilities) {
			int v;
			param.capsToQuery = cap;
			if (nv.nvEncGetEncodeCaps(nvSession.ptr, *guid, &param, &v) != NV_ENC_SUCCESS) {
				continue;
			}

			/* NV_ENC_CAPS_DISABLE_ENC_STATE_ADVANCE is a positive capability
			 * query: nonzero means encoding without advancing state is supported. */
			const int capability_value = v;

			device_info.caps[codec_name][name] = capability_value;
			if (cap == NV_ENC_CAPS_SUPPORT_BFRAME_REF_MODE ||
			    cap == NV_ENC_CAPS_SUPPORTED_RATECONTROL_MODES) {
				/* These capabilities are bitmasks: preserve supported modes across GPUs. */
				caps[codec_name][name] |= capability_value;
			} else {
				caps[codec_name][name] = std::max(capability_value, caps[codec_name][name]);
			}
		}

		/* Probe each normal tuning/preset pair using NVENC's actual preset
		 * configuration. The UI must not infer zero-reorder behavior from the
		 * tuning label alone. */
		const GUID *const standard_presets[] = {
			&NV_ENC_PRESET_P1_GUID, &NV_ENC_PRESET_P2_GUID, &NV_ENC_PRESET_P3_GUID,
			&NV_ENC_PRESET_P4_GUID, &NV_ENC_PRESET_P5_GUID, &NV_ENC_PRESET_P6_GUID,
			&NV_ENC_PRESET_P7_GUID,
		};
		const NV_ENC_TUNING_INFO standard_tunings[] = {
			NV_ENC_TUNING_INFO_HIGH_QUALITY,
			NV_ENC_TUNING_INFO_LOW_LATENCY,
			NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
		};
		static const char *const tune_mask_keys[] = {
			"hq_preset_mask", "ll_preset_mask", "ull_preset_mask",
		};
		static const char *const zero_reorder_mask_keys[] = {
			"hq_zero_reorder_delay_mask", "ll_zero_reorder_delay_mask", "ull_zero_reorder_delay_mask",
		};
		for (size_t tune_index = 0; tune_index < sizeof(standard_tunings) / sizeof(standard_tunings[0]);
		     tune_index++) {
			uint32_t supported_preset_mask = 0;
			uint32_t zero_reorder_delay_mask = 0;
			for (size_t preset_index = 0;
			     preset_index < sizeof(standard_presets) / sizeof(standard_presets[0]); preset_index++) {
				NV_ENC_PRESET_CONFIG preset_config = {};
				preset_config.version = NV_ENC_PRESET_CONFIG_VER;
				preset_config.presetCfg.version = NV_ENC_CONFIG_VER;
				const NVENCSTATUS status = nv.nvEncGetEncodePresetConfigEx(
					nvSession.ptr, *guid, *standard_presets[preset_index],
					standard_tunings[tune_index], &preset_config);
				if (status != NV_ENC_SUCCESS)
					continue;

				const uint32_t preset_bit = UINT32_C(1) << preset_index;
				supported_preset_mask |= preset_bit;
				if (preset_config.presetCfg.rcParams.zeroReorderDelay)
					zero_reorder_delay_mask |= preset_bit;
			}

			device_info.caps[codec_name][tune_mask_keys[tune_index]] = (int)supported_preset_mask;
			device_info.caps[codec_name][zero_reorder_mask_keys[tune_index]] =
				(int)zero_reorder_delay_mask;
			/* These masks are bitsets and must be unioned, not maxed. */
			caps[codec_name][tune_mask_keys[tune_index]] |= (int)supported_preset_mask;
			caps[codec_name][zero_reorder_mask_keys[tune_index]] |= (int)zero_reorder_delay_mask;
		}

#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 2)
		/* UHQ presets own their B-frame structure and filtering configuration.
		 * Probe each preset so the UI can enforce preset-specific constraints. */
		const GUID *const uhq_presets[] = {
			&NV_ENC_PRESET_P1_GUID, &NV_ENC_PRESET_P2_GUID, &NV_ENC_PRESET_P3_GUID,
			&NV_ENC_PRESET_P4_GUID, &NV_ENC_PRESET_P5_GUID, &NV_ENC_PRESET_P6_GUID,
			&NV_ENC_PRESET_P7_GUID,
		};
		uint32_t uhq_preset_mask = 0;
		uint32_t uhq_hierarchical_preset_mask = 0;
		int uhq_preset_bframes[7] = {};

		if (codec_name != "h264") {
			for (size_t preset_index = 0;
			     preset_index < sizeof(uhq_presets) / sizeof(uhq_presets[0]); preset_index++) {
				NV_ENC_PRESET_CONFIG preset_config = {};
				preset_config.version = NV_ENC_PRESET_CONFIG_VER;
				preset_config.presetCfg.version = NV_ENC_CONFIG_VER;

				const NVENCSTATUS status = nv.nvEncGetEncodePresetConfigEx(
					nvSession.ptr, *guid, *uhq_presets[preset_index],
					NV_ENC_TUNING_INFO_ULTRA_HIGH_QUALITY, &preset_config);
				if (status != NV_ENC_SUCCESS)
					continue;

				const NV_ENC_CONFIG &config = preset_config.presetCfg;
				NV_ENC_BFRAME_REF_MODE bframe_ref_mode = NV_ENC_BFRAME_REF_MODE_DISABLED;
				NV_ENC_TEMPORAL_FILTER_LEVEL temporal_filter_level = NV_ENC_TEMPORAL_FILTER_LEVEL_0;

				if (codec_name == "hevc") {
					bframe_ref_mode = config.encodeCodecConfig.hevcConfig.useBFramesAsRef;
					temporal_filter_level = config.encodeCodecConfig.hevcConfig.tfLevel;
				} else if (codec_name == "av1") {
					bframe_ref_mode = config.encodeCodecConfig.av1Config.useBFramesAsRef;
					temporal_filter_level = config.encodeCodecConfig.av1Config.tfLevel;
				} else {
					continue;
				}

				const int preset_bframes = config.frameIntervalP - 1;
				bool preset_bframe_ref_valid = false;
				bool hierarchical_reference = false;
				switch (bframe_ref_mode) {
				case NV_ENC_BFRAME_REF_MODE_DISABLED:
					preset_bframe_ref_valid = true;
					break;
				case NV_ENC_BFRAME_REF_MODE_EACH:
				case NV_ENC_BFRAME_REF_MODE_MIDDLE:
					preset_bframe_ref_valid =
						(device_info.caps[codec_name]["bref"] & (int)bframe_ref_mode) != 0;
					break;
#ifdef NVENC_13_1_OR_LATER
				case NV_ENC_BFRAME_REF_MODE_HIERARCHICAL:
					if (codec_name == "av1") {
						const int frame_interval = config.frameIntervalP;
						const bool power_of_two_interval =
							frame_interval >= 2 && frame_interval <= 32 &&
							(frame_interval & (frame_interval - 1)) == 0;
						const bool lookahead_compatible = !config.rcParams.enableLookahead ||
							config.rcParams.lookaheadLevel == NV_ENC_LOOKAHEAD_LEVEL_0;
						preset_bframe_ref_valid =
							(device_info.caps[codec_name]["bref"] &
							 NV_ENC_BFRAME_REF_MODE_HIERARCHICAL) &&
							power_of_two_interval && lookahead_compatible &&
							config.rcParams.multiPass == NV_ENC_MULTI_PASS_DISABLED;
						hierarchical_reference = preset_bframe_ref_valid;
					}
					break;
#endif
				default:
					break;
				}

				const bool preset_valid =
					config.frameIntervalP >= 5 &&
					preset_bframes <= device_info.caps[codec_name]["bframes"] &&
					config.rcParams.enableLookahead && config.rcParams.lookaheadDepth > 0 &&
					config.rcParams.lookaheadDepth <= 31 - preset_bframes &&
					config.rcParams.lookaheadLevel >= NV_ENC_LOOKAHEAD_LEVEL_0 &&
					config.rcParams.lookaheadLevel <= NV_ENC_LOOKAHEAD_LEVEL_3 &&
					config.rcParams.lookaheadLevel <= device_info.caps[codec_name]["lookahead_level"] &&
					device_info.caps[codec_name]["lookahead"] &&
					config.rcParams.disableIadapt && config.rcParams.disableBadapt &&
					!config.rcParams.zeroReorderDelay && preset_bframe_ref_valid &&
					device_info.caps[codec_name]["temporal_filter"] &&
					temporal_filter_level == NV_ENC_TEMPORAL_FILTER_LEVEL_4;
				if (!preset_valid)
					continue;

				uhq_preset_mask |= UINT32_C(1) << preset_index;
				uhq_preset_bframes[preset_index] = preset_bframes;
				if (hierarchical_reference)
					uhq_hierarchical_preset_mask |= UINT32_C(1) << preset_index;
			}
		}

		device_info.caps[codec_name]["uhq"] = uhq_preset_mask != 0 ? 1 : 0;
		device_info.caps[codec_name]["uhq_preset_mask"] = (int)uhq_preset_mask;
		device_info.caps[codec_name]["uhq_hierarchical_preset_mask"] = (int)uhq_hierarchical_preset_mask;
		caps[codec_name]["uhq"] = std::max(device_info.caps[codec_name]["uhq"], caps[codec_name]["uhq"]);
		caps[codec_name]["uhq_preset_mask"] |= (int)uhq_preset_mask;
		caps[codec_name]["uhq_hierarchical_preset_mask"] |= (int)uhq_hierarchical_preset_mask;
		static const char *const uhq_bframe_keys[] = {
			"uhq_p1_bframes", "uhq_p2_bframes", "uhq_p3_bframes", "uhq_p4_bframes",
			"uhq_p5_bframes", "uhq_p6_bframes", "uhq_p7_bframes",
		};
		for (size_t preset_index = 0; preset_index < sizeof(uhq_bframe_keys) / sizeof(uhq_bframe_keys[0]); preset_index++) {
			const char *key = uhq_bframe_keys[preset_index];
			device_info.caps[codec_name][key] = uhq_preset_bframes[preset_index];
			caps[codec_name][key] = std::max(caps[codec_name][key], uhq_preset_bframes[preset_index]);
		}
#endif
	}

	return true;
}

bool nvenc_checks(codec_caps_map &caps, vector<device_info> &device_infos, vector<int> &encoder_device_indices)
{
	/* NVENC API init */
	if (!init_nvenc()) {
		return false;
	}

	/* CUDA init */
	if (!init_cuda()) {
		return false;
	}

	NVML nvml;
	if (!nvml.Init()) {
		return false;
	}

	/* --------------------------------------------------------- */
	/* obtain adapter compatibility information                  */

	uint32_t nvenc_ver;
	int cuda_driver_ver;
	int cuda_devices = 0;
	int nvenc_devices = 0;
	char driver_ver[NVML_SYSTEM_DRIVER_VERSION_BUFFER_SIZE];
	bool session_limit = false;

	/* NVIDIA driver version */
	if (nvml.getDriverVersion(driver_ver, sizeof(driver_ver)) == NVML_SUCCESS) {
		printf("driver_ver=%s\n", driver_ver);
	} else {
		// Treat this as a non-fatal failure
		printf("driver_ver=0.0\n");
	}

	/* CUDA driver version and devices */
	if (cu->cuDriverGetVersion(&cuda_driver_ver) == CUDA_SUCCESS) {
		printf("cuda_ver=%d.%d\n", cuda_driver_ver / 1000, cuda_driver_ver % 1000);
	} else {
		printf("reason=no_cuda_version\n");
		return false;
	}

	if (cu->cuDeviceGetCount(&cuda_devices) == CUDA_SUCCESS && cuda_devices) {
		printf("cuda_devices=%d\n", cuda_devices);
	} else {
		printf("reason=no_devices\n");
		return false;
	}

	/* NVENC API version */
	if (nvenc->NvEncodeAPIGetMaxSupportedVersion(&nvenc_ver) == NV_ENC_SUCCESS) {
		printf("nvenc_ver=%d.%d\n", nvenc_ver >> 4, nvenc_ver & 0xf);
	} else {
		printf("reason=no_nvenc_version\n");
		return false;
	}

	device_infos.resize(cuda_devices);
	for (int idx = 0; idx < cuda_devices; idx++) {
		if (get_adapter_caps(idx, caps, device_infos[idx], nvml, session_limit)) {
			encoder_device_indices.push_back(idx);
			nvenc_devices++;
		}
	}

	/* A session-limit failure on one adapter must not disable NVENC on
	 * another adapter which successfully opened an encode session. */
	if (!nvenc_devices && session_limit) {
		printf("reason=session_limit\n");
		return false;
	}

	if (nvenc_ver < NVENC_CONFIGURED_VERSION) {
		printf("reason=outdated_driver\n");
		return false;
	}

	printf("nvenc_devices=%d\n", nvenc_devices);
	for (size_t idx = 0; idx < encoder_device_indices.size(); idx++) {
		printf("nvenc_device_%zu_cuda_index=%d\n", idx, encoder_device_indices[idx]);
	}
	if (!nvenc_devices) {
		printf("reason=no_supported_devices\n");
		return false;
	}

	uint32_t latest_architecture = 0;
	string_view architecture = "Unknown";

	for (auto &info : device_infos) {
		latest_architecture = std::max(info.architecture, latest_architecture);
	}

	if (arch_to_name.count(latest_architecture)) {
		architecture = arch_to_name.at(latest_architecture);
	}

	printf("latest_architecture=%u\n"
	       "latest_architecture_name=%s\n",
	       latest_architecture, architecture.data());

	return true;
}

int check_thread()
{
	int ret = 0;
	codec_caps_map caps;
	vector<device_info> device_infos;
	vector<int> encoder_device_indices;

	caps["h264"]["codec_supported"] = 0;
	caps["hevc"]["codec_supported"] = 0;
	caps["av1"]["codec_supported"] = 0;

	printf("[general]\n");

	if (nvenc_checks(caps, device_infos, encoder_device_indices)) {
		printf("nvenc_supported=true\n");
	} else {
		printf("nvenc_supported=false\n");
		ret = 1;
	}

	/* Global capabilities, based on highest supported across all devices */
	for (const auto &[codec, codec_caps] : caps) {
		printf("\n[%s]\n", codec.c_str());

		for (const auto &[name, value] : codec_caps) {
			printf("%s=%d\n", name.c_str(), value);
		}
	}

	/* Per-device info (mostly for debugging) */
	for (size_t idx = 0; idx < device_infos.size(); idx++) {
		const auto &info = device_infos[idx];
		string_view architecture = "Unknown";
		if (arch_to_name.count(info.architecture)) {
			architecture = arch_to_name.at(info.architecture);
		}

		printf("\n[device.%zu]\n"
		       "pci_id=%s\n"
		       "nvml_uuid=%s\n"
		       "cuda_uuid=%s\n"
		       "name=%s\n"
		       "architecture=%u\n"
		       "architecture_name=%s\n"
		       "pcie_link_width=%d\n"
		       "pcie_link_gen=%d\n"
		       "encoder_sessions=%u\n"
		       "utilisation=%u\n"
		       "sample_period=%u\n"
		       "capacity_h264=%u\n"
		       "capacity_hevc=%u\n"
		       "capacity_av1=%u\n",
		       idx, info.pci_id.c_str(), info.nvml_uuid.c_str(), info.cuda_uuid.c_str(), info.name.c_str(),
		       info.architecture, architecture.data(), info.pcie_width, info.pcie_gen, info.encoder_sessions,
		       info.utilisation, info.sample_period, info.capacity_h264, info.capacity_hevc, info.capacity_av1);

		for (const auto &[codec, codec_caps] : info.caps) {
			printf("\n[device.%zu.%s]\n", idx, codec.c_str());

			for (const auto &[name, value] : codec_caps) {
				printf("%s=%d\n", name.c_str(), value);
			}
		}
	}

	return ret;
}


static bool iterative_selection_logic_tests()
{
	/* Keyed-mutex wait results are not interchangeable with generic HRESULT
	 * failures: timeout is retryable, abandonment/device loss are terminal. */
	if (nvenc_d3d11_classify_keyed_mutex_result(0x00000000) != NVENC_D3D11_KEYED_MUTEX_ACQUIRED ||
	    nvenc_d3d11_classify_keyed_mutex_result(0x00000102) != NVENC_D3D11_KEYED_MUTEX_TIMEOUT ||
	    nvenc_d3d11_classify_keyed_mutex_result(0x00000080) != NVENC_D3D11_KEYED_MUTEX_ABANDONED ||
	    nvenc_d3d11_classify_keyed_mutex_result(0x887A0005) != NVENC_D3D11_KEYED_MUTEX_DEVICE_LOST ||
	    nvenc_d3d11_classify_keyed_mutex_result(0x887A0006) != NVENC_D3D11_KEYED_MUTEX_DEVICE_LOST ||
	    nvenc_d3d11_classify_keyed_mutex_result(0x887A0007) != NVENC_D3D11_KEYED_MUTEX_DEVICE_LOST ||
	    nvenc_d3d11_classify_keyed_mutex_result(0x887A0020) != NVENC_D3D11_KEYED_MUTEX_DEVICE_LOST ||
	    nvenc_d3d11_classify_keyed_mutex_result(0x80004005) != NVENC_D3D11_KEYED_MUTEX_ERROR ||
	    !nvenc_d3d11_keyed_mutex_retryable(0x00000102, 1, 100) ||
	    !nvenc_d3d11_keyed_mutex_retryable(0x00000102, 99, 100) ||
	    nvenc_d3d11_keyed_mutex_retryable(0x00000102, 100, 100) ||
	    nvenc_d3d11_keyed_mutex_retryable(0x00000080, 1, 100) ||
	    nvenc_d3d11_keyed_mutex_retryable(0x887A0005, 1, 100) ||
	    nvenc_d3d11_keyed_mutex_retryable(0x00000102, 1, 0))
		return false;

	struct nvenc_frame_staging_layout layout = {0};
	if (!nvenc_frame_staging_layout_init(3840, 2160, 1, false, &layout) ||
	    layout.plane_count != 2 || layout.plane_row_bytes[0] != 3840 ||
	    layout.plane_rows[0] != 2160 || layout.plane_rows[1] != 1080 ||
	    layout.plane_offset[1] < layout.plane_pitch[0] * layout.plane_rows[0] ||
	    layout.total_size < layout.plane_offset[1] + layout.plane_pitch[1] * layout.plane_rows[1])
		return false;

	if (!nvenc_frame_staging_layout_init(3840, 2160, 2, false, &layout) ||
	    layout.plane_count != 2 || layout.plane_row_bytes[0] != 7680 ||
	    layout.plane_row_bytes[1] != 7680 || layout.plane_pitch[0] % 64 ||
	    layout.plane_pitch[1] % 64)
		return false;

	if (!nvenc_frame_staging_layout_init(2560, 1440, 1, true, &layout) ||
	    layout.plane_count != 3 || layout.plane_rows[0] != 1440 ||
	    layout.plane_rows[1] != 1440 || layout.plane_rows[2] != 1440 ||
	    layout.plane_offset[0] >= layout.plane_offset[1] ||
	    layout.plane_offset[1] >= layout.plane_offset[2])
		return false;

	if (nvenc_frame_staging_layout_init(3840, 2161, 1, false, &layout) ||
	    nvenc_frame_staging_layout_init(3839, 2160, 1, false, &layout) ||
	    nvenc_frame_staging_layout_init(0, 1080, 1, false, &layout) ||
	    nvenc_frame_staging_layout_init(UINT32_MAX, UINT32_MAX, SIZE_MAX, true, &layout))
		return false;

	const size_t staging_budget = 64U * 1024U * 1024U;
	if (nvenc_frame_staging_slot_count(12U * 1024U * 1024U, 64, staging_budget) != 3 ||
	    nvenc_frame_staging_slot_count(32U * 1024U * 1024U, 64, staging_budget) != 2 ||
	    nvenc_frame_staging_slot_count(96U * 1024U * 1024U, 64, staging_budget) != 1 ||
	    nvenc_frame_staging_slot_count(12U * 1024U * 1024U, 2, staging_budget) != 2 ||
	    nvenc_frame_staging_slot_count(0, 64, staging_budget) != 0 ||
	    nvenc_frame_staging_slot_count(12U * 1024U * 1024U, 64, 0) != 0)
		return false;

	const uint32_t profile_capability_mask =
		NVENC_PROFILE_MAIN | NVENC_PROFILE_HIGH | NVENC_PROFILE_MAIN10;
	if (!nvenc_profile_mask_supports(profile_capability_mask, NVENC_PROFILE_MAIN) ||
	    !nvenc_profile_mask_supports(profile_capability_mask, NVENC_PROFILE_HIGH) ||
	    nvenc_profile_mask_supports(profile_capability_mask, NVENC_PROFILE_BASELINE) ||
	    nvenc_profile_mask_supports(0, NVENC_PROFILE_MAIN))
		return false;

	const uint32_t preset_capability_mask = (UINT32_C(1) << 0) | (UINT32_C(1) << 3) | (UINT32_C(1) << 6);
	if (!nvenc_preset_mask_supports(preset_capability_mask, 0) ||
	    !nvenc_preset_mask_supports(preset_capability_mask, 3) ||
	    !nvenc_preset_mask_supports(preset_capability_mask, 6) ||
	    nvenc_preset_mask_supports(preset_capability_mask, 1) ||
	    nvenc_preset_mask_supports(preset_capability_mask, 7) ||
	    nvenc_preset_mask_supports(0, 0))
		return false;
	const int all_rate_control_modes =
		(1 << NV_ENC_PARAMS_RC_CONSTQP) | (1 << NV_ENC_PARAMS_RC_VBR) | (1 << NV_ENC_PARAMS_RC_CBR);
	const int cbr_and_vbr_modes = (1 << NV_ENC_PARAMS_RC_VBR) | (1 << NV_ENC_PARAMS_RC_CBR);
	if (!nvenc_rate_control_mode_supported(all_rate_control_modes, NV_ENC_PARAMS_RC_CONSTQP) ||
	    !nvenc_rate_control_mode_supported(all_rate_control_modes, NV_ENC_PARAMS_RC_VBR) ||
	    !nvenc_rate_control_mode_supported(all_rate_control_modes, NV_ENC_PARAMS_RC_CBR) ||
	    nvenc_rate_control_mode_supported(cbr_and_vbr_modes, NV_ENC_PARAMS_RC_CONSTQP) ||
	    nvenc_rate_control_mode_supported(0, NV_ENC_PARAMS_RC_CBR) ||
	    nvenc_rate_control_mode_supported(-1, NV_ENC_PARAMS_RC_CBR))
		return false;

	/* AV1 hierarchical frameIntervalP includes the anchor P-frame.
	 * The user-facing B-frame count is therefore 1, 3, 7, 15 or 31. */
	const int hierarchical_bframes[] = {1, 3, 7, 15, 31};
	for (const int value : hierarchical_bframes) {
		if (!nvenc_av1_hierarchical_bframes_valid(value, 31))
			return false;
	}
	if (nvenc_av1_hierarchical_bframes_valid(0, 31) ||
	    nvenc_av1_hierarchical_bframes_valid(2, 31) ||
	    nvenc_av1_hierarchical_bframes_valid(4, 31) ||
	    nvenc_av1_hierarchical_bframes_valid(6, 31) ||
	    nvenc_av1_hierarchical_bframes_valid(31, 15) ||
	    nvenc_av1_hierarchical_bframes_valid(32, 31))
		return false;

	/*
	 * LOCK_BITSTREAM identifies B picture type but not whether that specific
	 * picture is referenced. Every enabled mode (EACH, MIDDLE, HIERARCHICAL)
	 * therefore receives conservative HIGH priority for B pictures.
	 */
	if (nvenc_iterative_bframe_mode_may_reference(NV_ENC_BFRAME_REF_MODE_DISABLED) ||
	    !nvenc_iterative_bframe_mode_may_reference(NV_ENC_BFRAME_REF_MODE_EACH) ||
	    !nvenc_iterative_bframe_mode_may_reference(NV_ENC_BFRAME_REF_MODE_MIDDLE) ||
	    !nvenc_iterative_bframe_mode_may_reference(NV_ENC_BFRAME_REF_MODE_HIERARCHICAL))
		return false;

	/* Documented feature-combination constraints shared by the UI and
	 * encoder validation. */
	if (!nvenc_bframe_reference_mode_valid(0, NV_ENC_BFRAME_REF_MODE_DISABLED) ||
	    nvenc_bframe_reference_mode_valid(0, NV_ENC_BFRAME_REF_MODE_EACH) ||
	    !nvenc_bframe_reference_mode_valid(1, NV_ENC_BFRAME_REF_MODE_EACH) ||
	    !nvenc_temporal_filter_bframes_valid(false, 4, false) ||
	    nvenc_temporal_filter_bframes_valid(false, 4, true) ||
	    nvenc_temporal_filter_bframes_valid(false, 3, false) ||
	    !nvenc_temporal_filter_bframes_valid(true, 0, true) ||
	    !nvenc_av1_hierarchical_multipass_valid(NV_ENC_MULTI_PASS_DISABLED) ||
	    nvenc_av1_hierarchical_multipass_valid(NV_ENC_TWO_PASS_QUARTER_RESOLUTION) ||
	    nvenc_av1_hierarchical_multipass_valid(NV_ENC_TWO_PASS_FULL_RESOLUTION) ||
	    !nvenc_av1_hierarchical_lookahead_valid(false, 3) ||
	    !nvenc_av1_hierarchical_lookahead_valid(true, 0) ||
	    nvenc_av1_hierarchical_lookahead_valid(true, 1))
		return false;

#if NVENCAPI_MAJOR_VERSION > 12 || (NVENCAPI_MAJOR_VERSION == 12 && NVENCAPI_MINOR_VERSION >= 1)
	if (!nvenc_av1_hierarchical_split_mode_valid(NV_ENC_SPLIT_AUTO_MODE) ||
	    !nvenc_av1_hierarchical_split_mode_valid(NV_ENC_SPLIT_DISABLE_MODE) ||
	    nvenc_av1_hierarchical_split_mode_valid(NV_ENC_SPLIT_AUTO_FORCED_MODE) ||
	    nvenc_av1_hierarchical_split_mode_valid(NV_ENC_SPLIT_TWO_FORCED_MODE) ||
	    nvenc_av1_hierarchical_split_mode_valid(NV_ENC_SPLIT_THREE_FORCED_MODE))
		return false;
	if (!nvenc_split_mode_engine_count_valid(NV_ENC_SPLIT_AUTO_MODE, 0) ||
	    !nvenc_split_mode_engine_count_valid(NV_ENC_SPLIT_DISABLE_MODE, 0) ||
	    nvenc_split_mode_engine_count_valid(NV_ENC_SPLIT_TWO_FORCED_MODE, 1) ||
	    !nvenc_split_mode_engine_count_valid(NV_ENC_SPLIT_THREE_FORCED_MODE, 2))
		return false;
#if NVENCAPI_MAJOR_VERSION >= 13
	if (!nvenc_split_mode_engine_count_valid(NV_ENC_SPLIT_FOUR_FORCED_MODE, 2) ||
	    !nvenc_split_mode_engine_count_valid(NV_ENC_SPLIT_FOUR_FORCED_MODE, 3) ||
	    nvenc_split_mode_engine_count_valid(NV_ENC_SPLIT_FOUR_FORCED_MODE, 1))
		return false;
#endif
#if NVENCAPI_MAJOR_VERSION >= 13
	if (nvenc_av1_hierarchical_split_mode_valid(NV_ENC_SPLIT_FOUR_FORCED_MODE))
		return false;
#endif

	/* Below the SDK's implicit split threshold, AUTO is guaranteed not to
	 * activate split encoding. At/above the threshold, iterative mode must
	 * request explicit DISABLE. */
	if (nvenc_effective_split_encode_mode(true, 1080, 2048, NV_ENC_SPLIT_DISABLE_MODE) !=
		    NV_ENC_SPLIT_AUTO_MODE ||
	    nvenc_effective_split_encode_mode(true, 2047, 2048, NV_ENC_SPLIT_AUTO_MODE) !=
		    NV_ENC_SPLIT_AUTO_MODE ||
	    nvenc_effective_split_encode_mode(true, 2048, 2048, NV_ENC_SPLIT_AUTO_MODE) !=
		    NV_ENC_SPLIT_DISABLE_MODE ||
	    nvenc_effective_split_encode_mode(true, 2160, 2112, NV_ENC_SPLIT_AUTO_FORCED_MODE) !=
		    NV_ENC_SPLIT_DISABLE_MODE ||
	    nvenc_effective_split_encode_mode(false, 1080, 2048, NV_ENC_SPLIT_AUTO_MODE) !=
		    NV_ENC_SPLIT_AUTO_MODE ||
	    nvenc_effective_split_encode_mode(false, 2160, 2048, NV_ENC_SPLIT_TWO_FORCED_MODE) !=
		    NV_ENC_SPLIT_TWO_FORCED_MODE)
		return false;
#endif

	const double target = 40.0;
	struct nvenc_iterative_measurement candidates[] = {
		{38.0, 190, 0, 0, true, true},
		{39.8, 150, -2, 1, true, true},
		{40.2, 170, 2, 2, true, true},
		{42.0, 220, 4, 3, true, true},
	};
	if (!nvenc_iterative_candidate_better(&candidates[2], &candidates[1], target))
		return false;
	if (nvenc_iterative_candidate_better(&candidates[1], &candidates[2], target))
		return false;

	/* Among target-satisfying candidates, size wins over quality. */
	if (!nvenc_iterative_candidate_better(&candidates[2], &candidates[3], target))
		return false;

	/* Equal-size target candidates use measured PSNR, then state index. */
	struct nvenc_iterative_measurement equal_size_a = {40.1, 170, 1, 4, true, true};
	struct nvenc_iterative_measurement equal_size_b = {40.5, 170, 2, 5, true, true};
	if (!nvenc_iterative_candidate_better(&equal_size_b, &equal_size_a, target))
		return false;

	/* If the target is unreachable, highest measured PSNR wins, then size. */
	struct nvenc_iterative_measurement below[] = {
		{36.0, 100, 0, 0, true, true},
		{38.5, 200, -2, 1, true, true},
		{38.5, 180, -4, 2, true, true},
	};
	if (!nvenc_iterative_candidate_better(&below[2], &below[1], target))
		return false;
	if (nvenc_iterative_candidate_better(&below[0], &below[2], target))
		return false;

	/* Feedback direction must follow measured error rather than candidate index. */
	int32_t next_delta = 0;
	if (!nvenc_iterative_next_qp_delta(NULL, 0, target, -51, 51, &next_delta) || next_delta != 0)
		return false;
	struct nvenc_iterative_measurement skipped_only[] = {
		{0.0, 0, 0, 0, false, true},
	};
	if (!nvenc_iterative_next_qp_delta(skipped_only, 1, target, -51, 51, &next_delta) ||
	    next_delta != -16)
		return false;
	struct nvenc_iterative_measurement skipped_twice[] = {
		{0.0, 0, 0, 0, false, true},
		{0.0, 0, -16, 1, false, true},
	};
	if (!nvenc_iterative_next_qp_delta(skipped_twice, 2, target, -51, 51, &next_delta) ||
	    next_delta != -32)
		return false;

	if (!nvenc_iterative_next_qp_delta(below, 3, target, -51, 51, &next_delta) || next_delta >= -4)
		return false;
	struct nvenc_iterative_measurement above[] = {{43.0, 120, 0, 0, true, true}};
	if (!nvenc_iterative_next_qp_delta(above, 1, target, -51, 51, &next_delta) || next_delta <= 0)
		return false;


	/* State slots are pooled across in-flight frames, not reset per frame. */
	bool state_slots[NVENC_ITERATIVE_MAX_CANDIDATES] = {0};
	uint32_t state_slot_a = UINT32_MAX, state_slot_b = UINT32_MAX;
	if (!nvenc_iterative_state_slot_acquire(state_slots, 3, &state_slot_a) || state_slot_a != 0)
		return false;
	if (!nvenc_iterative_state_slot_acquire(state_slots, 3, &state_slot_b) || state_slot_b != 1)
		return false;
	uint32_t state_slot_c = UINT32_MAX;
	if (!nvenc_iterative_state_slot_acquire(state_slots, 3, &state_slot_c) || state_slot_c != 2)
		return false;
	uint32_t unavailable_slot = UINT32_MAX;
	if (nvenc_iterative_state_slot_acquire(state_slots, 3, &unavailable_slot))
		return false;
	if (!nvenc_iterative_state_slot_release(state_slots, 3, state_slot_b))
		return false;
	if (nvenc_iterative_state_slot_release(state_slots, 3, state_slot_b))
		return false;
	if (!nvenc_iterative_state_slot_acquire(state_slots, 3, &unavailable_slot) || unavailable_slot != state_slot_b)
		return false;
	if (nvenc_iterative_state_slot_acquire(state_slots, 33, &unavailable_slot))
		return false;
	if (nvenc_iterative_state_slot_release(state_slots, 3, 3))
		return false;




	/* Per-slot ring ownership is independent of the counter. */
	bool ring[8] = {0};
	if (!nvenc_iterative_ring_claim(ring, 8, 0) || !ring[0] ||
	    nvenc_iterative_ring_claim(ring, 8, 0) ||
	    !nvenc_iterative_ring_release(ring, 8, 0) || ring[0] ||
	    nvenc_iterative_ring_release(ring, 8, 0))
		return false;





	/* AV1 UHQ preserves preset reference counts; non-UHQ uses 1/1. */
	uint32_t fwd = 0, bwd = 0;
	nvenc_av1_reference_counts(true, 2, 3, &fwd, &bwd);
	if (fwd != 2 || bwd != 3)
		return false;
	nvenc_av1_reference_counts(true, 4, 2, &fwd, &bwd);
	if (fwd != 4 || bwd != 2)
		return false;
	nvenc_av1_reference_counts(false, 2, 3, &fwd, &bwd);
	if (fwd != 1 || bwd != 1)
		return false;

	/* AV1 I444 is redirected to NV12; other formats and codecs are unchanged. */
	if (nvenc_av1_input_format(CODEC_AV1, VIDEO_FORMAT_I444) != VIDEO_FORMAT_NV12 ||
	    nvenc_av1_input_format(CODEC_AV1, VIDEO_FORMAT_NV12) != VIDEO_FORMAT_NV12 ||
	    nvenc_av1_input_format(CODEC_AV1, VIDEO_FORMAT_P010) != VIDEO_FORMAT_P010 ||
	    nvenc_av1_input_format(CODEC_HEVC, VIDEO_FORMAT_I444) != VIDEO_FORMAT_I444 ||
	    nvenc_av1_input_format(CODEC_H264, VIDEO_FORMAT_I444) != VIDEO_FORMAT_I444)
		return false;

	/* AV1 non-displayable: earlier deferred frame, not self/later/equal/non-deferred. */
	if (!nvenc_iterative_is_av1_non_displayable(5, 3, true) ||
	    nvenc_iterative_is_av1_non_displayable(5, 3, false) ||
	    nvenc_iterative_is_av1_non_displayable(5, 5, true) ||
	    nvenc_iterative_is_av1_non_displayable(5, 6, true) ||
	    nvenc_iterative_is_av1_non_displayable(5, 5, false))
		return false;

	/* Multiple older frames: only the deferred older one triggers overlay. */
	const bool older_a_deferred = nvenc_iterative_is_av1_non_displayable(10, 4, true);
	const bool older_b_not_deferred = nvenc_iterative_is_av1_non_displayable(10, 7, false);
	const bool later = nvenc_iterative_is_av1_non_displayable(10, 12, true);
	if (!older_a_deferred || older_b_not_deferred || later)
		return false;

	/* Production lookahead policy. */
	/* HEVC iterative UHQ: preset lookahead drives the request. */
	if (!nvenc_lookahead_requested(true, true, true, false, false) ||
	    nvenc_lookahead_requested(true, true, false, true, true))
		return false;
	/* Ordinary iterative: user lookahead or temporal filter. */
	if (!nvenc_lookahead_requested(true, false, false, true, false) ||
	    !nvenc_lookahead_requested(true, false, false, false, true) ||
	    nvenc_lookahead_requested(true, false, true, false, false))
		return false;
	/* Non-iterative UHQ uses preset; ordinary non-iterative uses user lookahead. */
	if (!nvenc_lookahead_requested(false, true, true, false, false) ||
	    !nvenc_lookahead_requested(false, false, false, true, false) ||
	    nvenc_lookahead_requested(false, false, true, false, true))
		return false;
	/* Iterative uses external lookahead only when lookahead is requested. */
	if (!nvenc_iterative_uses_external_lookahead(true, true) ||
	    nvenc_iterative_uses_external_lookahead(true, false) ||
	    nvenc_iterative_uses_external_lookahead(false, true))
		return false;

	/* Authoritative state-buffer budget: HEVC 16, AV1 32. */
	if (!nvenc_iterative_state_budget_ok(3, 4, 16) ||
	    nvenc_iterative_state_budget_ok(14, 4, 16) ||
	    nvenc_iterative_state_budget_ok(1, 0, 16) ||
	    !nvenc_iterative_state_budget_ok(20, 4, 32) ||
	    nvenc_iterative_state_budget_ok(30, 4, 32))
		return false;

	/* Production recon association: HEVC/H.264 follow decode-order index;
	 * AV1 uses the candidate-owned surface. */
	size_t recon = SIZE_MAX;
	size_t candidate_recon[2] = {3, 7};
	if (!nvenc_iterative_recon_index(false, candidate_recon, 2, 0, 5, &recon) || recon != 5)
		return false;
	if (!nvenc_iterative_recon_index(true, candidate_recon, 2, 1, 5, &recon) || recon != 7)
		return false;

	/* Shared production helpers: activation and soft-encoder reroute. */
	if (nvenc_codec_supports_iterative(CODEC_H264) ||
	    !nvenc_codec_supports_iterative(CODEC_HEVC) ||
	    !nvenc_codec_supports_iterative(CODEC_AV1))
		return false;

	/* H.264 never activates or reroutes, even with a stale true setting. */
	if (nvenc_iterative_enabled_for(CODEC_H264, false) ||
	    nvenc_iterative_enabled_for(CODEC_H264, true) ||
	    nvenc_iterative_requires_soft_reroute(CODEC_H264, true, true))
		return false;

	/* HEVC/AV1 activate and reroute only when the setting is true and input is texture. */
	if (!nvenc_iterative_enabled_for(CODEC_HEVC, true) ||
	    !nvenc_iterative_enabled_for(CODEC_AV1, true) ||
	    nvenc_iterative_enabled_for(CODEC_HEVC, false) ||
	    nvenc_iterative_enabled_for(CODEC_AV1, false))
		return false;
	if (!nvenc_iterative_requires_soft_reroute(CODEC_HEVC, true, true) ||
	    !nvenc_iterative_requires_soft_reroute(CODEC_AV1, true, true) ||
	    nvenc_iterative_requires_soft_reroute(CODEC_HEVC, true, false) ||
	    nvenc_iterative_requires_soft_reroute(CODEC_AV1, false, true))
		return false;

	/* Sanitisation clears a stale H.264 setting before callbacks consume it. */
	bool stale = true;
	nvenc_sanitize_iterative_setting(CODEC_H264, &stale);
	if (stale)
		return false;
	bool hevc_ok = true;
	nvenc_sanitize_iterative_setting(CODEC_HEVC, &hevc_ok);
	if (!hevc_ok)
		return false;

	/* Output ring must never claim a slot the SDK may still own. */
	if (!nvenc_iterative_ring_can_claim(0, 8) || !nvenc_iterative_ring_can_claim(7, 8) ||
	    nvenc_iterative_ring_can_claim(8, 8) || nvenc_iterative_ring_can_claim(0, 0))
		return false;
	if (nvenc_iterative_max_restore_outputs(8) != 7 || nvenc_iterative_max_restore_outputs(1) != 1)
		return false;

	/* Deferred accounting is monotonic and cannot underflow. */
	bool deferred = false;
	uint32_t deferred_count = 0;
	if (!nvenc_iterative_mark_deferred_submission(true, &deferred, &deferred_count) ||
	    !deferred || deferred_count != 1)
		return false;
	if (!nvenc_iterative_resolve_deferred_submission(&deferred, &deferred_count) ||
	    deferred || deferred_count != 0)
		return false;
	/* Resolving an already non-deferred frame is an idempotent no-op. */
	if (!nvenc_iterative_resolve_deferred_submission(&deferred, &deferred_count))
		return false;
	/* A frame marked deferred without a matching count is an accounting error. */
	bool invalid_deferred = true;
	uint32_t invalid_deferred_count = 0;
	if (nvenc_iterative_resolve_deferred_submission(&invalid_deferred, &invalid_deferred_count))
		return false;

	/* Overlay ready-output accounting after restore. */
	if (nvenc_iterative_outputs_ready_after_restore(true, false) != 1 ||
	    nvenc_iterative_outputs_ready_after_restore(false, true) != 1 ||
	    nvenc_iterative_outputs_ready_after_restore(false, false) != 0)
		return false;

	/* Persisted iterative settings are rejected instead of silently clamped. */
	if (!nvenc_iterative_settings_valid(2, 16, 25.0) ||
	    !nvenc_iterative_settings_valid(16, 16, 55.0) ||
	    !nvenc_iterative_settings_valid(32, 32, 40.0) ||
	    nvenc_iterative_settings_valid(1, 16, 40.0) ||
	    nvenc_iterative_settings_valid(17, 16, 40.0) ||
	    nvenc_iterative_settings_valid(33, 32, 40.0) ||
	    nvenc_iterative_settings_valid(3, 16, 24.9) ||
	    nvenc_iterative_settings_valid(3, 16, 55.1) ||
	    nvenc_iterative_settings_valid(3, 16, NAN))
		return false;

	/* A skipped/empty packet must never beat a real quality candidate. */
	struct nvenc_iterative_measurement skipped = {0.0, 0, 0, 6, true};
	if (nvenc_iterative_candidate_better(&skipped, &below[2], target))
		return false;
	if (!nvenc_iterative_candidate_better(&below[2], &skipped, target))
		return false;

	/* H.264/HEVC recon buffers follow the reordered bitstream output ring;
	 * AV1 recon buffers stay associated with the candidate's own surface. */
	const size_t candidate_recon_indices[] = {2, 4};
	size_t candidate_recon_index = SIZE_MAX;
	if (!nvenc_iterative_recon_index(false, candidate_recon_indices, 2, 0, 7, &candidate_recon_index) ||
	    candidate_recon_index != 7 ||
	    !nvenc_iterative_recon_index(true, candidate_recon_indices, 2, 1, 7, &candidate_recon_index) ||
	    candidate_recon_index != 4 ||
	    nvenc_iterative_recon_index(true, candidate_recon_indices, 2, 2, 7, &candidate_recon_index) ||
	    nvenc_iterative_recon_index(true, NULL, 2, 0, 7, &candidate_recon_index))
		return false;

	/* Display-frame association follows the returned display index, not input order. */
	if (!nvenc_iterative_frame_idx_matches(17, 17) ||
	    nvenc_iterative_frame_idx_matches(17, 18))
		return false;
	if (!nvenc_iterative_is_av1_non_displayable(3, 2, true) ||
	    nvenc_iterative_is_av1_non_displayable(3, 2, false) ||
	    nvenc_iterative_is_av1_non_displayable(2, 3, true))
		return false;

	/* Monotonic frame indices start at zero and fail rather than wrap. */
	uint32_t next_frame_idx = 0, assigned_frame_idx = UINT32_MAX;
	if (!nvenc_iterative_take_frame_index(&next_frame_idx, &assigned_frame_idx) ||
	    assigned_frame_idx != 0 || next_frame_idx != 1)
		return false;
	next_frame_idx = UINT32_MAX;
	if (nvenc_iterative_take_frame_index(&next_frame_idx, &assigned_frame_idx))
		return false;

	/* NEED_MORE_INPUT is a valid accepted submission for any candidate index.
	 * The frame's deferred state is resolved before its next candidate. */
	bool candidate_deferred = false;
	uint32_t candidate_deferred_count = 0;
	if (!nvenc_iterative_mark_deferred_submission(true, &candidate_deferred, &candidate_deferred_count) ||
	    !candidate_deferred || candidate_deferred_count != 1 ||
	    !nvenc_iterative_resolve_deferred_submission(&candidate_deferred, &candidate_deferred_count) ||
	    candidate_deferred || candidate_deferred_count != 0 ||
	    !nvenc_iterative_mark_deferred_submission(true, &candidate_deferred, &candidate_deferred_count) ||
	    !nvenc_iterative_resolve_deferred_submission(&candidate_deferred, &candidate_deferred_count) ||
	    !nvenc_iterative_resolve_deferred_submission(&candidate_deferred, &candidate_deferred_count))
		return false;
	if (!nvenc_iterative_mark_deferred_submission(false, &candidate_deferred, &candidate_deferred_count) ||
	    candidate_deferred || candidate_deferred_count != 0)
		return false;

	/* Encode SUCCESS, state restore and lookahead EOS each release the
	 * documented amount of output work; an input-only result releases none. */
	if (nvenc_iterative_outputs_ready_after_encode(false) != 0 ||
	    nvenc_iterative_outputs_ready_after_encode(true) != 1 ||
	    nvenc_iterative_outputs_ready_after_restore(false, false) != 0 ||
	    nvenc_iterative_outputs_ready_after_restore(true, false) != 1 ||
	    nvenc_iterative_outputs_ready_after_restore(false, true) != 1 ||
	    nvenc_iterative_outputs_ready_after_restore(true, true) != 1 ||
	    nvenc_iterative_ready_frames_after_lookahead_eos(4) != 4)
		return false;

	/* External lookahead may still need input until EOS releases a short stream. */
	if (!nvenc_iterative_lookahead_eos_status_supported(0, 0, 1) ||
	    !nvenc_iterative_lookahead_eos_status_supported(1, 0, 1) ||
	    nvenc_iterative_lookahead_eos_status_supported(2, 0, 1))
		return false;

	/* EOS notification may be repeated by the API to flush delayed output.
	 * A SUCCESS ends retrying; NEED_MORE_INPUT retries only up to the bound;
	 * unrelated errors are never retried. */
	if (!nvenc_iterative_encode_eos_succeeded(0, 0) ||
	    nvenc_iterative_encode_eos_succeeded(1, 0) ||
	    nvenc_iterative_encode_eos_succeeded(2, 0) ||
	    !nvenc_eos_should_retry(1, 1, 1, 3) ||
	    !nvenc_eos_should_retry(1, 1, 2, 3) ||
	    nvenc_eos_should_retry(1, 1, 3, 3) ||
	    nvenc_eos_should_retry(0, 1, 1, 3) ||
	    nvenc_eos_should_retry(2, 1, 1, 3) ||
	    nvenc_eos_should_retry(1, 1, 1, 0))
		return false;

	/* A repeated EOS sequence may make progress, and exhaustion terminates. */
	const int eos_statuses[] = {1, 1, 0};
	uint32_t eos_attempts = 0;
	int eos_status = 2;
	do {
		eos_status = eos_statuses[eos_attempts];
		eos_attempts++;
	} while (nvenc_eos_should_retry(eos_status, 1, eos_attempts, 3));
	if (eos_status != 0 || eos_attempts != 3)
		return false;

	eos_attempts = 0;
	eos_status = 1;
	do {
		eos_attempts++;
	} while (nvenc_eos_should_retry(eos_status, 1, eos_attempts, 3));
	if (eos_attempts != 3)
		return false;

	/* A state restore can submit a deferred frame after an earlier EOS. */
	if (nvenc_iterative_eos_should_submit(true, true, false) ||
	    !nvenc_iterative_eos_should_submit(false, true, false) ||
	    nvenc_iterative_eos_should_submit(false, false, false) ||
	    nvenc_iterative_eos_should_submit(false, true, true))
		return false;

	/* A single EOS can start draining deferred PTD/AV1 output, but it cannot
	 * manufacture progress when no ready, deferred or overlay output exists. */
	if (nvenc_iterative_outputs_ready_after_eos(0, false) != 0 ||
	    nvenc_iterative_outputs_ready_after_eos(1, false) != 1 ||
	    nvenc_iterative_outputs_ready_after_eos(0, true) != 1 ||
	    nvenc_iterative_outputs_ready_after_eos(3, true) != 1)
		return false;

	/* A stream shorter than external lookahead still releases every retained
	 * input after its one lookahead EOS; includes the one-frame case. */
	if (nvenc_iterative_ready_frames_after_lookahead_eos(0) != 0 ||
	    nvenc_iterative_ready_frames_after_lookahead_eos(1) != 1 ||
	    nvenc_iterative_ready_frames_after_lookahead_eos(4) != 4)
		return false;

	/* OBS may only stop its flush loop when every iterative output and owner is
	 * drained, including state slots, AV1 overlays and queued OBS packets. */
	bool empty_state_slots[3] = {false, false, false};
	bool empty_ring_slots[3] = {false, false, false};
	if (!nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 0, empty_state_slots, 3, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(1, 0, 0, 0, 0, 0, empty_state_slots, 3, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 1, 0, 0, 0, 0, empty_state_slots, 3, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 1, 0, 0, 0, empty_state_slots, 3, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 0, 1, 0, 0, empty_state_slots, 3, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 0, 0, 1, 0, empty_state_slots, 3, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 1, empty_state_slots, 3, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 0, empty_state_slots, 0, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 0, NULL, 3, empty_ring_slots, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 0, empty_state_slots, 3, NULL, 3, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 0, empty_state_slots, 3, empty_ring_slots, 0, false) ||
	    nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 0, empty_state_slots, 3, empty_ring_slots, 3, true))
		return false;
	empty_state_slots[1] = true;
	if (nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 0, empty_state_slots, 3, empty_ring_slots, 3, false))
		return false;
	empty_state_slots[1] = false;
	empty_ring_slots[2] = true;
	if (nvenc_iterative_flush_is_drained(0, 0, 0, 0, 0, 0, empty_state_slots, 3, empty_ring_slots, 3, false))
		return false;

	/* Only encoder-submitted frames block a rate change; frames retained solely
	 * by external lookahead may be encoded with the new rate-control config. */
	bool safe_slots[3] = {false, false, false};
	if (!nvenc_iterative_reconfigure_safe(safe_slots, 3, 0, 0, 0, 0, 0))
		return false;
	if (nvenc_iterative_reconfigure_safe(safe_slots, 3, 1, 0, 0, 0, 0) ||
	    nvenc_iterative_reconfigure_safe(safe_slots, 3, 0, 0, 0, 0, 1))
		return false;
	safe_slots[1] = true;
	if (nvenc_iterative_reconfigure_safe(safe_slots, 3, 0, 0, 0, 0, 0) ||
	    nvenc_iterative_reconfigure_safe(safe_slots, 3, 0, 1, 0, 0, 0) ||
	    nvenc_iterative_reconfigure_safe(safe_slots, 3, 0, 0, 1, 0, 0) ||
	    nvenc_iterative_reconfigure_safe(safe_slots, 3, 0, 0, 0, 1, 0) ||
	    nvenc_iterative_reconfigure_safe(safe_slots, 3, 0, 0, 0, 0, 1))
		return false;

	/* The first H.264/HEVC decode timestamp includes the configured reorder delay;
	 * AV1 uses the input PTS directly. */
	int64_t seed_dts = 0;
	if (!nvenc_iterative_initial_decode_dts(0, false, 2, 1001, &seed_dts) || seed_dts != -2002 ||
	    !nvenc_iterative_initial_decode_dts(0, true, 2, 1001, &seed_dts) || seed_dts != 0 ||
	    nvenc_iterative_initial_decode_dts(INT64_MIN, false, 1, 1, &seed_dts))
		return false;

	/* Decode DTS advances once per source frame, including skipped frames with no packet. */
	int64_t next_dts = 0;
	if (!nvenc_iterative_next_decode_dts(-2002, 1001, &next_dts) || next_dts != -1001 ||
	    !nvenc_iterative_next_decode_dts(next_dts, 1001, &next_dts) || next_dts != 0 ||
	    nvenc_iterative_next_decode_dts(INT64_MAX, 1, &next_dts))
		return false;

	/* AV1 hidden reference, intervening B frame and OVERLAY remain in
	 * NVENC decode order, with distinct monotonically increasing DTS values. */
	int64_t hidden_dts = 0, bframe_dts = 0, overlay_dts = 0;
	if (!nvenc_iterative_next_decode_dts(100, 2, &hidden_dts) || hidden_dts != 102 ||
	    !nvenc_iterative_next_decode_dts(hidden_dts, 2, &bframe_dts) || bframe_dts != 104 ||
	    !nvenc_iterative_next_decode_dts(bframe_dts, 2, &overlay_dts) || overlay_dts != 106 ||
	    nvenc_iterative_next_decode_dts(INT64_MAX, 1, &overlay_dts) ||
	    nvenc_iterative_next_decode_dts(100, 0, &overlay_dts))
		return false;

	/* ROI deltas preserve the full signed codec range, including +51 for
	 * H.264/HEVC and +127 for AV1. */
	if (nvenc_iterative_roi_qp_delta(false, -1.0) != 51 ||
	    nvenc_iterative_roi_qp_delta(false, 1.0) != -51 ||
	    nvenc_iterative_roi_qp_delta(true, -1.0) != 127 ||
	    nvenc_iterative_roi_qp_delta(true, 1.0) != -128 ||
	    nvenc_iterative_roi_qp_delta(true, NAN) != 0)
		return false;

	/* Reject non-finite measurements, but allow a finite candidate to replace a non-finite incumbent. */
	struct nvenc_iterative_measurement non_finite = {NAN, 128, 0, 0, true, true};
	if (nvenc_iterative_candidate_better(&non_finite, &below[2], target) ||
	    !nvenc_iterative_candidate_better(&below[2], &non_finite, target) ||
	    nvenc_iterative_next_qp_delta(NULL, 1, target, -51, 51, &next_delta) ||
	    nvenc_iterative_next_qp_delta(&below[0], 1, NAN, -51, 51, &next_delta) ||
	    nvenc_iterative_next_qp_delta(&below[0], 1, target, INT32_MIN, INT32_MAX, &next_delta))
		return false;

	/* A bracket proposal must be legal and must not repeat an evaluated delta. */
	struct nvenc_iterative_measurement bracket[] = {
		{38.0, 180, -4, 0, true, true},
		{42.0, 160, 4, 1, true, true},
	};
	if (!nvenc_iterative_next_qp_delta(bracket, 2, target, -51, 51, &next_delta))
		return false;
	if (next_delta == -4 || next_delta == 4 || next_delta < -51 || next_delta > 51)
		return false;

	return true;
}

static bool nvenc_video_frame_duration_logic_tests()
{
	uint64_t duration = 0;
	if (!nvenc_frame_duration_ticks(1001, 1, &duration) || duration != 1001 ||
	    !nvenc_frame_duration_ticks(1001, 2, &duration) || duration != 2002 ||
	    !nvenc_frame_duration_ticks(1, 3, &duration) || duration != 3 ||
	    nvenc_frame_duration_ticks(0, 2, &duration) ||
	    nvenc_frame_duration_ticks(1001, 0, &duration) ||
	    nvenc_frame_duration_ticks(1001, 2, nullptr))
		return false;

	/* The normal B-frame timestamp offset and iterative duration now use the
	 * same complete frame interval rather than one base composition tick. */
	int64_t dts = 0;
	if (!nvenc_iterative_initial_decode_dts(0, false, 2, 2002, &dts) || dts != -4004 ||
	    !nvenc_iterative_initial_decode_dts(0, true, 2, 2002, &dts) || dts != 0)
		return false;
	return true;
}

static bool nvenc_busy_policy_logic_tests()
{
	const uint64_t start = 1000000ULL;
	const uint64_t timeout = NVENC_BUSY_NO_PROGRESS_TIMEOUT_NS;

	if (nvenc_busy_no_progress_timed_out(false, start, start + timeout * 2) ||
	    nvenc_busy_no_progress_timed_out(true, start, start) ||
	    nvenc_busy_no_progress_timed_out(true, start, start + timeout - 1) ||
	    !nvenc_busy_no_progress_timed_out(true, start, start + timeout) ||
	    !nvenc_busy_no_progress_timed_out(true, start, start + timeout + 1) ||
	    nvenc_busy_no_progress_timed_out(true, start + 1, start))
		return false;

	/* Completion progress restarts the no-progress interval. */
	const uint64_t after_progress = start + timeout - 10;
	if (nvenc_busy_no_progress_timed_out(true, after_progress, after_progress + 9) ||
	    !nvenc_busy_no_progress_timed_out(true, after_progress, after_progress + timeout))
		return false;

	return true;
}

int main(int argc, char **argv)
{
	/* Run pure logic tests only when explicitly requested by CTest or a developer.
	 * The production capability probe must run independently of these tests. */
	if (argc == 2 && string_view(argv[1]) == "--logic-only")
		return iterative_selection_logic_tests() && nvenc_video_frame_duration_logic_tests() &&
			       nvenc_busy_policy_logic_tests()
		       ? 0
		       : 1;

	future<int> f = async(launch::async, check_thread);
	future_status status = f.wait_for(2.5s);

	if (status == future_status::timeout) {
		exit(1);
	}

	return f.get();
}
