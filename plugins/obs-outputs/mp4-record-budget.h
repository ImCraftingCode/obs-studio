#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MP4_RECORD_QUEUE_CAPACITY 8192U
#define MP4_RECORD_QUEUE_MAX_BYTES ((size_t)32 * 1024U * 1024U)
#define MP4_RECORD_RETAINED_MAX_BYTES ((size_t)256 * 1024U * 1024U)

/* FFmpeg movenc fragment flush policy, not a live packet-reference queue. */
#define MP4_MOV_FRAGMENT_MAX_BYTES ((size_t)128 * 1024U * 1024U)
#define MP4_MOV_FRAGMENT_DURATION_US UINT64_C(2000000)

enum mp4_record_admission_result {
	MP4_RECORD_ADMISSION_ACCEPTED,
	MP4_RECORD_ADMISSION_QUEUE_COUNT_LIMIT,
	MP4_RECORD_ADMISSION_QUEUE_BYTES_LIMIT,
	MP4_RECORD_ADMISSION_RETAINED_BYTES_LIMIT,
};

static inline enum mp4_record_admission_result
mp4_record_check_admission(size_t queue_count, size_t queue_bytes, size_t retained_bytes, size_t item_bytes)
{
	if (queue_count >= MP4_RECORD_QUEUE_CAPACITY)
		return MP4_RECORD_ADMISSION_QUEUE_COUNT_LIMIT;
	if (queue_bytes > MP4_RECORD_QUEUE_MAX_BYTES ||
	    item_bytes > MP4_RECORD_QUEUE_MAX_BYTES - queue_bytes)
		return MP4_RECORD_ADMISSION_QUEUE_BYTES_LIMIT;
	if (retained_bytes > MP4_RECORD_RETAINED_MAX_BYTES ||
	    item_bytes > MP4_RECORD_RETAINED_MAX_BYTES - retained_bytes)
		return MP4_RECORD_ADMISSION_RETAINED_BYTES_LIMIT;
	return MP4_RECORD_ADMISSION_ACCEPTED;
}

