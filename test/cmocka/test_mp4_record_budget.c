#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>

#include "mp4-record-budget.h"

static void worker_queue_and_muxer_budget_are_independent(void **state)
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

static void fragment_budget_accepts_gop_headroom(void **state)
{
	(void)state;
	const size_t MiB = 1024U * 1024U;
	assert_true(mp4_record_fragment_can_accept(135 * MiB, MiB));
	assert_false(mp4_record_fragment_can_accept(191 * MiB, 2 * MiB));
	assert_false(mp4_record_fragment_can_accept(MP4_RECORD_FRAGMENT_MAX_BYTES, 1));
}

static void budget_arithmetic_rejects_over_limit_inputs(void **state)
{
	(void)state;
	assert_int_equal(mp4_record_check_admission(0, SIZE_MAX, 0, 1),
			 MP4_RECORD_ADMISSION_QUEUE_BYTES_LIMIT);
	assert_int_equal(mp4_record_check_admission(0, 0, SIZE_MAX, 1),
			 MP4_RECORD_ADMISSION_RETAINED_BYTES_LIMIT);
	assert_false(mp4_record_fragment_can_accept(SIZE_MAX, 1));
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(worker_queue_and_muxer_budget_are_independent),
		cmocka_unit_test(worker_queue_byte_limit_is_enforced),
		cmocka_unit_test(worker_queue_packet_count_limit_is_enforced),
		cmocka_unit_test(total_retained_budget_includes_all_stages),
		cmocka_unit_test(fragment_budget_accepts_gop_headroom),
		cmocka_unit_test(budget_arithmetic_rejects_over_limit_inputs),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
