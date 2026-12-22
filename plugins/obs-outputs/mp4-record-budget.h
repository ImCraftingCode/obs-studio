#pragma once

#include <stdbool.h>
#include <stddef.h>

#define MP4_RECORD_QUEUE_CAPACITY 8192U
#define MP4_RECORD_QUEUE_MAX_BYTES ((size_t)32 * 1024U * 1024U)
#define MP4_RECORD_FRAGMENT_MAX_BYTES ((size_t)192 * 1024U * 1024U)
#define MP4_RECORD_RETAINED_MAX_BYTES ((size_t)256 * 1024U * 1024U)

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

static inline bool mp4_record_fragment_can_accept(size_t pending_bytes, size_t item_bytes)
{
	return pending_bytes <= MP4_RECORD_FRAGMENT_MAX_BYTES &&
	       item_bytes <= MP4_RECORD_FRAGMENT_MAX_BYTES - pending_bytes;
}
