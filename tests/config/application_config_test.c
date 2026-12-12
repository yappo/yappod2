#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cmocka.h>

#include "config/yappo_application_config.h"
#include "config/yappo_config_v2.h"

static char *write_config(const char *source) {
  char path[] = "/tmp/yappod-application-config-XXXXXX";
  int fd = mkstemp(path);
  FILE *file;
  char *result;
  assert_true(fd >= 0);
  file = fdopen(fd, "w"); assert_non_null(file);
  assert_true(fputs(source, file) >= 0); assert_int_equal(fclose(file), 0);
  result = strdup(path); assert_non_null(result);
  return result;
}

static const char valid[] =
  "format_version=2\n"
  "[index]\ndirectory='./data/../index'\n"
  "[tokenizer]\nid='unicode_nfkc_casefold_v2'\n"
  "[chunking]\nmax_chars=1200\noverlap_chars=200\n"
  "[vector]\nenabled=false\n"
  "[metadata]\nfilterable_fields=['language','source']\n"
  "[daemon]\nrun_directory='./run'\ncore_host='127.0.0.1'\ncore_port=18401\n"
  "front_host='127.0.0.1'\nfront_port=18400\nmax_inflight=8\n"
  "front_io_threads=4\ncore_io_threads=5\ncore_search_threads=6\n"
  "core_writer_queue_capacity=7\ncore_writer_queue_bytes=268435456\n"
  "max_inflight_bytes=8192\nrequest_timeout_ms=2500\n"
  "ingest_max_body_bytes=33554432\ningest_timeout_ms=120000\n"
  "auto_compact_enabled=false\nauto_compact_check_interval_ms=5000\n"
  "auto_compact_small_segment_bytes=1048576\n"
  "auto_compact_min_small_segments=3\n"
  "[web]\nhost='127.0.0.1'\n"
  "[llm]\nauthorization_token_env='LLM_API_KEY'\n";

static void test_loads_shared_config_and_resolves_paths(void **state) {
  char *path = write_config(valid);
  char error[256] = {0};
  YAP_APPLICATION_CONFIG config;
  (void)state;
  assert_int_equal(YAP_application_config_load(path, &config, error, sizeof(error)), YAP_V2_OK);
  assert_int_equal(config.index_directory[0], '/');
  assert_non_null(strstr(config.index_directory, "/index"));
  assert_null(strstr(config.index_directory, "/../"));
  assert_non_null(strstr(config.run_directory, "/run"));
  assert_int_equal(config.front_io_threads, 4U);
  assert_int_equal(config.core_io_threads, 5U);
  assert_int_equal(config.core_search_threads, 6U);
  assert_int_equal(config.core_writer_queue_capacity, 7U);
  assert_int_equal(config.core_writer_queue_bytes, 268435456U);
  assert_int_equal(config.runtime_policy.max_inflight, 8U);
  assert_int_equal(config.runtime_policy.request_timeout_ms, 2500U);
  assert_int_equal(config.runtime_policy.ingest_max_body_bytes, 33554432U);
  assert_int_equal(config.runtime_policy.ingest_timeout_ms, 120000U);
  assert_false(config.compaction_policy.enabled);
  assert_int_equal(config.compaction_policy.check_interval_ms, 5000U);
  assert_int_equal(config.compaction_policy.small_segment_bytes, 1048576U);
  assert_int_equal(config.compaction_policy.min_small_segments, 3U);
  assert_int_equal(unlink(path), 0); free(path);
}

static int load_console_config(const char *options, YAP_APPLICATION_CONFIG *config) {
  static const char prefix[] =
    "format_version=2\n[index]\ndirectory='./index'\n"
    "[tokenizer]\n[chunking]\n[vector]\nenabled=false\n[daemon]\n"
    "run_directory='./run'\ncore_host='127.0.0.1'\ncore_port=18401\n"
    "front_host='127.0.0.1'\nfront_port=18400\n";
  char source[4096], error[256] = {0};
  char *path;
  int status = snprintf(source, sizeof(source), "%s%s", prefix, options);
  assert_true(status > 0 && (size_t)status < sizeof(source));
  path = write_config(source);
  status = YAP_application_config_load(path, config, error, sizeof(error));
  unlink(path);
  free(path);
  if (status != YAP_V2_OK) assert_true(error[0] != '\0');
  return status;
}

static void test_console_is_opt_in_and_independent_of_index(void **state) {
  static const char *const options[] = {
    "", "console_enabled=false\n", "console_enabled=true\n",
    "console_enabled=true\nconsole_peers=[{name='west',host='::1',port=18402}]\n"
  };
  unsigned char baseline[32], fingerprint[32];
  YAP_APPLICATION_CONFIG config;
  size_t i;
  (void)state;
  for (i = 0U; i < sizeof(options) / sizeof(options[0]); i++) {
    assert_int_equal(load_console_config(options[i], &config), YAP_V2_OK);
    assert_int_equal(config.console_enabled, i >= 2U);
    assert_int_equal(YAP_V2_config_fingerprint(&config.index_config, fingerprint), YAP_V2_OK);
    if (i == 0U) memcpy(baseline, fingerprint, sizeof(baseline));
    else assert_memory_equal(baseline, fingerprint, sizeof(baseline));
  }
  assert_int_equal(config.console_peer_count, 1U);
  assert_string_equal(config.console_peers[0].name, "west");
  assert_string_equal(config.console_peers[0].host, "::1");
  assert_int_equal(config.console_peers[0].port, 18402U);
  assert_int_equal(load_console_config("console_enabled='true'\n", &config), YAP_V2_INVALID_FORMAT);
  assert_int_equal(load_console_config("console_peers=[]\n", &config), YAP_V2_OK);
  assert_false(config.console_enabled);
}

static void test_console_rejects_ambiguous_peers(void **state) {
  static const char *const invalid[] = {
    "true", "['east']", "[{name='east',host='peer'}]",
    "[{name='east',host='peer',port=80,extra=1}]",
    "[{name='east',host='peer/path',port=80}]",
    "[{name='east',host='peer',port=65536}]",
    "[{name='local',host='127.0.0.1',port=18400}]",
    "[{name='east',host='peer',port=80},{name='east',host='peer',port=81}]",
    "[{name='east',host='peer',port=80},{name='west',host='PEER',port=80}]"
  };
  YAP_APPLICATION_CONFIG config;
  char options[2048];
  size_t i, used;
  (void)state;
  for (i = 0U; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
    (void)snprintf(options, sizeof(options), "console_peers=%s\n", invalid[i]);
    assert_int_not_equal(load_console_config(options, &config), YAP_V2_OK);
  }
  used = (size_t)snprintf(options, sizeof(options), "console_peers=[");
  for (i = 0U; i <= YAP_APPLICATION_MAX_CONSOLE_PEERS; i++) {
    int n = snprintf(options + used, sizeof(options) - used,
                     "{name='peer%zu',host='peer',port=%zu},", i, 18400U + i);
    assert_true(n > 0 && (size_t)n < sizeof(options) - used);
    used += (size_t)n;
  }
  assert_true(used + 2U < sizeof(options));
  memcpy(options + used, "]\n", 3U);
  assert_int_equal(load_console_config(options, &config), YAP_V2_OUT_OF_RANGE);
}

static void test_rejects_missing_required_table_and_unknown_key(void **state) {
  char *missing = write_config("format_version=2\n[index]\ndirectory='./x'\n");
  char *unknown = write_config(
    "format_version=2\n[index]\ndirectory='./x'\nsurprise=true\n"
    "[tokenizer]\n[chunking]\n[vector]\nenabled=false\n[daemon]\n"
    "run_directory='./run'\ncore_host='127.0.0.1'\ncore_port=1\n"
    "front_host='127.0.0.1'\nfront_port=2\n");
  YAP_APPLICATION_CONFIG config; char error[256] = {0};
  (void)state;
  assert_int_equal(YAP_application_config_load(missing, &config, error, sizeof(error)),
                   YAP_V2_INVALID_FORMAT);
  assert_int_equal(YAP_application_config_load(unknown, &config, error, sizeof(error)),
                   YAP_V2_INVALID_FORMAT);
  assert_non_null(strstr(error, "unknown"));
  unlink(missing); unlink(unknown); free(missing); free(unknown);
}

static void test_daemon_fields_do_not_change_index_fingerprint(void **state) {
  char *first = write_config(valid);
  char changed[4096];
  char *second;
  YAP_APPLICATION_CONFIG a, b;
  unsigned char left[32], right[32];
  (void)state;
  assert_true(snprintf(changed, sizeof(changed), "%s", valid) > 0);
  {
    char *port = strstr(changed, "core_port=18401");
    assert_non_null(port); memcpy(port, "core_port=18402", strlen("core_port=18402"));
  }
  second = write_config(changed);
  assert_int_equal(YAP_application_config_load(first, &a, NULL, 0U), YAP_V2_OK);
  assert_int_equal(YAP_application_config_load(second, &b, NULL, 0U), YAP_V2_OK);
  assert_int_equal(YAP_V2_config_fingerprint(&a.index_config, left), YAP_V2_OK);
  assert_int_equal(YAP_V2_config_fingerprint(&b.index_config, right), YAP_V2_OK);
  assert_memory_equal(left, right, sizeof(left));
  unlink(first); unlink(second); free(first); free(second);
}

static void test_rejects_invalid_ranges_and_removed_schema_version(void **state) {
  char source[4096];
  char *invalid;
  YAP_APPLICATION_CONFIG config;
  (void)state;
  assert_true(snprintf(source, sizeof(source), "%s", valid) > 0);
  {
    char *port = strstr(source, "core_port=18401");
    assert_non_null(port); memcpy(port, "core_port=70000", strlen("core_port=70000"));
  }
  invalid = write_config(source);
  assert_int_equal(YAP_application_config_load(invalid, &config, NULL, 0U), YAP_V2_OUT_OF_RANGE);
  unlink(invalid); free(invalid);
  invalid = write_config(
    "schema_version=1\nformat_version=2\nindex.directory='./x'\n"
    "[tokenizer]\n[chunking]\n[vector]\nenabled=false\n[daemon]\n"
    "run_directory='./run'\ncore_host='127.0.0.1'\ncore_port=1\n"
    "front_host='127.0.0.1'\nfront_port=2\n");
  assert_int_equal(YAP_application_config_load(invalid, &config, NULL, 0U),
                   YAP_V2_INVALID_FORMAT);
  unlink(invalid); free(invalid);
}

static void test_execution_threads_defaults_and_ranges(void **state) {
  char source[4096];
  char *path;
  YAP_APPLICATION_CONFIG config;
  (void)state;
  YAP_application_config_init(&config);
  assert_int_equal(config.front_io_threads, YAP_APPLICATION_DEFAULT_IO_THREADS);
  assert_int_equal(config.core_io_threads, YAP_APPLICATION_DEFAULT_IO_THREADS);
  assert_int_equal(config.core_search_threads, YAP_APPLICATION_DEFAULT_SEARCH_THREADS);
  assert_int_equal(config.core_writer_queue_capacity, 1U);
  assert_int_equal(config.core_writer_queue_bytes,
                   YAP_APPLICATION_DEFAULT_WRITER_QUEUE_BYTES);

  assert_true(snprintf(source, sizeof(source), "%s", valid) > 0);
  {
    char *value = strstr(source, "core_search_threads=6");
    assert_non_null(value);
    value[strlen("core_search_threads=")] = '0';
  }
  path = write_config(source);
  assert_int_equal(YAP_application_config_load(path, &config, NULL, 0U), YAP_V2_OUT_OF_RANGE);
  unlink(path); free(path);

  assert_true(snprintf(source, sizeof(source), "%s", valid) > 0);
  {
    char *value = strstr(source, "core_search_threads=6");
    const char *replacement = "core_search_threads=1025";
    size_t old_bytes = strlen("core_search_threads=6");
    size_t new_bytes = strlen(replacement);
    assert_non_null(value);
    memmove(value + new_bytes, value + old_bytes, strlen(value + old_bytes) + 1U);
    memcpy(value, replacement, new_bytes);
  }
  path = write_config(source);
  assert_int_equal(YAP_application_config_load(path, &config, NULL, 0U), YAP_V2_OUT_OF_RANGE);
  unlink(path); free(path);

  path = write_config(
    "format_version=2\n[index]\ndirectory='./x'\n[tokenizer]\n[chunking]\n"
    "[vector]\nenabled=false\n[daemon]\nrun_directory='./run'\n"
    "core_host='127.0.0.1'\ncore_port=1\nfront_host='127.0.0.1'\nfront_port=2\n"
    "worker_threads=16\n");
  assert_int_equal(YAP_application_config_load(path, &config, NULL, 0U),
                   YAP_V2_INVALID_FORMAT);
  unlink(path); free(path);
}

static void test_automatic_compaction_defaults_and_ranges(void **state) {
  char source[4096];
  char *path;
  YAP_APPLICATION_CONFIG config;
  (void)state;
  YAP_application_config_init(&config);
  assert_true(config.compaction_policy.enabled);
  assert_int_equal(config.compaction_policy.check_interval_ms, 30000U);
  assert_int_equal(config.compaction_policy.small_segment_bytes, 67108864U);
  assert_int_equal(config.compaction_policy.min_small_segments, 4U);

  assert_true(snprintf(source, sizeof(source), "%s", valid) > 0);
  {
    char *value = strstr(source, "auto_compact_min_small_segments=3");
    assert_non_null(value);
    value[strlen("auto_compact_min_small_segments=")] = '1';
  }
  path = write_config(source);
  assert_int_equal(YAP_application_config_load(path, &config, NULL, 0U),
                   YAP_V2_OUT_OF_RANGE);
  unlink(path); free(path);

  assert_true(snprintf(source, sizeof(source), "%s", valid) > 0);
  {
    char *value = strstr(source, "auto_compact_enabled=false");
    assert_non_null(value);
    memcpy(value, "auto_compact_enabled=3    ",
           strlen("auto_compact_enabled=false"));
  }
  path = write_config(source);
  assert_int_equal(YAP_application_config_load(path, &config, NULL, 0U),
                   YAP_V2_INVALID_FORMAT);
  unlink(path); free(path);
}

int main(void) {
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_loads_shared_config_and_resolves_paths),
    cmocka_unit_test(test_console_is_opt_in_and_independent_of_index),
    cmocka_unit_test(test_console_rejects_ambiguous_peers),
    cmocka_unit_test(test_rejects_missing_required_table_and_unknown_key),
    cmocka_unit_test(test_daemon_fields_do_not_change_index_fingerprint),
    cmocka_unit_test(test_rejects_invalid_ranges_and_removed_schema_version),
    cmocka_unit_test(test_execution_threads_defaults_and_ranges),
    cmocka_unit_test(test_automatic_compaction_defaults_and_ranges),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
