#pragma once

#include <stdbool.h>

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
