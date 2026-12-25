#include <stdbool.h>
#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>

#include "obs-output-interleaver.h"

static void video_waits_for_every_active_audio_track(void **state)
{
	(void)state;
	const int64_t video_highest[] = {300};
	const bool video_active[] = {true};
	const int64_t audio_highest[] = {200, 150, INT64_MIN};
	const bool audio_active[] = {true, true, false};

	assert_true(obs_output_interleaver_can_emit(video_highest, video_active, 1,
						    audio_highest, audio_active, 3, true, 0, 100));
	assert_false(obs_output_interleaver_can_emit(video_highest, video_active, 1,
						     audio_highest, audio_active, 3, true, 0, 150));
	assert_false(obs_output_interleaver_can_emit(video_highest, video_active, 1,
						     audio_highest, audio_active, 3, true, 0, 200));
}

static void audio_waits_for_every_other_audio_and_video_track(void **state)
{
	(void)state;
	const int64_t video_highest[] = {300, 175};
	const bool video_active[] = {true, true};
	const int64_t audio_highest[] = {INT64_MIN, 250};
	const bool audio_active[] = {true, true};

	assert_true(obs_output_interleaver_can_emit(video_highest, video_active, 2,
						    audio_highest, audio_active, 2, false, 0, 100));
	assert_false(obs_output_interleaver_can_emit(video_highest, video_active, 2,
						     audio_highest, audio_active, 2, false, 0, 175));
	assert_false(obs_output_interleaver_can_emit(video_highest, video_active, 2,
						     audio_highest, audio_active, 2, false, 0, 250));
}

static void inactive_tracks_and_candidate_track_are_excluded(void **state)
{
	(void)state;
	const int64_t video_highest[] = {INT64_MIN, 120};
	const bool video_active[] = {true, false};
	const int64_t audio_highest[] = {INT64_MIN, INT64_MIN};
	const bool audio_active[] = {false, false};

	assert_true(obs_output_interleaver_can_emit(video_highest, video_active, 2,
						    audio_highest, audio_active, 2, true, 0, 100));
	assert_false(obs_output_interleaver_can_emit(video_highest, video_active, 2,
						     audio_highest, audio_active, 2, true, 1, 100));
	assert_false(obs_output_interleaver_can_emit(video_highest, video_active, 2,
						     audio_highest, audio_active, 2, false, 3, 100));
}


static void bounded_retention_enforces_byte_and_packet_limits(void **state)
{
	(void)state;
	assert_true(obs_output_interleaver_can_retain(0, 0, 1));
	assert_true(obs_output_interleaver_can_retain(4, OBS_OUTPUT_INTERLEAVER_MAX_BYTES - 1, 1));
	assert_false(obs_output_interleaver_can_retain(4, OBS_OUTPUT_INTERLEAVER_MAX_BYTES, 1));
	assert_false(obs_output_interleaver_can_retain(4, 0, (size_t)OBS_OUTPUT_INTERLEAVER_MAX_BYTES + 1));
	assert_false(obs_output_interleaver_can_retain(OBS_OUTPUT_INTERLEAVER_MAX_PACKETS, 0, 0));
	assert_false(obs_output_interleaver_can_retain(1, (size_t)OBS_OUTPUT_INTERLEAVER_MAX_BYTES + 1, 0));
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(video_waits_for_every_active_audio_track),
		cmocka_unit_test(audio_waits_for_every_other_audio_and_video_track),
		cmocka_unit_test(inactive_tracks_and_candidate_track_are_excluded),
		cmocka_unit_test(bounded_retention_enforces_byte_and_packet_limits),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
