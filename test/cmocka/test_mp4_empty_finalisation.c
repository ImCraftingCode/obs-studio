/*
 * Copyright (c) 2026 ImCraftingCode contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 */

#include <cmocka.h>

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <libavcodec/codec_id.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>

struct memory_io {
	uint8_t *data;
	size_t size;
	size_t capacity;
	int64_t position;
};

static int memory_io_write(void *opaque, const uint8_t *buffer, int size)
{
	struct memory_io *io = opaque;
	if (!io || (!buffer && size) || size < 0)
		return AVERROR(EINVAL);
	if (!size)
		return 0;
	if (io->position < 0 || (uint64_t)io->position > (uint64_t)INT64_MAX - (uint64_t)size ||
	    (uint64_t)io->position > (uint64_t)SIZE_MAX - (uint64_t)size)
		return AVERROR(EINVAL);

	const size_t end = (size_t)io->position + (size_t)size;
	if (end > io->capacity) {
		size_t capacity = io->capacity ? io->capacity : 4096;
		while (capacity < end) {
			if (capacity > SIZE_MAX / 2) {
				capacity = end;
				break;
			}
			capacity *= 2;
		}
		uint8_t *data = av_realloc(io->data, capacity);
		if (!data)
			return AVERROR(ENOMEM);
		io->data = data;
		io->capacity = capacity;
	}

	if ((size_t)io->position > io->size)
		memset(io->data + io->size, 0, (size_t)io->position - io->size);
	memcpy(io->data + (size_t)io->position, buffer, (size_t)size);
	io->position = (int64_t)end;
	if (end > io->size)
		io->size = end;
	return size;
}

static int64_t memory_io_seek(void *opaque, int64_t offset, int whence)
{
	struct memory_io *io = opaque;
	if (!io)
		return AVERROR(EINVAL);
	if (whence & AVSEEK_SIZE) {
		if (io->size > INT64_MAX)
			return AVERROR(EINVAL);
		return (int64_t)io->size;
	}

	whence &= ~AVSEEK_FORCE;
	int64_t base;
	switch (whence) {
	case SEEK_SET:
		base = 0;
		break;
	case SEEK_CUR:
		base = io->position;
		break;
	case SEEK_END:
		if (io->size > INT64_MAX)
			return AVERROR(EINVAL);
		base = (int64_t)io->size;
		break;
	default:
		return AVERROR(EINVAL);
	}
	if (base < 0 || (offset > 0 && base > INT64_MAX - offset) || (offset < 0 && offset < -base))
		return AVERROR(EINVAL);
	const int64_t position = base + offset;
	if ((uint64_t)position > (uint64_t)SIZE_MAX)
		return AVERROR(EINVAL);
	io->position = position;
	return position;
}

static void empty_hybrid_mp4_finalises_without_packets(void **state)
{
	(void)state;
	struct memory_io storage = {0};
	AVFormatContext *format = NULL;
	AVIOContext *avio = NULL;
	AVDictionary *options = NULL;
	AVStream *stream = NULL;
	int format_result = avformat_alloc_output_context2(&format, NULL, "mp4", NULL);
	int header_result = AVERROR(EINVAL);
	int trailer_result = AVERROR(EINVAL);
	int io_error = AVERROR(EINVAL);
	bool avio_created = false;
	bool stream_created = false;
	size_t output_size = 0;

	if (format_result >= 0 && format) {
		uint8_t *io_buffer = av_malloc(4096);
		if (io_buffer) {
			avio = avio_alloc_context(io_buffer, 4096, 1, &storage, NULL, memory_io_write, memory_io_seek);
			if (avio) {
				avio_created = true;
				avio->seekable = AVIO_SEEKABLE_NORMAL;
				format->pb = avio;
				format->flags |= AVFMT_FLAG_CUSTOM_IO;
				format->max_interleave_delta = 0;
				stream = avformat_new_stream(format, NULL);
				if (stream) {
					stream_created = true;
					stream->id = 1;
					stream->time_base = (AVRational){1, 30};
					stream->avg_frame_rate = (AVRational){30, 1};
					stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
					stream->codecpar->codec_id = AV_CODEC_ID_MPEG4;
					stream->codecpar->codec_tag = 0;
					stream->codecpar->width = 64;
					stream->codecpar->height = 64;
					stream->codecpar->format = AV_PIX_FMT_YUV420P;
					av_dict_set(&options, "movflags", "hybrid_fragmented+empty_moov+frag_keyframe", 0);
					av_dict_set(&options, "frag_duration", "2000000", 0);
					av_dict_set(&options, "frag_size", "134217728", 0);
					header_result = avformat_write_header(format, &options);
					if (header_result >= 0)
						trailer_result = av_write_trailer(format);
				}
			} else {
				av_free(io_buffer);
			}
		}
	}

	av_dict_free(&options);
	if (avio) {
		avio_flush(avio);
		io_error = avio->error;
	}
	output_size = storage.size;
	if (format) {
		format->pb = NULL;
		avformat_free_context(format);
	}
	if (avio) {
		av_freep(&avio->buffer);
		avio_context_free(&avio);
	}
	av_freep(&storage.data);

	assert_int_equal(format_result, 0);
	assert_true(avio_created);
	assert_true(stream_created);
	assert_int_equal(header_result, 0);
	assert_int_equal(trailer_result, 0);
	assert_int_equal(io_error, 0);
	assert_true(output_size > 0);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(empty_hybrid_mp4_finalises_without_packets),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
