#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <cmocka.h>

#include <util/array-serializer.h>
#include <util/buffered-file-serializer.h>
#include <util/platform.h>

#include <stdlib.h>
#include <string.h>

static void serialize_test(void **state)
{
	UNUSED_PARAMETER(state);
	struct array_output_data output;
	struct serializer s;

	array_output_serializer_init(&s, &output);

	s_w8(&s, 0x01);
	s_w8(&s, 0xff);
	s_w8(&s, 0xe1);

	assert_int_equal(output.bytes.num, 3);
	uint8_t expected[3] = {0x01, 0xff, 0xe1};
	assert_memory_equal(output.bytes.array, expected, 3);

	assert_true(serializer_get_pos(&s) == 3);

	array_output_serializer_free(&output);
}

static void serializer_seek_test(void **state)
{
	UNUSED_PARAMETER(state);
	struct array_output_data output;
	struct serializer s;

	array_output_serializer_init(&s, &output);
	s_w8(&s, 0x01);
	s_w8(&s, 0xff);
	s_w8(&s, 0xe1);

	/* SEEK_END uses the signed file-style offset from the current end. */
	assert_int_equal(serializer_seek(&s, -1, SERIALIZE_SEEK_END), 2);
	assert_int_equal(serializer_seek(&s, 1, SERIALIZE_SEEK_CURRENT), 3);
	assert_int_equal(serializer_seek(&s, 1, SERIALIZE_SEEK_END), -1);
	assert_int_equal(serializer_seek(&s, -4, SERIALIZE_SEEK_END), -1);
	assert_int_equal(serializer_seek(&s, INT64_MIN, SERIALIZE_SEEK_END), -1);
	assert_int_equal(serializer_seek(&s, -1, SERIALIZE_SEEK_CURRENT), 2);
	assert_int_equal(serializer_seek(&s, -1, SERIALIZE_SEEK_START), -1);
	assert_int_equal(serializer_seek(&s, INT64_MAX, SERIALIZE_SEEK_CURRENT), -1);
	assert_int_equal(serializer_seek(&s, 0, SERIALIZE_SEEK_CURRENT), 2);

	array_output_serializer_free(&output);
}


static void buffered_file_serializer_stats_test(void **state)
{
	UNUSED_PARAMETER(state);

	const char *path = "test_buffered_file_serializer_stats.tmp";
	const size_t buffer_size = 4 * 1024 * 1024;
	const size_t data_size = 3 * 1024 * 1024;
	uint8_t *data = malloc(data_size);
	struct serializer s = {0};
	struct buffered_file_serializer_stats stats = {0};

	assert_non_null(data);
	memset(data, 0x5a, data_size);
	os_unlink(path);

	assert_true(buffered_file_serializer_init_profile(&s, path, buffer_size, 1024 * 1024,
						  BUFFERED_FILE_STORAGE_BALANCED));
	assert_true(buffered_file_serializer_get_stats(&s, &stats));
	assert_int_equal(stats.buffer_capacity_bytes, buffer_size);
	assert_int_equal(stats.allocated_bytes, 0);
	assert_int_equal(stats.bytes_written, 0);
	assert_false(stats.output_error);

	assert_int_equal(s_write(&s, data, data_size), data_size);

	/* The writer is asynchronous; wait for all three full blocks to complete. */
	for (size_t i = 0; i < 5000; i++) {
		assert_true(buffered_file_serializer_get_stats(&s, &stats));
		if (stats.bytes_written == data_size)
			break;
		os_sleep_ms(1);
	}

	assert_int_equal(stats.bytes_written, data_size);
	assert_int_equal(stats.queued_bytes, 0);
	assert_int_equal(stats.in_flight_bytes, 0);
	assert_int_equal(stats.write_count, 3);
	assert_true(stats.peak_pending_bytes > 0);
	assert_false(stats.output_error);
	assert_true(buffered_file_serializer_finish(&s));
	assert_null(s.data);

	free(data);
	os_unlink(path);
}

static void buffered_file_serializer_flush_test(void **state)
{
	UNUSED_PARAMETER(state);

	const char *path = "test_buffered_file_serializer_flush.tmp";
	const uint8_t expected[] = {0x4d, 0x50, 0x34, 0x00, 0x6d, 0x6f, 0x6f, 0x76,
				    0x6d, 0x64, 0x61, 0x74, 0x01, 0x02, 0x03, 0x04};
	uint8_t actual[sizeof(expected)] = {0};
	struct serializer s = {0};
	struct buffered_file_serializer_stats stats = {0};

	os_unlink(path);
	assert_true(buffered_file_serializer_init_profile(&s, path, 1024 * 1024, 1024 * 1024,
						  BUFFERED_FILE_STORAGE_HDD));
	assert_int_equal(s_write(&s, expected, sizeof(expected)), sizeof(expected));

	/* HDD batching retains this small partial block until an explicit flush. */
	assert_true(buffered_file_serializer_flush(&s));
	assert_true(buffered_file_serializer_get_stats(&s, &stats));
	assert_int_equal(stats.bytes_written, sizeof(expected));
	assert_int_equal(stats.queued_bytes, 0);
	assert_int_equal(stats.in_flight_bytes, 0);
	assert_int_equal(stats.flush_count, 1);
	assert_false(stats.output_error);

	assert_true(buffered_file_serializer_finish(&s));

	/* Read after close to avoid platform-specific sharing-mode assumptions. */
	FILE *file = os_fopen(path, "rb");
	assert_non_null(file);
	assert_int_equal(fread(actual, 1, sizeof(actual), file), sizeof(actual));
	assert_memory_equal(actual, expected, sizeof(expected));
	fclose(file);
	os_unlink(path);
}

static void buffered_file_serializer_flush_error_test(void **state)
{
	UNUSED_PARAMETER(state);

	const char *path = "test_buffered_file_serializer_flush_error.tmp";
	const uint8_t payload[] = {0x4d, 0x50, 0x34, 0x00, 0x65, 0x72, 0x72};
	struct serializer s = {0};
	struct buffered_file_serializer_stats stats = {0};

	os_unlink(path);
	assert_true(buffered_file_serializer_init_profile(&s, path, 1024 * 1024, 1024 * 1024,
						  BUFFERED_FILE_STORAGE_HDD));
	assert_int_equal(s_write(&s, payload, sizeof(payload)), sizeof(payload));

	/* An invalid seek is a deterministic serializer error, independent of disk state. */
	assert_int_equal(serializer_seek(&s, -1, SERIALIZE_SEEK_START), -1);
	assert_false(buffered_file_serializer_flush(&s));
	assert_true(buffered_file_serializer_get_stats(&s, &stats));
	assert_true(stats.output_error);
	assert_false(buffered_file_serializer_finish(&s));
	assert_null(s.data);
	os_unlink(path);
}

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(serialize_test),
		cmocka_unit_test(serializer_seek_test),
		cmocka_unit_test(buffered_file_serializer_stats_test),
		cmocka_unit_test(buffered_file_serializer_flush_test),
		cmocka_unit_test(buffered_file_serializer_flush_error_test),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
