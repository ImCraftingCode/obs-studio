#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <cmocka.h>

#include <util/array-serializer.h>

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

int main()
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(serialize_test),
		cmocka_unit_test(serializer_seek_test),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
