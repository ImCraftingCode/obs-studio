/*
 * Copyright (c) 2024 Dennis Sädtler <dennis@obsproject.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once

#include <stdint.h>

#include "serializer.h"

#ifdef __cplusplus
extern "C" {
#endif

enum buffered_file_storage_profile {
	BUFFERED_FILE_STORAGE_BALANCED,
	BUFFERED_FILE_STORAGE_HDD,
	BUFFERED_FILE_STORAGE_SATA_SSD,
	BUFFERED_FILE_STORAGE_NVME,
};

/*
 * Live writer diagnostics. queued_bytes excludes the block currently being
 * written; in_flight_bytes accounts for that block. allocated_bytes is
 * retained block-pool memory and may remain allocated for reuse after writes
 * complete. write_time_ns measures time spent inside fwrite; flush_time_ns
 * measures fflush time at explicit recovery boundaries. fflush does not force
 * device-level or power-loss durability.
 */
struct buffered_file_serializer_stats {
	size_t buffer_capacity_bytes;
	size_t allocated_bytes;
	size_t queued_bytes;
	size_t in_flight_bytes;
	size_t peak_pending_bytes;
	uint64_t bytes_written;
	uint64_t write_time_ns;
	uint64_t write_count;
	uint64_t max_write_time_ns;
	uint64_t flush_time_ns;
	uint64_t flush_count;
	uint64_t max_flush_time_ns;
	uint64_t producer_wait_time_ns;
	uint64_t producer_wait_count;
	uint64_t max_producer_wait_ns;
	uint64_t current_producer_wait_ns;
	bool producer_waiting;
	bool output_error;
};

EXPORT bool buffered_file_serializer_init_defaults(struct serializer *s, const char *path);
EXPORT bool buffered_file_serializer_init(struct serializer *s, const char *path, size_t max_bufsize,
					  size_t chunk_size);
EXPORT bool buffered_file_serializer_init_profile(struct serializer *s, const char *path, size_t max_bufsize,
						   size_t chunk_size, enum buffered_file_storage_profile profile);
/*
 * Retrieves a thread-safe snapshot while the serializer is alive. The caller
 * must serialize this call against buffered_file_serializer_finish().
 */
EXPORT bool buffered_file_serializer_get_stats(const struct serializer *s,
					       struct buffered_file_serializer_stats *stats);
/*
 * Drains queued blocks and calls fflush on the writer thread. This is intended
 * for process-crash recovery boundaries; it does not call fsync or
 * FlushFileBuffers. Calls are serialized with finish().
 */
EXPORT bool buffered_file_serializer_flush(struct serializer *s);
/* Finishes queued writes, closes the file and returns whether all I/O succeeded. */
EXPORT bool buffered_file_serializer_finish(struct serializer *s);
/* Compatibility wrapper for callers that do not need the final I/O result. */
EXPORT void buffered_file_serializer_free(struct serializer *s);

#ifdef __cplusplus
}
#endif
