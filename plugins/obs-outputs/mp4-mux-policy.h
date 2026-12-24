#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * FFmpeg 8.1.2 has a zero-sample hybrid-fragmented trailer failure. The
 * initial empty_moov is already written at header time, so an empty recording
 * must not enter the affected trailer path. A normal non-empty recording
 * still receives its trailer unless the caller explicitly requests a
 * fragmented-only result.
 */
static inline bool mp4_mux_should_write_trailer(bool skip_finalisation, uint64_t packets_written)
{
	return !skip_finalisation && packets_written != 0;
}
