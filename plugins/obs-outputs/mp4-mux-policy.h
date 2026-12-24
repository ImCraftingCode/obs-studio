#pragma once

#include <stdbool.h>

/*
 * FFmpeg 8.1.3 includes the upstream movenc no-sample fragment-flush fix.
 * Every clean stop writes a trailer, including an empty recording. The only
 * trailer bypass is an explicit fragmented-only output request.
 */
static inline bool mp4_mux_should_write_trailer(bool skip_finalisation, bool previous_failure)
{
	return !skip_finalisation && !previous_failure;
}
