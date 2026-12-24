#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>

#include "obs-packet-timebase.h"

static void integer_video_timebase(void **state)
{
	(void)state;
	assert_int_equal(obs_packet_timestamp_to_usec(60, 1, 60), 1000000);
	assert_int_equal(obs_packet_timestamp_to_usec(30, 1, 60), 500000);
}

static void fractional_video_timebase(void **state)
{
	(void)state;
	/* 30 ticks at 30000/1001 fps span exactly 1.001 seconds. */
	assert_int_equal(obs_packet_timestamp_to_usec(30, 1001, 30000), 1001000);
	assert_int_equal(obs_packet_timestamp_to_usec(60, 1001, 60000), 1001000);
}

static void audio_timebase(void **state)
{
	(void)state;
	assert_int_equal(obs_packet_timestamp_to_usec(48000, 1, 48000), 1000000);
	assert_int_equal(obs_packet_timestamp_to_usec(1, 1, 3), 333333);
}

static void negative_timestamps_round_toward_zero(void **state)
{
	(void)state;
	assert_int_equal(obs_packet_timestamp_to_usec(-30, 1001, 30000), -1001000);
	assert_int_equal(obs_packet_timestamp_to_usec(-1, 1, 3), -333333);
}

static void frame_rate_divisor_is_in_pts_step_not_timebase(void **state)
{
	(void)state;
	/* A divisor-two encoder advances PTS by two source ticks per packet.
	 * Thirty packets at 60 fps therefore represent half a second. */
	assert_int_equal(obs_packet_timestamp_to_usec(30, 1, 60), 500000);
}

static void invalid_timebase_returns_zero(void **state)
{
	(void)state;
	assert_int_equal(obs_packet_timestamp_to_usec(100, 0, 60), 0);
	assert_int_equal(obs_packet_timestamp_to_usec(100, 1, 0), 0);
	assert_int_equal(obs_packet_timestamp_to_usec(100, -1, 60), 0);
}

static void conversion_saturates_without_signed_overflow(void **state)
{
	(void)state;
	assert_int_equal(obs_packet_timestamp_to_usec(INT64_MAX, 1, 1), INT64_MAX);
	assert_int_equal(obs_packet_timestamp_to_usec(INT64_MIN, 1, 1), INT64_MIN);
	assert_int_equal(obs_packet_timestamp_to_usec(INT64_MIN, 1, 1000000), INT64_MIN);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(integer_video_timebase),
		cmocka_unit_test(fractional_video_timebase),
		cmocka_unit_test(audio_timebase),
		cmocka_unit_test(negative_timestamps_round_toward_zero),
		cmocka_unit_test(frame_rate_divisor_is_in_pts_step_not_timebase),
		cmocka_unit_test(invalid_timebase_returns_zero),
		cmocka_unit_test(conversion_saturates_without_signed_overflow),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
