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

#include "buffered-file-serializer.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>

#include "bmem.h"
#include "platform.h"
#include "threading.h"
#include "dstr.h"

static const size_t DEFAULT_BUF_SIZE = 256ULL * 1048576ULL; // 256 MiB
static const size_t DEFAULT_CHUNK_SIZE = 1048576;           // 1 MiB
static const size_t MIN_WRITE_SIZE = 65536;                 // 64 KiB

/*
 * Each block owns one contiguous file range. The producer copies packet bytes
 * into a reusable block once; the I/O thread writes directly from that block.
 * Blocks are recycled after the write completes, so queue growth never moves
 * existing payload data.
 */
struct io_block {
	struct io_block *next;
	uint64_t seek_offset;
	size_t data_length;
	bool ready;
	unsigned char data[];
};

struct io_buffer {
	bool active;
	bool shutdown_requested;
	bool output_error;

	os_event_t *buffer_space_available_event;
	os_event_t *new_data_available_event;
	os_event_t *flush_completed_event;
	pthread_t io_thread;
	pthread_mutex_t data_mutex;
	pthread_mutex_t flush_mutex;
	FILE *output_file;
	bool flush_requested;

	struct io_block *queue_head;
	struct io_block *queue_tail;
	struct io_block *write_tail;
	struct io_block *free_blocks;

	uint64_t next_pos;
	uint64_t end_pos;

	/* The memory limit includes block headers, queued blocks and the block
	 * currently being written. Recycled blocks remain allocated for reuse. */
	size_t buffer_size;
	size_t block_size;
	size_t min_write_size;
	size_t block_allocation_size;
	size_t allocated_size;
	size_t in_flight_blocks;

	/* Diagnostic counters protected by data_mutex. */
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
	uint64_t producer_wait_start_ns;
	bool producer_waiting;
};

struct file_output_data {
	struct dstr filename;
	struct io_buffer io;
};

static void io_set_error(struct io_buffer *io)
{
	/*
	 * Serialize event signalling with the producer's event-reset path. This
	 * prevents an error signal from being lost between the producer checking
	 * output_error and resetting the buffer-space event.
	 */
	pthread_mutex_lock(&io->data_mutex);
	os_atomic_set_bool(&io->output_error, true);

	if (io->buffer_space_available_event)
		os_event_signal(io->buffer_space_available_event);
	if (io->new_data_available_event)
		os_event_signal(io->new_data_available_event);
	if (io->flush_completed_event)
		os_event_signal(io->flush_completed_event);
	pthread_mutex_unlock(&io->data_mutex);
}

/* Must be called with data_mutex held. */
static struct io_block *io_acquire_block(struct io_buffer *io, bool *budget_exhausted)
{
	struct io_block *block = io->free_blocks;
	*budget_exhausted = false;

	if (block) {
		io->free_blocks = block->next;
	} else {
		if (io->allocated_size > io->buffer_size - io->block_allocation_size) {
			*budget_exhausted = true;
			return NULL;
		}

		block = bmalloc(io->block_allocation_size);
		if (!block)
			return NULL;

		io->allocated_size += io->block_allocation_size;
	}

	block->next = NULL;
	block->seek_offset = io->next_pos;
	block->data_length = 0;
	block->ready = false;

	if (io->queue_tail)
		io->queue_tail->next = block;
	else
		io->queue_head = block;

	io->queue_tail = block;
	io->write_tail = block;
	return block;
}

static void io_recycle_block(struct io_buffer *io, struct io_block *block, bool write_attempted,
				     size_t bytes_written, uint64_t write_time_ns)
{
	pthread_mutex_lock(&io->data_mutex);

	if (block->data_length <= io->in_flight_bytes)
		io->in_flight_bytes -= block->data_length;
	else
		io->in_flight_bytes = 0;

	if (write_attempted) {
		io->write_count++;
		io->write_time_ns = write_time_ns > UINT64_MAX - io->write_time_ns
				    ? UINT64_MAX
				    : io->write_time_ns + write_time_ns;
		if (write_time_ns > io->max_write_time_ns)
			io->max_write_time_ns = write_time_ns;
		io->bytes_written = bytes_written > UINT64_MAX - io->bytes_written
				    ? UINT64_MAX
				    : io->bytes_written + bytes_written;
	}

	block->data_length = 0;
	block->ready = false;
	block->next = io->free_blocks;
	io->free_blocks = block;
	if (io->in_flight_blocks)
		io->in_flight_blocks--;

	os_event_signal(io->buffer_space_available_event);
	pthread_mutex_unlock(&io->data_mutex);
}

static void *io_thread(void *opaque)
{
	struct file_output_data *out = opaque;
	struct io_buffer *io = &out->io;
	uint64_t current_position = 0;

	os_set_thread_name("buffered writer i/o thread");

	for (;;) {
		os_event_wait(io->new_data_available_event);

		for (;;) {
			pthread_mutex_lock(&io->data_mutex);

			const bool shutting_down = os_atomic_load_bool(&io->shutdown_requested);
			struct io_block *block = io->queue_head;

			/*
			 * Keep very small partial writes together while more data is likely
			 * to arrive. Full blocks are made ready by the producer. A partial
			 * block is detached once it reaches the selected profile's minimum
			 * write size, or immediately during a seek or shutdown.
			 */
			if (block && !block->ready &&
			    (block->data_length >= io->min_write_size || shutting_down)) {
				block->ready = true;
				if (io->write_tail == block)
					io->write_tail = NULL;
			}

			if (!block || !block->ready) {
				/*
				 * A flush request becomes complete only after all blocks that
				 * preceded it have reached fwrite and no producer-owned partial
				 * block remains. fflush runs on this thread because it owns FILE.
				 */
				const bool flush_file = io->flush_requested && !block && !io->write_tail &&
						io->in_flight_blocks == 0;
				if (flush_file) {
					io->flush_requested = false;
					pthread_mutex_unlock(&io->data_mutex);

					const uint64_t flush_start_ns = os_gettime_ns();
					errno = 0;
					const int flush_result = fflush(io->output_file);
					const uint64_t flush_time_ns = os_gettime_ns() - flush_start_ns;
					if (flush_result != 0) {
						const int flush_error = errno ? errno : EIO;
						blog(LOG_ERROR, "Error flushing '%s': %s", out->filename.array,
						     strerror(flush_error));
						io_set_error(io);
					} else {
						pthread_mutex_lock(&io->data_mutex);
						io->flush_count++;
						io->flush_time_ns = flush_time_ns > UINT64_MAX - io->flush_time_ns
								    ? UINT64_MAX
								    : io->flush_time_ns + flush_time_ns;
						if (flush_time_ns > io->max_flush_time_ns)
							io->max_flush_time_ns = flush_time_ns;
						pthread_mutex_unlock(&io->data_mutex);
					}

					os_event_signal(io->flush_completed_event);
					continue;
				}

				const bool finished = shutting_down && !block;
				if (!finished)
					os_event_reset(io->new_data_available_event);

				pthread_mutex_unlock(&io->data_mutex);
				if (finished)
					goto cleanup;
				break;
			}

			/* Transfer ownership of this block to the I/O thread. */
			io->queue_head = block->next;
			if (!io->queue_head)
				io->queue_tail = NULL;
			if (io->write_tail == block)
				io->write_tail = NULL;
			block->next = NULL;
			if (block->data_length <= io->queued_bytes)
				io->queued_bytes -= block->data_length;
			else
				io->queued_bytes = 0;
			io->in_flight_bytes += block->data_length;
			io->in_flight_blocks++;

			pthread_mutex_unlock(&io->data_mutex);

			bool write_ok = true;
			bool write_attempted = false;
			size_t bytes_written = 0;
			uint64_t write_time_ns = 0;

			if (block->seek_offset != current_position) {
				int seek_error = 0;
				if (block->seek_offset > INT64_MAX) {
					seek_error = EINVAL;
				} else {
					errno = 0;
					if (os_fseeki64(io->output_file, (int64_t)block->seek_offset, SEEK_SET) != 0)
						seek_error = errno ? errno : EIO;
				}

				if (seek_error) {
					blog(LOG_ERROR, "Error seeking in '%s': %s", out->filename.array,
					     strerror(seek_error));
					io_set_error(io);
					write_ok = false;
				} else {
					current_position = block->seek_offset;
				}
			}

			if (write_ok) {
				const uint64_t write_start_ns = os_gettime_ns();
				errno = 0;
				write_attempted = true;
				bytes_written = fwrite(block->data, 1, block->data_length, io->output_file);
				write_time_ns = os_gettime_ns() - write_start_ns;
				if (bytes_written != block->data_length) {
					int write_error = errno ? errno : EIO;
					blog(LOG_ERROR, "Error writing to '%s': %s (%zu != %zu)",
					     out->filename.array, strerror(write_error), bytes_written, block->data_length);
					io_set_error(io);
					write_ok = false;
				} else {
					current_position = block->seek_offset + block->data_length;
				}
			}

			io_recycle_block(io, block, write_attempted, bytes_written, write_time_ns);

			if (!write_ok)
				goto cleanup;
		}
	}

cleanup:
	errno = 0;
	if (fclose(io->output_file) != 0) {
		int close_error = errno ? errno : EIO;
		blog(LOG_ERROR, "Error closing '%s': %s", out->filename.array, strerror(close_error));
		io_set_error(io);
	}
	io->output_file = NULL;

	/* A producer may have been waiting when the worker exited on an error. */
	os_event_signal(io->buffer_space_available_event);
	return NULL;
}

/* ========================================================================== */
/* Serializer Implementation                                                  */

static int64_t file_output_seek(void *opaque, int64_t offset, enum serialize_seek_type seek_type)
{
	struct file_output_data *out = opaque;
	struct io_buffer *io = &out->io;
	bool notify_writer = false;
	bool invalid_position = false;

	pthread_mutex_lock(&io->data_mutex);

	if (os_atomic_load_bool(&io->output_error) || os_atomic_load_bool(&io->shutdown_requested)) {
		pthread_mutex_unlock(&io->data_mutex);
		return -1;
	}

	const uint64_t current_pos = io->next_pos;
	uint64_t next_pos = current_pos;

	if (current_pos > INT64_MAX || io->end_pos > INT64_MAX) {
		pthread_mutex_unlock(&io->data_mutex);
		blog(LOG_ERROR, "Rejected invalid output position in '%s'", out->filename.array);
		io_set_error(io);
		return -1;
	}

	switch (seek_type) {
	case SERIALIZE_SEEK_START:
		if (offset < 0) {
			invalid_position = true;
			break;
		}
		next_pos = (uint64_t)offset;
		break;

	case SERIALIZE_SEEK_CURRENT:
	case SERIALIZE_SEEK_END: {
		/* Match file_output_serializer: offsets are signed relative to the
		 * current cursor or the highest written position, respectively. */
		const uint64_t base_pos =
			seek_type == SERIALIZE_SEEK_END ? io->end_pos : current_pos;
		if (offset < 0) {
			/* Avoid negating INT64_MIN. */
			const uint64_t magnitude = (uint64_t)(-(offset + 1)) + 1;
			if (magnitude > base_pos) {
				invalid_position = true;
				break;
			}
			next_pos = base_pos - magnitude;
		} else {
			const uint64_t magnitude = (uint64_t)offset;
			if (magnitude > (uint64_t)INT64_MAX - base_pos) {
				invalid_position = true;
				break;
			}
			next_pos = base_pos + magnitude;
		}
		break;
	}

	default:
		invalid_position = true;
		break;
	}

	if (invalid_position || next_pos > INT64_MAX) {
		pthread_mutex_unlock(&io->data_mutex);
		blog(LOG_ERROR, "Rejected invalid seek offset %" PRId64 " in '%s'", offset,
		     out->filename.array);
		io_set_error(io);
		return -1;
	}

	/*
	 * A seek that breaks contiguity closes the current block. The queue keeps
	 * blocks in serializer order, so the writer completes all earlier bytes
	 * before applying the next block's file offset.
	 */
	if (io->write_tail) {
		struct io_block *block = io->write_tail;
		if (block->data_length > io->block_size || block->seek_offset > INT64_MAX ||
		    (uint64_t)block->data_length > (uint64_t)INT64_MAX - block->seek_offset) {
			pthread_mutex_unlock(&io->data_mutex);
			blog(LOG_ERROR, "Output block position overflow in '%s'", out->filename.array);
			io_set_error(io);
			return -1;
		}

		uint64_t block_end = block->seek_offset + block->data_length;
		if (block_end != next_pos) {
			block->ready = true;
			io->write_tail = NULL;
			notify_writer = true;
		}
	}

	io->next_pos = next_pos;
	pthread_mutex_unlock(&io->data_mutex);

	if (notify_writer)
		os_event_signal(io->new_data_available_event);

	return (int64_t)next_pos;
}

static size_t file_output_write(void *opaque, const void *buf, size_t buf_size)
{
	struct file_output_data *out = opaque;
	struct io_buffer *io = &out->io;
	const unsigned char *src = buf;
	size_t remaining = buf_size;

	if (!buf_size)
		return 0;

	while (remaining) {
		pthread_mutex_lock(&io->data_mutex);

		if (os_atomic_load_bool(&io->output_error) || os_atomic_load_bool(&io->shutdown_requested)) {
			pthread_mutex_unlock(&io->data_mutex);
			break;
		}

		struct io_block *block = io->write_tail;

		/* Protect ordering and arithmetic if a caller changed the virtual position. */
		if (block) {
			if (block->data_length > io->block_size || block->seek_offset > INT64_MAX ||
			    (uint64_t)block->data_length > (uint64_t)INT64_MAX - block->seek_offset) {
				pthread_mutex_unlock(&io->data_mutex);
				blog(LOG_ERROR, "Output block position overflow in '%s'", out->filename.array);
				io_set_error(io);
				break;
			}
			if (block->seek_offset + block->data_length != io->next_pos) {
				block->ready = true;
				io->write_tail = NULL;
				os_event_signal(io->new_data_available_event);
				block = NULL;
			}
		}

		if (!block) {
			bool budget_exhausted = false;
			block = io_acquire_block(io, &budget_exhausted);
			if (!block) {
				/*
				 * Queue pressure is recoverable while another block is queued
				 * or in flight. A real allocation failure with no outstanding
				 * block cannot recover by waiting, so report it instead.
				 */
				if (!budget_exhausted && !io->queue_head && !io->in_flight_blocks) {
					blog(LOG_ERROR, "Unable to allocate a %zu-byte output block for '%s'",
					     io->block_allocation_size, out->filename.array);
					pthread_mutex_unlock(&io->data_mutex);
					io_set_error(io);
					break;
				}

				os_event_reset(io->buffer_space_available_event);
				const uint64_t wait_start_ns = os_gettime_ns();
				io->producer_waiting = true;
				io->producer_wait_start_ns = wait_start_ns;
				io->producer_wait_count++;
				pthread_mutex_unlock(&io->data_mutex);
				os_event_wait(io->buffer_space_available_event);

				const uint64_t wait_time_ns = os_gettime_ns() - wait_start_ns;
				pthread_mutex_lock(&io->data_mutex);
				io->producer_waiting = false;
				io->producer_wait_time_ns = wait_time_ns > UINT64_MAX - io->producer_wait_time_ns
							    ? UINT64_MAX
							    : io->producer_wait_time_ns + wait_time_ns;
				if (wait_time_ns > io->max_producer_wait_ns)
					io->max_producer_wait_ns = wait_time_ns;
				pthread_mutex_unlock(&io->data_mutex);
				continue;
			}
		}

		if (block->data_length > io->block_size) {
			pthread_mutex_unlock(&io->data_mutex);
			blog(LOG_ERROR, "Invalid output block length while writing '%s'", out->filename.array);
			io_set_error(io);
			break;
		}

		size_t available = io->block_size - block->data_length;
		size_t copy_size = remaining < available ? remaining : available;

		if ((uint64_t)copy_size > (uint64_t)INT64_MAX - io->next_pos) {
			pthread_mutex_unlock(&io->data_mutex);
			blog(LOG_ERROR, "Output position overflow while writing '%s'", out->filename.array);
			io_set_error(io);
			break;
		}

		memcpy(block->data + block->data_length, src, copy_size);
		block->data_length += copy_size;
		io->queued_bytes += copy_size;
		const size_t pending_bytes = io->queued_bytes + io->in_flight_bytes;
		if (pending_bytes > io->peak_pending_bytes)
			io->peak_pending_bytes = pending_bytes;
		io->next_pos += copy_size;
		if (io->next_pos > io->end_pos)
			io->end_pos = io->next_pos;

		src += copy_size;
		remaining -= copy_size;

		if (block->data_length == io->block_size) {
			block->ready = true;
			io->write_tail = NULL;
			os_event_signal(io->new_data_available_event);
		}

		pthread_mutex_unlock(&io->data_mutex);
	}

	/* Wake the writer for partial blocks; it retains writes below the selected profile threshold. */
	if (remaining != buf_size)
		os_event_signal(io->new_data_available_event);

	return buf_size - remaining;
}

static int64_t file_output_get_pos(void *opaque)
{
	struct file_output_data *out = opaque;
	struct io_buffer *io = &out->io;

	pthread_mutex_lock(&io->data_mutex);
	int64_t position = -1;
	if (!os_atomic_load_bool(&io->output_error) && io->next_pos <= INT64_MAX)
		position = (int64_t)io->next_pos;
	pthread_mutex_unlock(&io->data_mutex);

	return position;
}

bool buffered_file_serializer_get_stats(const struct serializer *s,
					struct buffered_file_serializer_stats *stats)
{
	if (!s || !s->data || !stats)
		return false;

	struct file_output_data *out = s->data;
	struct io_buffer *io = &out->io;
	const uint64_t now_ns = os_gettime_ns();

	pthread_mutex_lock(&io->data_mutex);
	stats->buffer_capacity_bytes = io->buffer_size;
	stats->allocated_bytes = io->allocated_size;
	stats->queued_bytes = io->queued_bytes;
	stats->in_flight_bytes = io->in_flight_bytes;
	stats->peak_pending_bytes = io->peak_pending_bytes;
	stats->bytes_written = io->bytes_written;
	stats->write_time_ns = io->write_time_ns;
	stats->write_count = io->write_count;
	stats->max_write_time_ns = io->max_write_time_ns;
	stats->flush_time_ns = io->flush_time_ns;
	stats->flush_count = io->flush_count;
	stats->max_flush_time_ns = io->max_flush_time_ns;
	stats->producer_wait_time_ns = io->producer_wait_time_ns;
	stats->producer_wait_count = io->producer_wait_count;
	stats->max_producer_wait_ns = io->max_producer_wait_ns;
	stats->producer_waiting = io->producer_waiting;
	stats->current_producer_wait_ns =
		io->producer_waiting && now_ns >= io->producer_wait_start_ns ? now_ns - io->producer_wait_start_ns : 0;
	stats->output_error = os_atomic_load_bool(&io->output_error);
	pthread_mutex_unlock(&io->data_mutex);

	return true;
}

/*
 * Drain all queued blocks and flush the FILE stream to the operating system's
 * file cache. This is a process-crash recovery boundary, not a forced
 * filesystem/device durability operation (no fsync or FlushFileBuffers).
 *
 * The serializer has one producer. Calls to flush and finish are serialized
 * by flush_mutex; the I/O thread remains the sole owner of FILE operations.
 */
bool buffered_file_serializer_flush(struct serializer *s)
{
	if (!s || !s->data)
		return false;

	struct file_output_data *out = s->data;
	struct io_buffer *io = &out->io;

	pthread_mutex_lock(&io->flush_mutex);
	pthread_mutex_lock(&io->data_mutex);
	if (os_atomic_load_bool(&io->output_error) || os_atomic_load_bool(&io->shutdown_requested) ||
	    !io->active) {
		pthread_mutex_unlock(&io->data_mutex);
		pthread_mutex_unlock(&io->flush_mutex);
		return false;
	}

	os_event_reset(io->flush_completed_event);
	io->flush_requested = true;
	if (io->write_tail) {
		io->write_tail->ready = true;
		io->write_tail = NULL;
	}
	os_event_signal(io->new_data_available_event);
	pthread_mutex_unlock(&io->data_mutex);

	os_event_wait(io->flush_completed_event);
	const bool success = !os_atomic_load_bool(&io->output_error);
	pthread_mutex_unlock(&io->flush_mutex);
	return success;
}

bool buffered_file_serializer_init_defaults(struct serializer *s, const char *path)
{
	return buffered_file_serializer_init(s, path, 0, 0);
}

bool buffered_file_serializer_init(struct serializer *s, const char *path, size_t max_bufsize, size_t chunk_size)
{
	return buffered_file_serializer_init_profile(s, path, max_bufsize, chunk_size,
						     BUFFERED_FILE_STORAGE_BALANCED);
}

bool buffered_file_serializer_init_profile(struct serializer *s, const char *path, size_t max_bufsize,
					   size_t chunk_size, enum buffered_file_storage_profile profile)
{
	if (!s || !path || !*path)
		return false;

	struct file_output_data *out = bzalloc(sizeof(*out));
	if (!out)
		return false;

	dstr_init_copy(&out->filename, path);

	out->io.buffer_size = max_bufsize ? max_bufsize : DEFAULT_BUF_SIZE;

	/*
	 * HDD: retain larger sequential batches (256 KiB minimum partial write).
	 * SATA SSD: release smaller batches sooner to reduce queueing latency.
	 * NVMe: allow larger blocks and batches, reducing the number of file-write
	 * calls while keeping the same bounded memory budget and single writer.
	 */
	switch (profile) {
	case BUFFERED_FILE_STORAGE_HDD:
		out->io.block_size = chunk_size ? chunk_size : DEFAULT_CHUNK_SIZE;
		out->io.min_write_size = 256 * 1024;
		break;
	case BUFFERED_FILE_STORAGE_SATA_SSD:
		out->io.block_size = chunk_size ? chunk_size : DEFAULT_CHUNK_SIZE;
		out->io.min_write_size = 16384;
		break;
	case BUFFERED_FILE_STORAGE_NVME:
		out->io.block_size = chunk_size ? chunk_size : 2 * DEFAULT_CHUNK_SIZE;
		out->io.min_write_size = 131072;
		break;
	case BUFFERED_FILE_STORAGE_BALANCED:
	default:
		out->io.block_size = chunk_size ? chunk_size : DEFAULT_CHUNK_SIZE;
		out->io.min_write_size = MIN_WRITE_SIZE;
		break;
	}

	if (out->io.buffer_size <= sizeof(struct io_block)) {
		blog(LOG_ERROR, "Output buffer limit is too small for '%s'", path);
		dstr_free(&out->filename);
		bfree(out);
		return false;
	}

	/* Count block metadata as part of the hard memory limit. */
	if (out->io.block_size > out->io.buffer_size - sizeof(struct io_block))
		out->io.block_size = out->io.buffer_size - sizeof(struct io_block);
	if (out->io.min_write_size > out->io.block_size)
		out->io.min_write_size = out->io.block_size;
	out->io.block_allocation_size = sizeof(struct io_block) + out->io.block_size;

	out->io.output_file = os_fopen(path, "wb");
	if (!out->io.output_file) {
		dstr_free(&out->filename);
		bfree(out);
		return false;
	}

	int ret = pthread_mutex_init(&out->io.data_mutex, NULL);
	if (ret != 0) {
		blog(LOG_ERROR, "Unable to initialize output writer mutex: %s", strerror(ret));
		fclose(out->io.output_file);
		dstr_free(&out->filename);
		bfree(out);
		return false;
	}

	ret = pthread_mutex_init(&out->io.flush_mutex, NULL);
	if (ret != 0) {
		blog(LOG_ERROR, "Unable to initialize output flush mutex: %s", strerror(ret));
		pthread_mutex_destroy(&out->io.data_mutex);
		fclose(out->io.output_file);
		dstr_free(&out->filename);
		bfree(out);
		return false;
	}

	ret = os_event_init(&out->io.buffer_space_available_event, OS_EVENT_TYPE_AUTO);
	if (ret != 0) {
		blog(LOG_ERROR, "Unable to initialize output buffer event: %s", strerror(ret));
		pthread_mutex_destroy(&out->io.flush_mutex);
		pthread_mutex_destroy(&out->io.data_mutex);
		fclose(out->io.output_file);
		dstr_free(&out->filename);
		bfree(out);
		return false;
	}

	ret = os_event_init(&out->io.new_data_available_event, OS_EVENT_TYPE_AUTO);
	if (ret != 0) {
		blog(LOG_ERROR, "Unable to initialize output data event: %s", strerror(ret));
		os_event_destroy(out->io.buffer_space_available_event);
		pthread_mutex_destroy(&out->io.flush_mutex);
		pthread_mutex_destroy(&out->io.data_mutex);
		fclose(out->io.output_file);
		dstr_free(&out->filename);
		bfree(out);
		return false;
	}

	ret = os_event_init(&out->io.flush_completed_event, OS_EVENT_TYPE_AUTO);
	if (ret != 0) {
		blog(LOG_ERROR, "Unable to initialize output flush event: %s", strerror(ret));
		os_event_destroy(out->io.new_data_available_event);
		os_event_destroy(out->io.buffer_space_available_event);
		pthread_mutex_destroy(&out->io.flush_mutex);
		pthread_mutex_destroy(&out->io.data_mutex);
		fclose(out->io.output_file);
		dstr_free(&out->filename);
		bfree(out);
		return false;
	}

	ret = pthread_create(&out->io.io_thread, NULL, io_thread, out);
	if (ret != 0) {
		blog(LOG_ERROR, "Unable to create output writer thread: %s", strerror(ret));
		os_event_destroy(out->io.flush_completed_event);
		os_event_destroy(out->io.new_data_available_event);
		os_event_destroy(out->io.buffer_space_available_event);
		pthread_mutex_destroy(&out->io.flush_mutex);
		pthread_mutex_destroy(&out->io.data_mutex);
		fclose(out->io.output_file);
		dstr_free(&out->filename);
		bfree(out);
		return false;
	}

	out->io.active = true;

	s->data = out;
	s->read = NULL;
	s->write = file_output_write;
	s->seek = file_output_seek;
	s->get_pos = file_output_get_pos;
	return true;
}

bool buffered_file_serializer_finish(struct serializer *s)
{
	if (!s)
		return false;

	struct file_output_data *out = s->data;
	if (!out)
		return true;

	struct io_buffer *io = &out->io;

	pthread_mutex_lock(&io->flush_mutex);
	if (io->active) {
		pthread_mutex_lock(&io->data_mutex);
		os_atomic_set_bool(&io->shutdown_requested, true);

		/* Make the final partial block writable before joining the worker. */
		if (io->write_tail) {
			io->write_tail->ready = true;
			io->write_tail = NULL;
		}

		os_event_signal(io->new_data_available_event);
		os_event_signal(io->buffer_space_available_event);
		pthread_mutex_unlock(&io->data_mutex);

		int ret = pthread_join(io->io_thread, NULL);
		if (ret != 0) {
			blog(LOG_ERROR, "Unable to join output writer thread: %s", strerror(ret));
			pthread_mutex_unlock(&io->flush_mutex);
			return false;
		}

		io->active = false;
	}

	bool success = !os_atomic_load_bool(&io->output_error);

	os_event_destroy(io->flush_completed_event);
	os_event_destroy(io->new_data_available_event);
	os_event_destroy(io->buffer_space_available_event);
	pthread_mutex_destroy(&io->data_mutex);
	pthread_mutex_unlock(&io->flush_mutex);
	pthread_mutex_destroy(&io->flush_mutex);

	/* After the worker has joined, every block is either queued or recycled. */
	struct io_block *block = io->queue_head;
	while (block) {
		struct io_block *next = block->next;
		bfree(block);
		block = next;
	}

	block = io->free_blocks;
	while (block) {
		struct io_block *next = block->next;
		bfree(block);
		block = next;
	}

	blog(LOG_DEBUG, "Final output block allocation: %zu KiB", io->allocated_size / 1024);

	dstr_free(&out->filename);
	bfree(out);

	s->data = NULL;
	s->read = NULL;
	s->write = NULL;
	s->seek = NULL;
	s->get_pos = NULL;

	return success;
}

void buffered_file_serializer_free(struct serializer *s)
{
	(void)buffered_file_serializer_finish(s);
}
