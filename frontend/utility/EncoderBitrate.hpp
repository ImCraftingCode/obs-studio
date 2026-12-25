#pragma once

#include <obs-data.h>

#include <cmath>
#include <cstdint>
#include <limits>

namespace obs_frontend {

inline constexpr double KbpsPerMiBPerSecond = 8388.608;

inline int64_t GetVideoBitrateKbps(obs_data_t *settings)
{
	if (!settings)
		return 0;

	const bool has_mibs_user = obs_data_has_user_value(settings, "bitrate_mibs");
	const bool has_legacy_user = obs_data_has_user_value(settings, "bitrate");
	const bool has_mibs_default = obs_data_has_default_value(settings, "bitrate_mibs");

	// Match encoder migration precedence: an explicitly configured MiB/s value
	// wins; otherwise a legacy Kbps value wins over the encoder default.
	if (has_mibs_user || (!has_legacy_user && has_mibs_default)) {
		const double bitrate_mibs = obs_data_get_double(settings, "bitrate_mibs");
		if (!std::isfinite(bitrate_mibs) || bitrate_mibs <= 0.0)
			return 0;

		const double bitrate_kbps = bitrate_mibs * KbpsPerMiBPerSecond;
		if (bitrate_kbps >= static_cast<double>(std::numeric_limits<int64_t>::max()))
			return std::numeric_limits<int64_t>::max();

		return static_cast<int64_t>(std::llround(bitrate_kbps));
	}

	return obs_data_get_int(settings, "bitrate");
}

inline void SetVideoBitrateKbps(obs_data_t *settings, int64_t bitrate_kbps)
{
	if (!settings)
		return;

	obs_data_set_int(settings, "bitrate", bitrate_kbps);

	if (obs_data_has_user_value(settings, "bitrate_mibs") ||
	    obs_data_has_default_value(settings, "bitrate_mibs")) {
		obs_data_set_double(settings, "bitrate_mibs",
				    static_cast<double>(bitrate_kbps) / KbpsPerMiBPerSecond);
	}
}

} // namespace obs_frontend
