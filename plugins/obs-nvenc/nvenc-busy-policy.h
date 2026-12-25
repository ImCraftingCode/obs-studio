#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * NV_ENC_ERR_ENCODER_BUSY is retryable while output completions continue to
 * make progress. A continuous period with no completed output is terminal;
 * callers reset the timer when buffers_queued decreases.
 */
#define NVENC_BUSY_NO_PROGRESS_TIMEOUT_NS (20ULL * 1000ULL * 1000ULL * 1000ULL)

static inline bool nvenc_busy_no_progress_timed_out(bool timer_started, uint64_t started_ns,
					    uint64_t now_ns)
{
	return timer_started && now_ns >= started_ns &&
	       now_ns - started_ns >= NVENC_BUSY_NO_PROGRESS_TIMEOUT_NS;
}
