#pragma once

#include <stdbool.h>
#include <limits.h>
#include <stdint.h>

static inline uint64_t mp4_mux_gcd_u64(uint64_t a, uint64_t b)
{
	while (b) {
		const uint64_t remainder = a % b;
		a = b;
		b = remainder;
	}
	return a;
}

/*
 * OBS timestamps remain in the composition frame time base. A divisor-N
 * encoder advances packet PTS/DTS by N ticks, so each MOV sample duration is
 * N source ticks and the advertised average frame rate is divided by N.
 */
static inline bool mp4_mux_video_timing(uint32_t fps_num, uint32_t fps_den, uint32_t frame_rate_divisor,
					int32_t *average_rate_num, int32_t *average_rate_den,
					uint32_t *frame_duration)
{
	if (!fps_num || !fps_den || !frame_rate_divisor || !average_rate_num || !average_rate_den ||
	    !frame_duration || fps_num > INT32_MAX || fps_den > INT32_MAX)
		return false;

	uint64_t numerator = fps_num;
	uint64_t denominator = (uint64_t)fps_den * frame_rate_divisor;
	const uint64_t divisor = mp4_mux_gcd_u64(numerator, denominator);
	numerator /= divisor;
	denominator /= divisor;
	if (!numerator || !denominator || numerator > INT32_MAX || denominator > INT32_MAX)
		return false;

	*average_rate_num = (int32_t)numerator;
	*average_rate_den = (int32_t)denominator;
	*frame_duration = frame_rate_divisor;
	return true;
}

/*
 * FFmpeg 8.1.3 includes the upstream movenc no-sample fragment-flush fix.
 * Every clean stop writes a trailer, including an empty recording. Trailer
 * conversion is bypassed for explicit fragmented-only output or after a
 * previous muxing/storage failure, when complete fragments must be preserved.
 */
static inline bool mp4_mux_should_write_trailer(bool skip_finalisation, bool previous_failure)
{
	return !skip_finalisation && !previous_failure;
}

static inline bool mp4_mux_can_accept_packet(bool finalised, bool header_written, bool previous_failure)
{
	return !finalised && header_written && !previous_failure;
}
