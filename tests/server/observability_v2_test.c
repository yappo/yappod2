#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "test_env.h"
#include "test_fs.h"
#include "config/yappo_config_v2.h"
#include "storage/yappo_manifest_v2.h"
#include "server/yappo_observability_v2.h"

static void write_text(const char *path, const char *text) {
  FILE *file = fopen(path, "wb"); assert_non_null(file);
  assert_true(fputs(text, file) >= 0); assert_int_equal(fclose(file), 0);
}

static void make_empty_index(ytest_env_t *env) {
  char path[PATH_MAX]; YAP_V2_CONFIG config; YAP_V2_MANIFEST manifest;
  assert_int_equal(ytest_path_join(path, sizeof(path), env->tmp_root, "config.toml"), 0);
  write_text(path,
    "format_version=2\n[tokenizer]\nid=\"unicode_nfkc_cf_v1\"\n"
    "[chunking]\nmax_chars=100\noverlap_chars=0\n"
    "[vector]\nenabled=true\nmodel_id=\"embed-v1\"\ndimensions=2\nmetric=\"cosine\"\n"
    "[metadata]\nfilterable_fields=[]\n");
  assert_int_equal(YAP_V2_config_load(path, &config, NULL, 0U), YAP_V2_OK);
  YAP_V2_manifest_init(&manifest); manifest.generation = 7U;
  assert_int_equal(YAP_V2_config_fingerprint(&config, manifest.config_fingerprint), YAP_V2_OK);
  assert_int_equal(ytest_path_join(path, sizeof(path), env->tmp_root, "manifest.yap2"), 0);
  assert_int_equal(YAP_V2_manifest_save_atomic(path, &manifest), YAP_V2_OK);
  YAP_V2_manifest_free(&manifest);
}

static void test_probe_json_and_compaction_status(void **state) {
  ytest_env_t env; YAP_V2_OPERATIONAL_STATE operational, merged; char *json = NULL; size_t json_bytes = 0U;
  char path[PATH_MAX], error[256] = {0}; (void)state;
  assert_int_equal(ytest_env_init(&env), 0); make_empty_index(&env);
  assert_int_equal(YAP_V2_operational_probe_index(env.tmp_root, &operational, error, sizeof(error)), YAP_V2_OK);
  assert_true(operational.ready); assert_int_equal(operational.generation, 7U);
  assert_true(operational.embedding_configured); assert_string_equal(operational.embedding_model_id, "embed-v1");
  assert_int_equal(operational.compaction_state, YAP_V2_COMPACTION_IDLE);
  assert_int_equal(YAP_V2_compaction_status_write(env.tmp_root, YAP_V2_COMPACTION_RUNNING, 7U), YAP_V2_OK);
  assert_int_equal(YAP_V2_operational_probe_index(env.tmp_root, &operational, error, sizeof(error)), YAP_V2_OK);
  assert_int_equal(operational.compaction_state, YAP_V2_COMPACTION_RUNNING);
  assert_int_equal(YAP_V2_compaction_status_write(env.tmp_root, YAP_V2_COMPACTION_SUCCEEDED, 8U), YAP_V2_OK);
  assert_int_equal(YAP_V2_operational_probe_index(env.tmp_root, &operational, error, sizeof(error)), YAP_V2_OK);
  assert_int_equal(operational.compaction_state, YAP_V2_COMPACTION_SUCCEEDED);
  assert_int_equal(operational.compaction_generation, 8U);
  operational.ingest_microbatches = 3U;
  operational.ingest_generations_saved = 2U;
  operational.maintenance_foreground_deferrals = 4U;
  assert_int_equal(YAP_V2_operational_state_json(&operational, "test-service", &json, &json_bytes), YAP_V2_OK);
  assert_non_null(strstr(json, "\"generation\":7")); assert_non_null(strstr(json, "\"precomputed_ready\""));
  assert_non_null(strstr(json, "\"succeeded\""));
  assert_non_null(strstr(json, "\"segment_health\""));
  assert_non_null(strstr(json, "\"ann\""));
  assert_non_null(strstr(json, "\"update_pipeline\""));
  assert_non_null(strstr(json, "\"base_search_calls\":0"));
  assert_non_null(strstr(json, "\"small_segment_threshold_bytes\":67108864"));
  YAP_V2_operational_state_init(&merged);
  merged.generation = 9U;
  merged.ready = 1;
  assert_int_equal(YAP_V2_operational_state_merge_core_json(
                     &merged, (const unsigned char *)json, json_bytes),
                   YAP_V2_OK);
  assert_int_equal(merged.generation, 9U);
  assert_int_equal(merged.search_generation, 7U);
  assert_int_equal(merged.ingest_microbatches, 3U);
  assert_int_equal(merged.ingest_generations_saved, 2U);
  assert_int_equal(merged.maintenance_foreground_deferrals, 4U);
  assert_int_equal(strlen(json), json_bytes); free(json);
  assert_int_equal(ytest_path_join(path, sizeof(path), env.tmp_root, "compaction.state"), 0);
  write_text(path, "invalid\n");
  assert_int_equal(YAP_V2_operational_probe_index(env.tmp_root, &operational, error, sizeof(error)), YAP_V2_OK);
  assert_int_equal(operational.compaction_state, YAP_V2_COMPACTION_UNKNOWN);
  ytest_env_destroy(&env);
}

static void test_console_distinguishes_load_from_completed_requests(void **state) {
  YAP_V2_OPERATIONAL_STATE operational;
  YAP_V2_RUNTIME_POLICY policy;
  YAP_V2_RUNTIME_LIMITER query = {0}, ingest = {0};
  const YAP_V2_CONSOLE_SOURCE source = {"127.0.0.1", 18401, 1U, 0U, &query, &ingest};
  YAP_V2_METRICS metrics;
  char *json = NULL;
  size_t json_bytes = 0U;
  (void)state;
  YAP_V2_operational_state_init(&operational);
  operational.generation = 9U;
  operational.search_generation = 7U;
  operational.core_ready = 1;
  operational.core_http_status = 200;
  operational.ready = 1;
  YAP_V2_runtime_policy_init(&policy);
  policy.max_inflight = 4U;
  policy.max_inflight_bytes = 8192U;
  assert_int_equal(YAP_V2_runtime_limiter_init(&query, &policy), YAP_V2_OK);
  policy.max_inflight = 2U;
  policy.max_inflight_bytes = 65536U;
  assert_int_equal(YAP_V2_runtime_limiter_init(&ingest, &policy), YAP_V2_OK);
  assert_int_equal(YAP_V2_runtime_limiter_acquire(&query, 32U), YAP_V2_OK);
  assert_int_equal(YAP_V2_runtime_limiter_acquire(&ingest, 4096U), YAP_V2_OK);
  assert_int_equal(YAP_V2_metrics_init(&metrics), YAP_V2_OK);
  YAP_V2_metrics_record(&metrics, YAP_V2_OBSERVE_SEARCH, 200, 1700U);
  YAP_V2_metrics_record(&metrics, YAP_V2_OBSERVE_SEARCH, 400, 300U);
  YAP_V2_metrics_record(&metrics, YAP_V2_OBSERVE_SEARCH, 503, 1000U);
  assert_int_equal(YAP_V2_console_state_json(&operational, &metrics, &source, &json, &json_bytes),
                   YAP_V2_OK);
  assert_non_null(strstr(json, "\"generation\":9"));
  assert_non_null(strstr(json, "\"search_generation\":7"));
  assert_non_null(strstr(json, "\"component_bytes\":{}"));
  assert_non_null(strstr(json, "\"search\":{\"2xx\":1,\"4xx\":1,\"5xx\":1,\"elapsed_us\":3000}"));
  assert_non_null(strstr(json,
    "\"query\":{\"requests\":1,\"bytes\":32,\"request_limit\":4,\"byte_limit\":8192}"));
  assert_non_null(strstr(json,
    "\"ingest\":{\"requests\":1,\"bytes\":4096,\"request_limit\":2,\"byte_limit\":65536}"));
  free(json);
  YAP_V2_metrics_close(&metrics);
  YAP_V2_runtime_limiter_release(&ingest, 4096U);
  YAP_V2_runtime_limiter_release(&query, 32U);
  YAP_V2_runtime_limiter_close(&ingest);
  YAP_V2_runtime_limiter_close(&query);
}

typedef struct { YAP_V2_METRICS *metrics; size_t count; } record_context;
static void *record_requests(void *argument) {
  record_context *context = argument; size_t i;
  for (i = 0U; i < context->count; i++)
    YAP_V2_metrics_record(context->metrics, YAP_V2_OBSERVE_SEARCH, 200, 6000U);
  return NULL;
}

static void test_metrics_are_thread_safe_and_bounded(void **state) {
  YAP_V2_METRICS metrics; YAP_V2_OPERATIONAL_STATE operational; pthread_t threads[4];
  record_context context; char *output = NULL; size_t output_bytes = 0U, i; (void)state;
  assert_int_equal(YAP_V2_metrics_init(&metrics), YAP_V2_OK);
  context.metrics = &metrics; context.count = 250U;
  for (i = 0U; i < 4U; i++) assert_int_equal(pthread_create(&threads[i], NULL, record_requests, &context), 0);
  for (i = 0U; i < 4U; i++) assert_int_equal(pthread_join(threads[i], NULL), 0);
  YAP_V2_metrics_record(&metrics, YAP_V2_OBSERVE_SEARCH, 503, 2000000U);
  YAP_V2_metrics_record(&metrics, YAP_V2_OBSERVE_INGEST, 400, 100U);
  YAP_V2_operational_state_init(&operational); operational.ready = 1; operational.generation = 9U;
  operational.segment_count = 3U;
  operational.document_records = 40U;
  operational.passage_records = 80U;
  operational.tombstone_records = 2U;
  operational.component_file_bytes = 123456U;
  operational.smallest_segment_bytes = 1024U;
  operational.largest_segment_bytes = 120000U;
  operational.small_segment_run = 2U;
  operational.small_segment_threshold_bytes = 67108864U;
  operational.auto_compaction_trigger_segments = 4U;
  operational.auto_compaction_enabled = 1;
  operational.auto_compaction_needed = 0;
  operational.embedding_configured = 1; operational.compaction_state = YAP_V2_COMPACTION_RUNNING;
  operational.ann_base_generation = 8U;
  operational.ann_base_vectors = 75U;
  operational.ann_delta_segments = 2U;
  operational.ann_missing_base_segments = 1U;
  operational.ann_base_search_calls = 100U;
  operational.ann_delta_search_calls = 20U;
  operational.ann_retry_search_calls = 3U;
  operational.ann_candidates_examined = 400U;
  operational.ann_candidates_rejected = 25U;
  operational.ann_rebuilds = 4U;
  operational.ann_rebuild_failures = 1U;
  operational.ingest_microbatches = 5U;
  operational.ingest_requests = 12U;
  operational.ingest_operations = 30U;
  operational.ingest_published_generations = 7U;
  operational.ingest_generations_saved = 5U;
  operational.ingest_max_batch_requests = 4U;
  operational.ingest_max_batch_operations = 9U;
  operational.update_wal_recoveries = 2U;
  operational.maintenance_foreground_deferrals = 11U;
  assert_int_equal(YAP_V2_metrics_render(&metrics, &operational, 2U, 100U, 4U, 4096U,
                                         &output, &output_bytes), YAP_V2_OK);
  assert_non_null(strstr(output, "yappod_v2_requests_total{operation=\"search\",status_class=\"2xx\"} 1000"));
  assert_non_null(strstr(output, "yappod_v2_requests_total{operation=\"search\",status_class=\"5xx\"} 1"));
  assert_non_null(strstr(output, "yappod_v2_requests_total{operation=\"ingest\",status_class=\"4xx\"} 1"));
  assert_non_null(strstr(output, "operation=\"search\",le=\"0.010\"} 1000"));
  assert_non_null(strstr(output, "operation=\"search\",le=\"+Inf\"} 1001"));
  assert_non_null(strstr(output, "yappod_v2_manifest_generation 9"));
  assert_non_null(strstr(output, "yappod_v2_manifest_segments 3"));
  assert_non_null(strstr(output, "yappod_v2_manifest_document_records 40"));
  assert_non_null(strstr(output, "yappod_v2_manifest_passage_records 80"));
  assert_non_null(strstr(output, "yappod_v2_manifest_tombstone_records 2"));
  assert_non_null(strstr(output, "yappod_v2_manifest_component_file_bytes 123456"));
  assert_non_null(strstr(output, "yappod_v2_smallest_segment_bytes 1024"));
  assert_non_null(strstr(output, "yappod_v2_largest_segment_bytes 120000"));
  assert_non_null(strstr(output, "yappod_v2_small_segment_run 2"));
  assert_non_null(strstr(output, "yappod_v2_auto_compaction_enabled 1"));
  assert_non_null(strstr(output, "yappod_v2_auto_compaction_needed 0"));
  assert_non_null(strstr(output, "yappod_v2_ann_base_generation 8"));
  assert_non_null(strstr(output, "yappod_v2_ann_base_vectors 75"));
  assert_non_null(strstr(output, "yappod_v2_ann_delta_segments 2"));
  assert_non_null(strstr(output, "yappod_v2_ann_missing_base_segments 1"));
  assert_non_null(strstr(output, "yappod_v2_ann_search_calls_total{kind=\"base\"} 100"));
  assert_non_null(strstr(output, "yappod_v2_ann_search_calls_total{kind=\"delta\"} 20"));
  assert_non_null(strstr(output, "yappod_v2_ann_retry_search_calls_total 3"));
  assert_non_null(strstr(output, "yappod_v2_ann_candidates_total{result=\"rejected\"} 25"));
  assert_non_null(strstr(output, "yappod_v2_ann_rebuilds_total{result=\"success\"} 4"));
  assert_non_null(strstr(output, "yappod_v2_ann_rebuilds_total{result=\"failure\"} 1"));
  assert_non_null(strstr(output, "yappod_v2_ingest_microbatches_total 5"));
  assert_non_null(strstr(output, "yappod_v2_ingest_requests_total 12"));
  assert_non_null(strstr(output, "yappod_v2_ingest_operations_total 30"));
  assert_non_null(strstr(output,
                         "yappod_v2_ingest_published_generations_total 7"));
  assert_non_null(strstr(output,
                         "yappod_v2_ingest_generations_saved_total 5"));
  assert_non_null(strstr(output, "yappod_v2_ingest_max_batch_requests 4"));
  assert_non_null(strstr(output, "yappod_v2_ingest_max_batch_operations 9"));
  assert_non_null(strstr(output, "yappod_v2_update_wal_recoveries_total 2"));
  assert_non_null(strstr(
    output, "yappod_v2_maintenance_foreground_deferrals_total 11"));
  assert_non_null(strstr(output, "yappod_v2_compaction_state{state=\"running\"} 1"));
  assert_int_equal(strlen(output), output_bytes); free(output); YAP_V2_metrics_close(&metrics);
}

int main(void) {
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_probe_json_and_compaction_status),
    cmocka_unit_test(test_console_distinguishes_load_from_completed_requests),
    cmocka_unit_test(test_metrics_are_thread_safe_and_bounded)
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
