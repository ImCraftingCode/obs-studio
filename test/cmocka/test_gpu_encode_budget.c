#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>

#include "obs-video-gpu-encode-budget.h"

#define MiB (1024ULL * 1024ULL)

static void invalid_dxgi_query_uses_configured_cap(void **state)
{
	(void)state;
	assert_int_equal(gpu_encode_select_memory_budget(256 * MiB, 0, 0, 64 * MiB, false), 256 * MiB);
}

static void budget_is_capped_by_available_headroom(void **state)
{
	(void)state;
	assert_int_equal(gpu_encode_select_memory_budget(256 * MiB, 2048 * MiB, 1024 * MiB, 64 * MiB, true),
			 256 * MiB);
	assert_int_equal(gpu_encode_select_memory_budget(256 * MiB, 512 * MiB, 400 * MiB, 32 * MiB, true),
			 80 * MiB);
}

static void adapter_reserve_is_not_consumed(void **state)
{
	(void)state;
	assert_int_equal(gpu_encode_select_memory_budget(256 * MiB, 512 * MiB, 448 * MiB, 64 * MiB, true), 0);
	assert_int_equal(gpu_encode_select_memory_budget(256 * MiB, 512 * MiB, 512 * MiB, 64 * MiB, true), 0);
}

static void configured_hard_cap_is_never_exceeded(void **state)
{
	(void)state;
	assert_int_equal(gpu_encode_select_memory_budget(256 * MiB, 4096 * MiB, 1024 * MiB, 64 * MiB, true),
			 256 * MiB);
}

static void usage_over_budget_is_safely_clamped(void **state)
{
	(void)state;
	assert_int_equal(gpu_encode_select_memory_budget(256 * MiB, 1024 * MiB, 1200 * MiB, 64 * MiB, true), 0);
}


static void dynamic_pool_budget_adjusts_for_current_usage(void **state)
{
	(void)state;
	/* The pool's existing allocation is part of DXGI CurrentUsage. */
	assert_int_equal(gpu_encode_select_total_pool_budget(1024 * MiB, 256 * MiB, 2048 * MiB,
							     1792 * MiB, 64 * MiB, true),
			 448 * MiB);
	assert_int_equal(gpu_encode_select_total_pool_budget(1024 * MiB, 256 * MiB, 1024 * MiB,
							     960 * MiB, 64 * MiB, true),
			 256 * MiB);
	/* When DXGI usage exceeds the new budget, schedule release of the overage plus reserve. */
	assert_int_equal(gpu_encode_select_total_pool_budget(1024 * MiB, 512 * MiB, 1024 * MiB,
							     1100 * MiB, 64 * MiB, true),
			 372 * MiB);
	assert_int_equal(gpu_encode_select_total_pool_budget(1024 * MiB, 256 * MiB, 0, 0, 64 * MiB, false),
			 1024 * MiB);
}

static void lane_growth_start_rotates_by_source_sequence(void **state)
{
	(void)state;
	assert_int_equal(gpu_encode_round_robin_start(4, 0), 0);
	assert_int_equal(gpu_encode_round_robin_start(4, 1), 1);
	assert_int_equal(gpu_encode_round_robin_start(4, 2), 2);
	assert_int_equal(gpu_encode_round_robin_start(4, 3), 3);
	assert_int_equal(gpu_encode_round_robin_start(4, 4), 0);
	assert_int_equal(gpu_encode_round_robin_start(3, 5), 2);
	assert_int_equal(gpu_encode_round_robin_start(0, 5), 0);
}

static void keyed_mutex_timeout_has_bounded_recovery_window(void **state)
{
	(void)state;
	const uint64_t start_ns = 1000;
	assert_false(gpu_encode_keyed_mutex_recovery_expired(
		start_ns, start_ns + GPU_ENCODE_KEYED_MUTEX_RECOVERY_TIMEOUT_NS - 1));
	assert_true(gpu_encode_keyed_mutex_recovery_expired(
		start_ns, start_ns + GPU_ENCODE_KEYED_MUTEX_RECOVERY_TIMEOUT_NS));
	assert_false(gpu_encode_keyed_mutex_recovery_expired(0, start_ns + GPU_ENCODE_KEYED_MUTEX_RECOVERY_TIMEOUT_NS));
	assert_false(gpu_encode_keyed_mutex_recovery_expired(start_ns + 1, start_ns));
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(invalid_dxgi_query_uses_configured_cap),
		cmocka_unit_test(budget_is_capped_by_available_headroom),
		cmocka_unit_test(adapter_reserve_is_not_consumed),
		cmocka_unit_test(configured_hard_cap_is_never_exceeded),
		cmocka_unit_test(usage_over_budget_is_safely_clamped),
		cmocka_unit_test(dynamic_pool_budget_adjusts_for_current_usage),
		cmocka_unit_test(lane_growth_start_rotates_by_source_sequence),
		cmocka_unit_test(keyed_mutex_timeout_has_bounded_recovery_window),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
