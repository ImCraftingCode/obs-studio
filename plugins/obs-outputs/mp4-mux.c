/******************************************************************************
    Copyright (C) 2026 by ImCraftingCode contributors

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.
******************************************************************************/

#include "mp4-mux.h"
#include "mp4-mux-policy.h"
#include "mp4-record-budget.h"

#include <obs-avc.h>
#include <obs-hevc.h>
#include <obs-module.h>
#include <media-io/audio-io.h>
#include <media-io/video-io.h>
#include <util/bmem.h>
#include <util/buffered-file-serializer.h>
#include <util/dstr.h>

#include "rtmp-av1.h"
#ifdef ENABLE_HEVC
#include "rtmp-hevc.h"
#endif

#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#define MP4_MUX_IO_BUFFER_SIZE (64 * 1024)
#define MP4_MUX_MAX_TRACKS 16

struct mp4_mux_track {
	obs_encoder_t *encoder;
	AVStream *stream;
	enum obs_encoder_type type;
	int audio_frame_size;
	uint32_t video_frame_duration;
	int audio_channels;
	int audio_bytes_per_sample;
};

struct mp4_mux {
	obs_output_t *output;
	struct serializer *serializer;
	AVFormatContext *format;
	AVIOContext *avio;
	struct mp4_mux_track tracks[MP4_MUX_MAX_TRACKS];
	size_t track_count;
	bool finalised;
	bool io_failed;
	bool header_written;
	enum mp4_mux_flags flags;
	enum mp4_flavor flavor;
	bool mux_failed;
	int64_t last_writer_flush_dts_usec;
	bool writer_flush_timestamp_set;
};

static void mp4_mux_log_av_error(const char *operation, int error)
{
	char message[AV_ERROR_MAX_STRING_SIZE] = {0};
	av_strerror(error, message, sizeof(message));
	blog(LOG_ERROR, "[%s] %s: %s (%d)", __FUNCTION__, operation, message, error);
}

static int mp4_mux_avio_write(void *opaque, const uint8_t *buffer, int size)
{
	struct mp4_mux *mux = opaque;
	if (!mux || !mux->serializer || !mux->serializer->write || !buffer || size < 0)
		return AVERROR(EINVAL);
	if (!size)
		return 0;

	size_t written = s_write(mux->serializer, buffer, (size_t)size);
	if (written != (size_t)size) {
		mux->io_failed = true;
		return AVERROR(EIO);
	}
	return size;
}

static int64_t mp4_mux_avio_seek(void *opaque, int64_t offset, int whence)
{
	struct mp4_mux *mux = opaque;
	if (!mux || !mux->serializer || !mux->serializer->seek || !mux->serializer->get_pos)
		return AVERROR(ENOSYS);

	if (whence & AVSEEK_SIZE) {
		const int64_t current = serializer_get_pos(mux->serializer);
		if (current < 0)
			return AVERROR(EIO);
		const int64_t end = serializer_seek(mux->serializer, 0, SERIALIZE_SEEK_END);
		if (end < 0 || serializer_seek(mux->serializer, current, SERIALIZE_SEEK_START) < 0)
			return AVERROR(EIO);
		return end;
	}

	whence &= ~AVSEEK_FORCE;
	enum serialize_seek_type type;
	switch (whence) {
	case SEEK_SET:
		type = SERIALIZE_SEEK_START;
		break;
	case SEEK_CUR:
		type = SERIALIZE_SEEK_CURRENT;
		break;
	case SEEK_END:
		type = SERIALIZE_SEEK_END;
		break;
	default:
		return AVERROR(EINVAL);
	}

	const int64_t position = serializer_seek(mux->serializer, offset, type);
	return position < 0 ? AVERROR(EIO) : position;
}

static enum AVCodecID mp4_mux_video_codec_id(const char *codec)
{
	if (!codec)
		return AV_CODEC_ID_NONE;
	if (strcmp(codec, "h264") == 0)
		return AV_CODEC_ID_H264;
	if (strcmp(codec, "hevc") == 0 || strcmp(codec, "h265") == 0)
		return AV_CODEC_ID_HEVC;
	if (strcmp(codec, "av1") == 0)
		return AV_CODEC_ID_AV1;
	if (strcmp(codec, "prores") == 0)
		return AV_CODEC_ID_PRORES;
	return AV_CODEC_ID_NONE;
}

static enum AVCodecID mp4_mux_audio_codec_id(const char *codec)
{
	if (!codec)
		return AV_CODEC_ID_NONE;
	if (strcmp(codec, "aac") == 0)
		return AV_CODEC_ID_AAC;
	if (strcmp(codec, "opus") == 0)
		return AV_CODEC_ID_OPUS;
	if (strcmp(codec, "flac") == 0)
		return AV_CODEC_ID_FLAC;
	if (strcmp(codec, "alac") == 0)
		return AV_CODEC_ID_ALAC;
	if (strcmp(codec, "pcm_s16le") == 0)
		return AV_CODEC_ID_PCM_S16LE;
	if (strcmp(codec, "pcm_s24le") == 0)
		return AV_CODEC_ID_PCM_S24LE;
	if (strcmp(codec, "pcm_f32le") == 0)
		return AV_CODEC_ID_PCM_F32LE;
	return AV_CODEC_ID_NONE;
}

static bool mp4_mux_set_extradata(AVCodecParameters *parameters, const uint8_t *data, size_t size)
{
	if (!size)
		return true;
	if (!data || size > INT_MAX || size > SIZE_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
		return false;

	parameters->extradata = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
	if (!parameters->extradata)
		return false;
	memcpy(parameters->extradata, data, size);
	parameters->extradata_size = (int)size;
	return true;
}

static bool mp4_mux_set_video_extradata(AVCodecParameters *parameters, obs_encoder_t *encoder)
{
	uint8_t *source = NULL;
	size_t source_size = 0;
	if (!obs_encoder_get_extra_data(encoder, &source, &source_size) || !source || !source_size)
		return parameters->codec_id == AV_CODEC_ID_PRORES;

	uint8_t *parsed = NULL;
	size_t parsed_size = source_size;
	switch (parameters->codec_id) {
	case AV_CODEC_ID_H264:
		parsed_size = obs_parse_avc_header(&parsed, source, source_size);
		break;
	case AV_CODEC_ID_HEVC:
#ifdef ENABLE_HEVC
		parsed_size = obs_parse_hevc_header(&parsed, source, source_size);
#else
		return false;
#endif
		break;
	case AV_CODEC_ID_AV1:
		parsed_size = obs_parse_av1_header(&parsed, source, source_size);
		break;
	case AV_CODEC_ID_PRORES:
		return mp4_mux_set_extradata(parameters, source, source_size);
	default:
		return false;
	}

	if (!parsed || !parsed_size) {
		bfree(parsed);
		return false;
	}
	bool success = mp4_mux_set_extradata(parameters, parsed, parsed_size);
	bfree(parsed);
	return success;
}

static void mp4_mux_set_video_colour(AVCodecParameters *parameters, obs_encoder_t *encoder)
{
	video_t *video = obs_encoder_video(encoder);
	const struct video_output_info *info = video ? video_output_get_info(video) : NULL;
	if (!info)
		return;

	parameters->color_range = resolve_video_range(info->format, info->range) == VIDEO_RANGE_FULL
					   ? AVCOL_RANGE_JPEG
					   : AVCOL_RANGE_MPEG;

	switch (info->colorspace) {
	case VIDEO_CS_601:
		parameters->color_primaries = AVCOL_PRI_SMPTE170M;
		parameters->color_trc = AVCOL_TRC_SMPTE170M;
		parameters->color_space = AVCOL_SPC_SMPTE170M;
		break;
	case VIDEO_CS_SRGB:
		parameters->color_primaries = AVCOL_PRI_BT709;
		parameters->color_trc = AVCOL_TRC_IEC61966_2_1;
		parameters->color_space = AVCOL_SPC_BT709;
		break;
	case VIDEO_CS_2100_PQ:
		parameters->color_primaries = AVCOL_PRI_BT2020;
		parameters->color_trc = AVCOL_TRC_SMPTE2084;
		parameters->color_space = AVCOL_SPC_BT2020_NCL;
		break;
	case VIDEO_CS_2100_HLG:
		parameters->color_primaries = AVCOL_PRI_BT2020;
		parameters->color_trc = AVCOL_TRC_ARIB_STD_B67;
		parameters->color_space = AVCOL_SPC_BT2020_NCL;
		break;
	case VIDEO_CS_DEFAULT:
	case VIDEO_CS_709:
	default:
		parameters->color_primaries = AVCOL_PRI_BT709;
		parameters->color_trc = AVCOL_TRC_BT709;
		parameters->color_space = AVCOL_SPC_BT709;
		break;
	}
}

static bool mp4_mux_add_video_track(struct mp4_mux *mux, obs_encoder_t *encoder)
{
	if (!encoder || mux->track_count >= MP4_MUX_MAX_TRACKS)
		return false;

	const char *codec = obs_encoder_get_codec(encoder);
	enum AVCodecID codec_id = mp4_mux_video_codec_id(codec);
	if (codec_id == AV_CODEC_ID_NONE) {
		blog(LOG_ERROR, "MP4/MOV does not support video codec '%s'.", codec ? codec : "(null)");
		return false;
	}

	video_t *video = obs_encoder_video(encoder);
	const struct video_output_info *info = video ? video_output_get_info(video) : NULL;
	int32_t average_rate_num = 0;
	int32_t average_rate_den = 0;
	uint32_t frame_duration = 0;
	const uint32_t frame_rate_divisor = obs_encoder_get_frame_rate_divisor(encoder);
	if (!info || !mp4_mux_video_timing(info->fps_num, info->fps_den, frame_rate_divisor,
					  &average_rate_num, &average_rate_den, &frame_duration)) {
		blog(LOG_ERROR, "MP4/MOV video encoder has invalid or unsupported frame timing information.");
		return false;
	}

	AVStream *stream = avformat_new_stream(mux->format, NULL);
	if (!stream)
		return false;
	AVCodecParameters *parameters = stream->codecpar;
	parameters->codec_type = AVMEDIA_TYPE_VIDEO;
	parameters->codec_id = codec_id;
	parameters->codec_tag = 0;
	parameters->width = (int)obs_encoder_get_width(encoder);
	parameters->height = (int)obs_encoder_get_height(encoder);
	if (parameters->width <= 0 || parameters->height <= 0)
		return false;
	mp4_mux_set_video_colour(parameters, encoder);
	if (!mp4_mux_set_video_extradata(parameters, encoder)) {
		blog(LOG_ERROR, "Unable to build MP4 codec configuration for video encoder '%s'.",
		     obs_encoder_get_name(encoder));
		return false;
	}

	stream->time_base = (AVRational){(int)info->fps_den, (int)info->fps_num};
	stream->avg_frame_rate = (AVRational){average_rate_num, average_rate_den};
	stream->id = (int)mux->track_count + 1;

	struct mp4_mux_track *track = &mux->tracks[mux->track_count++];
	track->encoder = encoder;
	track->stream = stream;
	track->type = OBS_ENCODER_VIDEO;
	track->video_frame_duration = frame_duration;
	return true;
}

static bool mp4_mux_add_audio_track(struct mp4_mux *mux, obs_encoder_t *encoder)
{
	if (!encoder || mux->track_count >= MP4_MUX_MAX_TRACKS)
		return false;

	const char *codec = obs_encoder_get_codec(encoder);
	enum AVCodecID codec_id = mp4_mux_audio_codec_id(codec);
	if (codec_id == AV_CODEC_ID_NONE) {
		blog(LOG_ERROR, "MP4/MOV does not support audio codec '%s'.", codec ? codec : "(null)");
		return false;
	}

	audio_t *audio = obs_encoder_audio(encoder);
	const struct audio_output_info *info = audio ? audio_output_get_info(audio) : NULL;
	const int sample_rate = info ? (int)info->samples_per_sec : 0;
	const int channels = audio ? (int)audio_output_get_channels(audio) : 0;
	if (sample_rate <= 0 || channels <= 0) {
		blog(LOG_ERROR, "MP4/MOV audio encoder has no valid sample-rate or channel-layout information.");
		return false;
	}

	AVStream *stream = avformat_new_stream(mux->format, NULL);
	if (!stream)
		return false;
	AVCodecParameters *parameters = stream->codecpar;
	parameters->codec_type = AVMEDIA_TYPE_AUDIO;
	parameters->codec_id = codec_id;
	parameters->codec_tag = 0;
	parameters->sample_rate = sample_rate;
	av_channel_layout_default(&parameters->ch_layout, channels);
	/*
	 * Match the channel ordering used when OBS's FFmpeg audio encoders are
	 * configured. In particular, libavutil's default five-channel layout is
	 * 5.0, while OBS's five-channel layout is 4.1; 2.1 is represented as
	 * 3.0 for the FFmpeg codecs that use that convention.
	 */
	switch (info->speakers) {
	case SPEAKERS_2POINT1:
		parameters->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_2POINT1;
		break;
	case SPEAKERS_4POINT1:
		parameters->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_4POINT1;
		break;
	case SPEAKERS_7POINT1:
		if (strcmp(codec, "alac") == 0)
			parameters->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_7POINT1_WIDE_BACK;
		break;
	default:
		break;
	}
	parameters->initial_padding = (int)obs_encoder_get_priming_samples(encoder);
	parameters->frame_size = (int)obs_encoder_get_frame_size(encoder);

	uint8_t *extra = NULL;
	size_t extra_size = 0;
	if (obs_encoder_get_extra_data(encoder, &extra, &extra_size) && extra && extra_size) {
		if (!mp4_mux_set_extradata(parameters, extra, extra_size))
			return false;
	}

	if (codec_id == AV_CODEC_ID_PCM_S16LE) {
		parameters->format = AV_SAMPLE_FMT_S16;
		parameters->bits_per_coded_sample = 16;
		parameters->block_align = channels * 2;
	} else if (codec_id == AV_CODEC_ID_PCM_S24LE) {
		parameters->format = AV_SAMPLE_FMT_S32;
		parameters->bits_per_coded_sample = 24;
		parameters->block_align = channels * 3;
	} else if (codec_id == AV_CODEC_ID_PCM_F32LE) {
		parameters->format = AV_SAMPLE_FMT_FLT;
		parameters->bits_per_coded_sample = 32;
		parameters->block_align = channels * 4;
	}
	if (parameters->block_align > 0)
		parameters->bit_rate = (int64_t)sample_rate * parameters->block_align * 8;
	stream->time_base = (AVRational){1, sample_rate};
	stream->id = (int)mux->track_count + 1;

	struct mp4_mux_track *track = &mux->tracks[mux->track_count++];
	track->encoder = encoder;
	track->stream = stream;
	track->type = OBS_ENCODER_AUDIO;
	track->audio_frame_size = parameters->frame_size;
	track->audio_channels = channels;
	track->audio_bytes_per_sample = codec_id == AV_CODEC_ID_PCM_S16LE ? 2 :
					codec_id == AV_CODEC_ID_PCM_S24LE ? 3 :
					codec_id == AV_CODEC_ID_PCM_F32LE ? 4 : 0;
	return true;
}

static bool mp4_mux_add_tracks(struct mp4_mux *mux)
{
	/*
	 * Encoder slots can be sparse: a multi-track output may use a later mixer
	 * index while earlier slots are empty. Scan every supported slot instead
	 * of treating the first NULL as the end of the list.
	 */
	for (size_t i = 0; i < MP4_MUX_MAX_TRACKS; i++) {
		obs_encoder_t *encoder = obs_output_get_video_encoder2(mux->output, i);
		if (encoder && !mp4_mux_add_video_track(mux, encoder))
			return false;
	}

	for (size_t i = 0; i < MP4_MUX_MAX_TRACKS; i++) {
		obs_encoder_t *encoder = obs_output_get_audio_encoder(mux->output, i);
		if (encoder && !mp4_mux_add_audio_track(mux, encoder))
			return false;
	}
	return mux->track_count != 0;
}

static struct mp4_mux_track *mp4_mux_find_track(struct mp4_mux *mux, const struct encoder_packet *packet)
{
	for (size_t i = 0; i < mux->track_count; i++) {
		if (mux->tracks[i].encoder == packet->encoder)
			return &mux->tracks[i];
	}
	return NULL;
}

static bool mp4_mux_flush_writer(struct mp4_mux *mux, const char *operation)
{
	if (!buffered_file_serializer_flush(mux->serializer)) {
		mux->io_failed = true;
		blog(LOG_ERROR, "[%s] Asynchronous file-writer flush failed while %s.", __FUNCTION__, operation);
		return false;
	}
	return true;
}

static bool mp4_mux_flush_io(struct mp4_mux *mux, const char *operation)
{
	avio_flush(mux->avio);
	if (mux->avio->error < 0 || mux->io_failed) {
		mux->io_failed = true;
		mp4_mux_log_av_error(operation, mux->avio->error);
		return false;
	}
	return mp4_mux_flush_writer(mux, operation);
}

static enum mp4_mux_submit_result mp4_mux_submit_error(struct mp4_mux *mux)
{
	if (mux)
		mux->mux_failed = true;
	return MP4_MUX_SUBMIT_ERROR;
}

static bool mp4_mux_write_header(struct mp4_mux *mux)
{
	AVDictionary *options = NULL;
	struct dstr movflags = {0};
	dstr_copy(&movflags, "hybrid_fragmented+empty_moov+frag_keyframe+delay_moov");
	if (mux->flags & MP4_USE_NEGATIVE_CTS)
		dstr_cat(&movflags, "+negative_cts_offsets");
	if (mux->flags & MP4_USE_MDTA_KEY_VALUE)
		dstr_cat(&movflags, "+use_metadata_tags");
	av_dict_set(&options, "movflags", movflags.array, 0);
	av_dict_set_int(&options, "frag_duration", (int64_t)MP4_MOV_FRAGMENT_DURATION_US, 0);
	av_dict_set_int(&options, "frag_size", (int64_t)MP4_MOV_FRAGMENT_MAX_BYTES, 0);
	dstr_free(&movflags);

	if (mux->flags & MP4_WRITE_ENCODER_INFO) {
		for (size_t i = 0; i < mux->track_count; i++) {
			const char *encoder_name = obs_encoder_get_id(mux->tracks[i].encoder);
			if (encoder_name)
				av_dict_set(&mux->tracks[i].stream->metadata, "encoder", encoder_name, 0);
		}
	}

	int result = avformat_write_header(mux->format, &options);
	av_dict_free(&options);
	if (result < 0) {
		mp4_mux_log_av_error("avformat_write_header", result);
		return false;
	}
	mux->header_written = true;
	/*
	 * Enqueue the muxer startup bytes without waiting for storage here:
	 * mp4_output_start() runs on the output-start caller. delay_moov keeps
	 * the initial moov buffered until the first fragment is cut, allowing
	 * FFmpeg to encode the actual per-track start offsets and edit lists.
	 * The recording worker commits each resulting fragment at its boundary.
	 */
	avio_flush(mux->avio);
	if (mux->avio->error < 0 || mux->io_failed) {
		mp4_mux_log_av_error("enqueueing the initial fragmented MP4/MOV header", mux->avio->error);
		return false;
	}
	return true;
}

struct mp4_mux *mp4_mux_create(obs_output_t *output, struct serializer *serializer, enum mp4_mux_flags flags,
			       enum mp4_flavor flavor)
{
	if (!output || !serializer || !serializer->write || !serializer->seek || !serializer->get_pos ||
	    flavor == FLAVOR_CMAF)
		return NULL;

	struct mp4_mux *mux = bzalloc(sizeof(*mux));
	if (!mux)
		return NULL;
	mux->output = output;
	mux->serializer = serializer;
	mux->flags = flags;
	mux->flavor = flavor;

	const char *format_name = flavor == FLAVOR_MOV ? "mov" : "mp4";
	int result = avformat_alloc_output_context2(&mux->format, NULL, format_name, NULL);
	if (result < 0 || !mux->format) {
		if (result < 0)
			mp4_mux_log_av_error("avformat_alloc_output_context2", result);
		mp4_mux_destroy(mux);
		return NULL;
	}

	uint8_t *io_buffer = av_malloc(MP4_MUX_IO_BUFFER_SIZE);
	if (!io_buffer) {
		mp4_mux_destroy(mux);
		return NULL;
	}
	mux->avio = avio_alloc_context(io_buffer, MP4_MUX_IO_BUFFER_SIZE, 1, mux, NULL, mp4_mux_avio_write,
				       mp4_mux_avio_seek);
	if (!mux->avio) {
		av_free(io_buffer);
		mp4_mux_destroy(mux);
		return NULL;
	}
	mux->avio->seekable = AVIO_SEEKABLE_NORMAL;
	mux->format->pb = mux->avio;
	mux->format->flags |= AVFMT_FLAG_CUSTOM_IO;
	mux->format->max_interleave_delta = 0;

	if (!mp4_mux_add_tracks(mux) || !mp4_mux_write_header(mux)) {
		mp4_mux_destroy(mux);
		return NULL;
	}

	blog(LOG_INFO, "Created FFmpeg %s muxer with hybrid fragmented output and a delayed initial moov; "
	     "fragment flush trigger is %llu ms or %zu MiB.",
	     format_name, (unsigned long long)(MP4_MOV_FRAGMENT_DURATION_US / 1000),
	     MP4_MOV_FRAGMENT_MAX_BYTES / (1024 * 1024));
	return mux;
}

enum mp4_mux_submit_result mp4_mux_submit_packet(struct mp4_mux *mux, struct encoder_packet *packet)
{
	if (!mux)
		return MP4_MUX_SUBMIT_ERROR;
	const bool previous_failure = mux->mux_failed || mux->io_failed || (mux->avio && mux->avio->error < 0);
	if (!packet || !packet->data || !packet->size ||
	    !mp4_mux_can_accept_packet(mux->finalised, mux->header_written, previous_failure))
		return mp4_mux_submit_error(mux);

	struct mp4_mux_track *track = mp4_mux_find_track(mux, packet);
	if (!track || (packet->type != track->type)) {
		blog(LOG_ERROR, "MP4/MOV received a packet for an encoder that has no configured stream.");
		return mp4_mux_submit_error(mux);
	}
	if (packet->timebase_num <= 0 || packet->timebase_den <= 0)
		return mp4_mux_submit_error(mux);

	struct encoder_packet converted = {0};
	switch (track->stream->codecpar->codec_id) {
	case AV_CODEC_ID_H264:
		obs_parse_avc_packet(&converted, packet);
		break;
	case AV_CODEC_ID_HEVC:
#ifdef ENABLE_HEVC
		obs_parse_hevc_packet(&converted, packet);
#else
		return mp4_mux_submit_error(mux);
#endif
		break;
	case AV_CODEC_ID_AV1:
		obs_parse_av1_packet(&converted, packet);
		break;
	default:
		obs_encoder_packet_ref(&converted, packet);
		break;
	}
	if (!converted.data || !converted.size || converted.size > INT_MAX) {
		obs_encoder_packet_release(&converted);
		return mp4_mux_submit_error(mux);
	}

	AVPacket *av_packet = av_packet_alloc();
	if (!av_packet) {
		obs_encoder_packet_release(&converted);
		return mp4_mux_submit_error(mux);
	}
	int result = av_new_packet(av_packet, (int)converted.size);
	if (result < 0) {
		av_packet_free(&av_packet);
		obs_encoder_packet_release(&converted);
		mp4_mux_log_av_error("av_new_packet", result);
		return mp4_mux_submit_error(mux);
	}
	memcpy(av_packet->data, converted.data, converted.size);
	av_packet->stream_index = track->stream->index;
	av_packet->pts = packet->pts;
	av_packet->dts = packet->dts;
	av_packet->duration = 0;
	av_packet->pos = -1;
	const AVRational packet_time_base = {(int)packet->timebase_num, (int)packet->timebase_den};
	av_packet->time_base = packet_time_base;
	if (converted.keyframe || packet->keyframe)
		av_packet->flags |= AV_PKT_FLAG_KEY;
	av_packet_rescale_ts(av_packet, packet_time_base, track->stream->time_base);
	av_packet->time_base = track->stream->time_base;

	/* Durations are in the negotiated muxer stream time base. OBS video PTS
	 * advances by frame_rate_divisor source ticks; audio duration is samples. */
	if (track->type == OBS_ENCODER_VIDEO) {
		av_packet->duration = av_rescale_q((int64_t)track->video_frame_duration, packet_time_base,
					   track->stream->time_base);
		if (av_packet->duration <= 0) {
			blog(LOG_ERROR, "MP4/MOV video sample duration could not be represented in the stream time base.");
			av_packet_free(&av_packet);
			obs_encoder_packet_release(&converted);
			return mp4_mux_submit_error(mux);
		}
	} else {
		av_packet->duration = track->audio_frame_size;
		if (track->audio_bytes_per_sample && track->audio_channels) {
			const int frame_bytes = track->audio_bytes_per_sample * track->audio_channels;
			if (frame_bytes > 0 && converted.size % (size_t)frame_bytes == 0)
				av_packet->duration = (int64_t)(converted.size / (size_t)frame_bytes);
		}
	}

	/*
	 * mp4-output's single recording worker is already the packet interleaver.
	 * Write directly instead of using av_interleaved_write_frame(), whose
	 * hidden per-stream queue is not covered by OBS's byte-based admission
	 * accounting. FFmpeg copies packet data to its IO/sample storage during
	 * this call; the OBS packet reference can be released immediately.
	 */
	result = av_write_frame(mux->format, av_packet);
	av_packet_free(&av_packet);
	obs_encoder_packet_release(&converted);
	if (result < 0) {
		mp4_mux_log_av_error("av_write_frame", result);
		return mp4_mux_submit_error(mux);
	}

	const bool first_packet = !mux->writer_flush_timestamp_set;
	const bool fragment_interval_elapsed =
		mux->writer_flush_timestamp_set && packet->dts_usec >= mux->last_writer_flush_dts_usec &&
		(uint64_t)packet->dts_usec - (uint64_t)mux->last_writer_flush_dts_usec >=
			MP4_MOV_FRAGMENT_DURATION_US;
	if (packet->keyframe || first_packet || fragment_interval_elapsed) {
		if (!mp4_mux_flush_io(mux, "flushing a recoverable MP4/MOV fragment boundary"))
			return mp4_mux_submit_error(mux);
		mux->last_writer_flush_dts_usec = packet->dts_usec;
		mux->writer_flush_timestamp_set = true;
	}
	return MP4_MUX_SUBMIT_SUCCESS;
}

bool mp4_mux_add_chapter(struct mp4_mux *mux, int64_t dts_usec, const char *name)
{
	if (!mux || !mux->format || mux->finalised || mux->mux_failed || mux->io_failed ||
	    (mux->avio && mux->avio->error < 0) || !name || dts_usec < 0)
		return false;

	AVChapter *chapter = av_mallocz(sizeof(*chapter));
	if (!chapter)
		return false;
	chapter->id = (int64_t)mux->format->nb_chapters + 1;
	chapter->time_base = (AVRational){1, 1000000};
	chapter->start = dts_usec;
	chapter->end = AV_NOPTS_VALUE;
	av_dict_set(&chapter->metadata, "title", name, 0);

	AVChapter **chapters = av_realloc_array(mux->format->chapters,
						(size_t)mux->format->nb_chapters + 1, sizeof(*chapters));
	if (!chapters) {
		av_dict_free(&chapter->metadata);
		av_free(chapter);
		return false;
	}
	mux->format->chapters = chapters;
	mux->format->chapters[mux->format->nb_chapters++] = chapter;
	if (mux->format->nb_chapters > 1) {
		AVChapter *previous = mux->format->chapters[mux->format->nb_chapters - 2];
		previous->end = dts_usec;
	}
	return true;
}

bool mp4_mux_commit_header(struct mp4_mux *mux)
{
	if (!mux || mux->finalised || !mux->header_written)
		return false;
	if (!mp4_mux_flush_io(mux, "committing MP4/MOV startup bytes before packet consumption")) {
		mux->mux_failed = true;
		return false;
	}
	return true;
}

bool mp4_mux_finalise(struct mp4_mux *mux)
{
	if (!mux || mux->finalised || !mux->format || !mux->header_written)
		return false;
	mux->finalised = true;

	const bool previous_failure = mux->mux_failed || mux->io_failed || mux->avio->error < 0;
	if (previous_failure) {
		/*
		 * Do not ask movenc to convert a failed recording into a conventional
		 * MP4. The last complete fragments were flushed at their recovery
		 * boundaries; flush only bytes already handed to the asynchronous
		 * writer, without pushing a possibly partial AVIO packet/trailer buffer.
		 */
		blog(LOG_ERROR,
		     "Skipping MP4/MOV trailer finalisation after an earlier muxing or storage failure; "
		     "preserving previously flushed fragments.");
		(void)mp4_mux_flush_writer(mux, "preserving completed MP4/MOV fragments after failure");
		return false;
	}

	int result = 0;
	/*
	 * Clean stop always writes the MOV trailer, including when no packet was
	 * submitted. FFmpeg 8.1.3+ contains the no-sample hybrid-fragment fix.
	 * MP4_SKIP_FINALISATION is the explicit fragmented-only mode.
	 */
	if (mp4_mux_should_write_trailer((mux->flags & MP4_SKIP_FINALISATION) != 0, previous_failure))
		result = av_write_trailer(mux->format);
	if (result < 0) {
		mux->mux_failed = true;
		mp4_mux_log_av_error("av_write_trailer", result);
		(void)mp4_mux_flush_writer(mux, "preserving completed MP4/MOV fragments after trailer failure");
		return false;
	}

	if (!mp4_mux_flush_io(mux, "flushing final MP4/MOV output")) {
		mux->mux_failed = true;
		return false;
	}
	return true;
}

void mp4_mux_destroy(struct mp4_mux *mux)
{
	if (!mux)
		return;

	/* Do not implicitly write a trailer here. On an earlier muxing failure,
	 * leaving already flushed moof/mdat fragments intact is preferable to
	 * trying to invent a clean final state during error cleanup. */
	if (mux->format) {
		mux->format->pb = NULL;
		avformat_free_context(mux->format);
		mux->format = NULL;
	}
	if (mux->avio) {
		av_freep(&mux->avio->buffer);
		avio_context_free(&mux->avio);
	}
	bfree(mux);
}
