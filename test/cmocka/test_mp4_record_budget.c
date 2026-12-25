#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>

#include "mp4-record-budget.h"
#include "mp4-mux-policy.h"

static void mov_video_timing_respects_frame_rate_divisors(void **state)
{
	(void)state;
	int32_t average_num = 0;
	int32_t average_den = 0;
	uint32_t duration = 0;

	assert_true(mp4_mux_video_timing(60, 1, 1, &average_num, &average_den, &duration));
	assert_int_equal(average_num, 60);
	assert_int_equal(average_den, 1);
	assert_int_equal(duration, 1);

	assert_true(mp4_mux_video_timing(60, 1, 2, &average_num, &average_den, &duration));
	assert_int_equal(average_num, 30);
	assert_int_equal(average_den, 1);
	assert_int_equal(duration, 2);

	assert_true(mp4_mux_video_timing(30000, 1001, 2, &average_num, &average_den, &duration));
	assert_int_equal(average_num, 15000);
	assert_int_equal(average_den, 1001);
	assert_int_equal(duration, 2);

	assert_true(mp4_mux_video_timing(60000, 1001, 3, &average_num, &average_den, &duration));
	assert_int_equal(average_num, 20000);
	assert_int_equal(average_den, 1001);
	assert_int_equal(duration, 3);

	assert_false(mp4_mux_video_timing(0, 1001, 1, &average_num, &average_den, &duration));
	assert_false(mp4_mux_video_timing(30000, 0, 1, &average_num, &average_den, &duration));
	assert_false(mp4_mux_video_timing(30000, 1001, 0, &average_num, &average_den, &duration));
	assert_false(mp4_mux_video_timing(1, INT32_MAX, 2, &average_num, &average_den, &duration));
}

static void worker_queue_and_retained_budget_are_independent(void **state)
{
	(void)state;
	const size_t MiB = 1024U * 1024U;
	assert_int_equal(mp4_record_check_admission(64, 2 * MiB, 160 * MiB, MiB),
			 MP4_RECORD_ADMISSION_ACCEPTED);
}

static void worker_queue_byte_limit_is_enforced(void **state)
{
	(void)state;
	const size_t MiB = 1024U * 1024U;
	assert_int_equal(mp4_record_check_admission(10, 31 * MiB, 31 * MiB, MiB),
			 MP4_RECORD_ADMISSION_ACCEPTED);
	assert_int_equal(mp4_record_check_admission(10, 31 * MiB, 31 * MiB, MiB + 1),
			 MP4_RECORD_ADMISSION_QUEUE_BYTES_LIMIT);
}

static void worker_queue_packet_count_limit_is_enforced(void **state)
{
	(void)state;
	assert_int_equal(mp4_record_check_admission(MP4_RECORD_QUEUE_CAPACITY - 1, 0, 0, 1),
			 MP4_RECORD_ADMISSION_ACCEPTED);
	assert_int_equal(mp4_record_check_admission(MP4_RECORD_QUEUE_CAPACITY, 0, 0, 1),
			 MP4_RECORD_ADMISSION_QUEUE_COUNT_LIMIT);
}

static void total_retained_budget_includes_all_stages(void **state)
{
	(void)state;
	const size_t MiB = 1024U * 1024U;
	assert_int_equal(mp4_record_check_admission(10, MiB, MP4_RECORD_RETAINED_MAX_BYTES - MiB, MiB),
			 MP4_RECORD_ADMISSION_ACCEPTED);
	assert_int_equal(mp4_record_check_admission(10, MiB, MP4_RECORD_RETAINED_MAX_BYTES - MiB + 1, MiB),
			 MP4_RECORD_ADMISSION_RETAINED_BYTES_LIMIT);
}

static void mov_fragment_policy_is_bounded(void **state)
{
	(void)state;
	assert_int_equal(MP4_MOV_FRAGMENT_MAX_BYTES, 128U * 1024U * 1024U);
	assert_int_equal(MP4_MOV_FRAGMENT_DURATION_US, UINT64_C(2000000));
}

static void clean_recordings_write_trailer(void **state)
{
	(void)state;
	assert_true(mp4_mux_should_write_trailer(false, false));
}

static void fragmented_only_recording_skips_trailer(void **state)
{
	(void)state;
	assert_false(mp4_mux_should_write_trailer(true, false));
}

static void previous_mux_or_storage_failure_skips_trailer(void **state)
{
	(void)state;
	assert_false(mp4_mux_should_write_trailer(false, true));
	assert_false(mp4_mux_should_write_trailer(true, true));
}

static void muxer_packet_admission_stops_after_failure(void **state)
{
	(void)state;
	assert_true(mp4_mux_can_accept_packet(false, true, false));
	assert_false(mp4_mux_can_accept_packet(true, true, false));
	assert_false(mp4_mux_can_accept_packet(false, false, false));
	assert_false(mp4_mux_can_accept_packet(false, true, true));
}

static void budget_arithmetic_rejects_over_limit_inputs(void **state)
{
	(void)state;
	assert_int_equal(mp4_record_check_admission(0, SIZE_MAX, 0, 1),
			 MP4_RECORD_ADMISSION_QUEUE_BYTES_LIMIT);
	assert_int_equal(mp4_record_check_admission(0, 0, SIZE_MAX, 1),
			 MP4_RECORD_ADMISSION_RETAINED_BYTES_LIMIT);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(mov_video_timing_respects_frame_rate_divisors),
		cmocka_unit_test(worker_queue_and_retained_budget_are_independent),
		cmocka_unit_test(worker_queue_byte_limit_is_enforced),
		cmocka_unit_test(worker_queue_packet_count_limit_is_enforced),
		cmocka_unit_test(total_retained_budget_includes_all_stages),
		cmocka_unit_test(mov_fragment_policy_is_bounded),
		cmocka_unit_test(clean_recordings_write_trailer),
		cmocka_unit_test(fragmented_only_recording_skips_trailer),
		cmocka_unit_test(previous_mux_or_storage_failure_skips_trailer),
		cmocka_unit_test(muxer_packet_admission_stops_after_failure),
		cmocka_unit_test(budget_arithmetic_rejects_over_limit_inputs),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
