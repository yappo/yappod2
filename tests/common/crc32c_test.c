#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <cmocka.h>

#include "common/yappo_crc32c.h"

static void test_crc32c_known_bytes_and_split_points(void **state) {
  static const unsigned char input[] = "123456789";
  const size_t length = sizeof(input) - 1U;
  const uint32_t expected = UINT32_C(0xe3069283);
  size_t split;
  (void)state;
  assert_int_equal(YAP_crc32c(NULL, 0U), 0U);
  assert_int_equal(YAP_crc32c(input, length), expected);
  for (split = 0U; split <= length; split++) {
    uint32_t partial = YAP_crc32c(input, split);
    assert_int_equal(YAP_crc32c_extend(partial, input + split, length - split), expected);
  }
}

int main(void) {
  const struct CMUnitTest tests[] = {cmocka_unit_test(test_crc32c_known_bytes_and_split_points)};
  return cmocka_run_group_tests(tests, NULL, NULL);
}
