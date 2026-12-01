#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>
#include <yyjson.h>

#include "test_env.h"
#include "test_fs.h"
#include "config/yappo_config_v2.h"
#include "server/yappo_http_v2.h"
#include "server/yappo_search_generation_v2.h"
#include "indexing/yappo_update_v2.h"
#include "components/yappo_lexical_v2.h"
#include "storage/yappo_manifest_v2.h"
#include "components/yappo_metadata_v2.h"
#include "components/yappo_vector_v2.h"
#include "indexing/yappo_compact_v2.h"

static YAP_V2_BYTES_VIEW bytes(const char *text) {
  YAP_V2_BYTES_VIEW value = {(const unsigned char *)text, strlen(text)}; return value;
}

static void add_component(YAP_V2_SEGMENT_DESCRIPTOR *segment,
                          const YAP_V2_COMPONENT_DESCRIPTOR *component) {
  assert_int_equal(YAP_V2_segment_descriptor_add_component(segment, component), YAP_V2_OK);
}

static void create_index(ytest_env_t *env) {
  YAP_V2_CONFIG config; YAP_V2_DOCUMENT_VIEW documents[2]; YAP_V2_PASSAGE_VIEW passages[2];
  YAP_V2_COMPONENT_DESCRIPTOR lexical[3], vectors, metadata; YAP_V2_SEGMENT_DESCRIPTOR descriptor;
  YAP_V2_MANIFEST manifest; YAP_EMBEDDING_RESULT embeddings; float values[] = {1,0,0,1};
  char segments[PATH_MAX], segment[PATH_MAX], path[PATH_MAX]; FILE *file;
  assert_int_equal(ytest_path_join(path, sizeof(path), env->tmp_root, "config.toml"), 0);
  file = fopen(path, "wb"); assert_non_null(file);
  assert_true(fputs("format_version=2\n[tokenizer]\nid=\"unicode_nfkc_cf_v1\"\n"
                    "[chunking]\nmax_chars=100\noverlap_chars=0\n"
                    "[vector]\nenabled=true\nmodel_id=\"embed-v1\"\ndimensions=2\nmetric=\"cosine\"\n"
                    "[metadata]\nfilterable_fields=[\"category\"]\n", file) >= 0);
  assert_int_equal(fclose(file), 0);
  assert_int_equal(YAP_V2_config_load(path, &config, NULL, 0U), YAP_V2_OK);
  memset(documents, 0, sizeof(documents));
  documents[0].id = bytes("doc-fruit"); documents[0].url = bytes("https://e.test/fruit");
  documents[0].title = bytes("Fruit guide"); documents[0].body = bytes("fresh apple");
  documents[0].metadata_json = bytes("{\"category\":\"fruit\"}");
  documents[1].id = bytes("doc-tech"); documents[1].url = bytes("https://e.test/tech");
  documents[1].title = bytes("Tech guide");
  documents[1].body = bytes("prefix <script>alert(1)</script> apple computer");
  documents[1].metadata_json = bytes("{\"category\":\"tech\"}");
  memset(passages, 0, sizeof(passages));
  passages[0].id = bytes("passage-fruit"); passages[0].parent_document_id = documents[0].id;
  passages[0].text = bytes("fresh apple"); passages[0].end_char = 11U;
  passages[1].id = bytes("passage-tech"); passages[1].parent_document_id = documents[1].id;
  passages[1].text = bytes("apple computer"); passages[1].end_char = 14U;
  assert_int_equal(ytest_path_join(segments, sizeof(segments), env->tmp_root, "segments"), 0);
  assert_int_equal(ytest_path_join(segment, sizeof(segment), segments, "seg-1"), 0);
  assert_int_equal(ytest_mkdir_p(segment, 0700), 0);
  assert_int_equal(ytest_path_join(path, sizeof(path), segment, "documents.yap2"), 0);
  assert_int_equal(YAP_V2_segment_write(path, "seg-1", 1U, documents, 2U, passages, 2U, &descriptor), YAP_V2_OK);
  assert_int_equal(YAP_V2_lexical_write(segment, 1U, documents, 2U, passages, 2U, lexical), YAP_V2_OK);
  add_component(&descriptor, &lexical[0]); add_component(&descriptor, &lexical[1]); add_component(&descriptor, &lexical[2]);
  embeddings.values = values; embeddings.input_count = 2U; embeddings.dimensions = 2U;
  assert_int_equal(ytest_path_join(path, sizeof(path), segment, "vectors.yap2"), 0);
  assert_int_equal(YAP_V2_vectors_write(path, 1U, &config, passages, 2U, &embeddings, &vectors), YAP_V2_OK);
  add_component(&descriptor, &vectors);
  assert_int_equal(ytest_path_join(path, sizeof(path), segment, "metadata.yap2"), 0);
  assert_int_equal(YAP_V2_metadata_write(path, 1U, &config, documents, 2U, &metadata), YAP_V2_OK);
  add_component(&descriptor, &metadata);
  YAP_V2_manifest_init(&manifest); manifest.generation = 1U;
  assert_int_equal(YAP_V2_config_fingerprint(&config, manifest.config_fingerprint), YAP_V2_OK);
  assert_int_equal(YAP_V2_manifest_add_segment(&manifest, &descriptor), YAP_V2_OK);
  assert_int_equal(ytest_path_join(path, sizeof(path), env->tmp_root, "manifest.yap2"), 0);
  assert_int_equal(YAP_V2_manifest_save_atomic(path, &manifest), YAP_V2_OK);
  YAP_V2_manifest_free(&manifest);
}

static yyjson_doc *execute(ytest_env_t *env, YAP_V2_HTTP_OPERATION operation, const char *request,
                           int expected_status) {
  char *response = NULL; size_t response_bytes = 0U; int status = 0; yyjson_doc *document;
  assert_int_equal(YAP_V2_http_execute(env->tmp_root, operation, (const unsigned char *)request,
                                      strlen(request), &status, &response, &response_bytes), 0);
  assert_int_equal(status, expected_status); assert_non_null(response);
  document = yyjson_read(response, response_bytes, 0U); free(response); assert_non_null(document);
  return document;
}

static yyjson_doc *runtime_execute(YAP_V2_HTTP_RUNTIME *runtime,
                                   YAP_V2_HTTP_OPERATION operation,
                                   const char *request, int expected_status) {
  char *response = NULL;
  size_t response_bytes = 0U;
  int http_status = 0;
  yyjson_doc *document;
  assert_int_equal(YAP_V2_http_runtime_execute(
                     runtime, operation, (const unsigned char *)request,
                     strlen(request), &http_status, &response,
                     &response_bytes),
                   0);
  assert_int_equal(http_status, expected_status);
  assert_non_null(response);
  document = yyjson_read(response, response_bytes, 0U);
  free(response);
  assert_non_null(document);
  return document;
}

static void assert_runtime_search_id(YAP_V2_HTTP_RUNTIME *runtime,
                                     const char *query,
                                     const char *expected_id,
                                     uint64_t expected_generation) {
  char request[512];
  yyjson_doc *document;
  yyjson_val *root;
  yyjson_val *result;
  assert_true(snprintf(request, sizeof(request),
    "{\"query\":\"%s\",\"mode\":\"lexical\",\"scope\":\"documents\",\"limit\":1}",
    query) > 0);
  document = runtime_execute(runtime, YAP_V2_HTTP_SEARCH, request, 200);
  root = yyjson_doc_get_root(document);
  assert_int_equal(yyjson_get_uint(yyjson_obj_get(root, "generation")),
                   expected_generation);
  result = yyjson_arr_get_first(yyjson_obj_get(root, "results"));
  assert_non_null(result);
  assert_string_equal(yyjson_get_str(yyjson_obj_get(result, "id")),
                      expected_id);
  yyjson_doc_free(document);
}

static void assert_runtime_vector_id(YAP_V2_HTTP_RUNTIME *runtime,
                                     float first, float second,
                                     const char *filter,
                                     const char *expected_id,
                                     uint64_t expected_generation) {
  char request[768];
  yyjson_doc *document;
  yyjson_val *root, *result;
  assert_true(snprintf(
    request, sizeof(request),
    "{\"vector\":[%.3f,%.3f],\"mode\":\"vector\",\"scope\":\"documents\","
    "\"limit\":1%s%s}", first, second, filter == NULL ? "" : ",\"filter\":",
    filter == NULL ? "" : filter) > 0);
  document = runtime_execute(runtime, YAP_V2_HTTP_SEARCH, request, 200);
  root = yyjson_doc_get_root(document);
  assert_int_equal(yyjson_get_uint(yyjson_obj_get(root, "generation")),
                   expected_generation);
  result = yyjson_arr_get_first(yyjson_obj_get(root, "results"));
  assert_non_null(result);
  assert_string_equal(yyjson_get_str(yyjson_obj_get(result, "id")), expected_id);
  yyjson_doc_free(document);
}

static void copy_json_string(char *output, size_t capacity, yyjson_val *value) {
  const char *text;
  size_t length;
  assert_non_null(output);
  assert_true(capacity > 0U);
  assert_true(yyjson_is_str(value));
  text = yyjson_get_str(value);
  length = yyjson_get_len(value);
  assert_non_null(text);
  assert_true(length < capacity);
  memcpy(output, text, length);
  output[length] = '\0';
}

static void test_real_search_and_retrieve_runtime(void **state) {
  ytest_env_t env; yyjson_doc *document; yyjson_val *root, *results, *item;
  char cursor[256], request[1024], first_id[64], tampered[256];
  (void)state; assert_int_equal(ytest_env_init(&env), 0); create_index(&env);
  document = execute(&env, YAP_V2_HTTP_SEARCH,
    "{\"query\":\"apple\",\"vector\":[1,0],\"mode\":\"hybrid\",\"scope\":\"documents\","
    "\"filter\":{\"eq\":{\"field\":\"category\",\"value\":\"fruit\"}},\"limit\":1}", 200);
  root = yyjson_doc_get_root(document); results = yyjson_obj_get(root, "results");
  assert_int_equal(yyjson_get_uint(yyjson_obj_get(root, "generation")), 1U);
  assert_int_equal(yyjson_arr_size(results), 1U); item = yyjson_arr_get_first(results);
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "id")), "doc-fruit");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "title")), "Fruit guide");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "url")), "https://e.test/fruit");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "snippet")), "fresh apple");
  assert_true(yyjson_get_real(yyjson_obj_get(item, "lexical_score")) > 0.0);
  assert_true(yyjson_get_real(yyjson_obj_get(item, "vector_score")) > 0.0);
  yyjson_doc_free(document);
  document = execute(&env, YAP_V2_HTTP_SEARCH,
    "{\"query\":\"computer\",\"mode\":\"lexical\",\"scope\":\"documents\",\"limit\":1}", 200);
  item = yyjson_arr_get_first(yyjson_obj_get(yyjson_doc_get_root(document), "results"));
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "id")), "doc-tech");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "title")), "Tech guide");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "url")), "https://e.test/tech");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "snippet")),
                      "prefix <script>alert(1)</script> apple computer");
  assert_null(strstr(yyjson_get_str(yyjson_obj_get(item, "snippet")), "<mark>"));
  yyjson_doc_free(document);
  document = execute(&env, YAP_V2_HTTP_SEARCH,
    "{\"vector\":[0,1],\"mode\":\"vector\",\"scope\":\"passages\",\"limit\":1}", 200);
  item = yyjson_arr_get_first(yyjson_obj_get(yyjson_doc_get_root(document), "results"));
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "id")), "passage-tech");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "title")), "Tech guide");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "url")), "https://e.test/tech");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "snippet")), "apple computer");
  yyjson_doc_free(document);
  document = execute(&env, YAP_V2_HTTP_SEARCH,
    "{\"query\":\"apple\",\"mode\":\"lexical\",\"scope\":\"documents\",\"limit\":1}", 200);
  root = yyjson_doc_get_root(document); item = yyjson_arr_get_first(yyjson_obj_get(root, "results"));
  copy_json_string(cursor, sizeof(cursor), yyjson_obj_get(root, "next_cursor"));
  copy_json_string(first_id, sizeof(first_id), yyjson_obj_get(item, "id"));
  yyjson_doc_free(document);
  assert_true(snprintf(request, sizeof(request),
    "{\"scope\":\"documents\",\"limit\":1,\"mode\":\"lexical\",\"query\":\"apple\",\"cursor\":\"%s\"}", cursor) > 0);
  document = execute(&env, YAP_V2_HTTP_SEARCH, request, 200); root = yyjson_doc_get_root(document);
  item = yyjson_arr_get_first(yyjson_obj_get(root, "results")); assert_non_null(item);
  assert_string_not_equal(yyjson_get_str(yyjson_obj_get(item, "id")), first_id);
  assert_true(yyjson_is_null(yyjson_obj_get(root, "next_cursor"))); yyjson_doc_free(document);
  assert_true(snprintf(tampered, sizeof(tampered), "%s", cursor) > 0);
  tampered[strlen(tampered) - 1U] = tampered[strlen(tampered) - 1U] == '0' ? '1' : '0';
  assert_true(snprintf(request, sizeof(request),
    "{\"query\":\"apple\",\"mode\":\"lexical\",\"scope\":\"documents\",\"limit\":1,\"cursor\":\"%s\"}", tampered) > 0);
  document = execute(&env, YAP_V2_HTTP_SEARCH, request, 400); yyjson_doc_free(document);
  assert_true(snprintf(tampered, sizeof(tampered), "%s", cursor) > 0); tampered[5] = '2';
  assert_true(snprintf(request, sizeof(request),
    "{\"query\":\"apple\",\"mode\":\"lexical\",\"scope\":\"documents\",\"limit\":1,\"cursor\":\"%s\"}", tampered) > 0);
  document = execute(&env, YAP_V2_HTTP_SEARCH, request, 400); yyjson_doc_free(document);
  assert_true(snprintf(request, sizeof(request),
    "{\"query\":\"computer\",\"mode\":\"lexical\",\"scope\":\"documents\",\"limit\":1,\"cursor\":\"%s\"}", cursor) > 0);
  document = execute(&env, YAP_V2_HTTP_SEARCH, request, 400); yyjson_doc_free(document);
  assert_true(snprintf(request, sizeof(request), "%s", cursor) > 0); request[3] = '2';
  assert_true(snprintf(tampered, sizeof(tampered),
    "{\"query\":\"apple\",\"mode\":\"lexical\",\"scope\":\"documents\",\"limit\":1,\"cursor\":\"%s\"}", request) > 0);
  document = execute(&env, YAP_V2_HTTP_SEARCH, tampered, 400); yyjson_doc_free(document);
  document = execute(&env, YAP_V2_HTTP_RETRIEVE,
    "{\"query\":\"apple\",\"vector\":[1,0],\"mode\":\"hybrid\",\"limit\":1,"
    "\"max_passages_per_document\":1,\"max_context_bytes\":100}", 200);
  root = yyjson_doc_get_root(document); assert_string_equal(yyjson_get_str(yyjson_obj_get(root, "context")), "fresh apple");
  item = yyjson_arr_get_first(yyjson_obj_get(root, "citations"));
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "passage_id")), "passage-fruit");
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "url")), "https://e.test/fruit");
  assert_int_equal(yyjson_get_uint(yyjson_obj_get(item, "start_char")), 0U);
  assert_int_equal(yyjson_get_uint(yyjson_obj_get(item, "end_char")), 11U);
  assert_true(yyjson_get_real(yyjson_obj_get(item, "fused_score")) > 0.0);
  yyjson_doc_free(document);
  document = execute(&env, YAP_V2_HTTP_SEARCH, "{\"query\":\"apple\",\"mode\":\"hybrid\"}", 400);
  assert_string_equal(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(document), "error"), "code")), "invalid_request");
  yyjson_doc_free(document);
  document = execute(&env, YAP_V2_HTTP_SEARCH, "{\"query\":\"apple\",\"mode\":\"lexical\",\"limit\":101}", 400);
  yyjson_doc_free(document);
  document = execute(&env, YAP_V2_HTTP_PREPARE,
    "{\"id\":\"doc-new\",\"body\":\"First sentence. Second sentence.\"}", 200);
  root = yyjson_doc_get_root(document);
  assert_string_equal(yyjson_get_str(yyjson_obj_get(root, "model_id")), "embed-v1");
  assert_int_equal(yyjson_get_uint(yyjson_obj_get(root, "dimensions")), 2U);
  results = yyjson_obj_get(root, "passages"); assert_int_equal(yyjson_arr_size(results), 1U);
  item = yyjson_arr_get_first(results);
  assert_int_equal(yyjson_get_uint(yyjson_obj_get(item, "ordinal")), 0U);
  assert_string_equal(yyjson_get_str(yyjson_obj_get(item, "text")),
                      "first sentence. second sentence.");
  yyjson_doc_free(document);
  document = execute(&env, YAP_V2_HTTP_PREPARE,
    "{\"id\":\"doc-new\",\"body\":\"text\",\"extra\":true}", 400);
  yyjson_doc_free(document); ytest_env_destroy(&env);
}

static void test_search_keeps_its_generation_across_publish(void **state) {
  static const unsigned char deletion[] = "{\"operation\":\"delete\",\"id\":\"doc-fruit\"}\n";
  YAP_V2_GENERATION_STORE *store;
  YAP_V2_SEARCH_GENERATION *before, *after;
  YAP_V2_UPDATE_RESULT update;
  YAP_V2_QUERY_REQUEST request;
  YAP_V2_QUERY_HIT hits[2];
  size_t count;
  char error[256] = {0};
  ytest_env_t env;
  (void)state;
  assert_int_equal(ytest_env_init(&env), 0);
  create_index(&env);
  assert_int_equal(YAP_V2_generation_store_open(env.tmp_root, &store), YAP_V2_OK);
  before = YAP_V2_generation_acquire(store);
  YAP_V2_update_result_init(&update);
  assert_int_equal(YAP_V2_update_ndjson(env.tmp_root, deletion, sizeof(deletion) - 1U,
                                        &update, error, sizeof(error)), YAP_V2_OK);
  assert_int_equal(YAP_V2_generation_store_reload(store), YAP_V2_OK);
  after = YAP_V2_generation_acquire(store);
  assert_int_equal(YAP_V2_snapshot_generation(YAP_V2_generation_snapshot(before)), 1U);
  assert_int_equal(YAP_V2_snapshot_generation(YAP_V2_generation_snapshot(after)), 2U);
  YAP_V2_query_request_init(&request);
  request.mode = YAP_V2_SEARCH_LEXICAL;
  request.query = bytes("fresh");
  request.top_k = 2U;
  assert_int_equal(YAP_V2_generation_search(after, &request, hits, 2U, &count), YAP_V2_OK);
  assert_int_equal(count, 0U);
  assert_int_equal(YAP_V2_generation_search(before, &request, hits, 2U, &count), YAP_V2_OK);
  assert_int_equal(count, 1U);
  assert_int_equal(hits[0].id.len, strlen("doc-fruit"));
  assert_memory_equal(hits[0].id.data, "doc-fruit", hits[0].id.len);
  YAP_V2_generation_release(before);
  YAP_V2_generation_release(after);
  YAP_V2_generation_store_close(store);
  YAP_V2_update_result_free(&update);
  ytest_env_destroy(&env);
}

static void test_runtime_reload_reuses_reorders_and_replaces_segments(void **state) {
  static const char ingest[] =
    "{\"operations\":[{\"operation\":\"upsert\",\"id\":\"doc-live\","
    "\"url\":\"https://e.test/live\",\"title\":\"Live guide\","
    "\"body\":\"ripe banana\",\"metadata\":{\"category\":\"fruit\"},"
    "\"vectors\":[[1,0]]}]}";
  ytest_env_t env;
  YAP_V2_HTTP_RUNTIME runtime;
  YAP_V2_OPERATIONAL_STATE operational;
  YAP_V2_MANIFEST manifest;
  YAP_V2_SEGMENT_DESCRIPTOR first;
  YAP_V2_COMPACTION_RESULT compact;
  yyjson_doc *document;
  char manifest_path[PATH_MAX];
  char error[256] = {0};
  (void)state;
  assert_int_equal(ytest_env_init(&env), 0);
  create_index(&env);
  YAP_V2_http_runtime_init(&runtime);
  assert_int_equal(YAP_V2_http_runtime_open(&runtime, env.tmp_root), YAP_V2_OK);

  document = runtime_execute(&runtime, YAP_V2_HTTP_INGEST, ingest, 200);
  yyjson_doc_free(document);
  assert_runtime_search_id(&runtime, "banana", "doc-live", 2U);

  assert_int_equal(ytest_path_join(manifest_path, sizeof(manifest_path),
                                   env.tmp_root, "manifest.yap2"), 0);
  YAP_V2_manifest_init(&manifest);
  assert_int_equal(YAP_V2_manifest_load(manifest_path, &manifest), YAP_V2_OK);
  assert_int_equal(manifest.segment_count, 2U);
  first = manifest.segments[0];
  manifest.segments[0] = manifest.segments[1];
  manifest.segments[1] = first;
  manifest.generation = 3U;
  assert_int_equal(YAP_V2_manifest_save_atomic(manifest_path, &manifest),
                   YAP_V2_OK);
  YAP_V2_manifest_free(&manifest);
  assert_int_equal(YAP_V2_http_runtime_reload(&runtime), YAP_V2_OK);
  assert_runtime_search_id(&runtime, "apple", "doc-fruit", 3U);
  assert_runtime_search_id(&runtime, "banana", "doc-live", 3U);

  YAP_V2_compaction_result_init(&compact);
  assert_int_equal(YAP_V2_compact(env.tmp_root, &compact, error,
                                  sizeof(error)), YAP_V2_OK);
  assert_int_equal(compact.generation, 4U);
  assert_int_equal(YAP_V2_http_runtime_reload(&runtime), YAP_V2_OK);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational),
                   YAP_V2_OK);
  assert_int_equal(operational.generation, 4U);
  assert_int_equal(operational.segment_count, compact.segment_ids.count);
  assert_runtime_search_id(&runtime, "apple", "doc-fruit", 4U);
  assert_runtime_search_id(&runtime, "banana", "doc-live", 4U);

  YAP_V2_compaction_result_free(&compact);
  YAP_V2_http_runtime_close(&runtime);
  ytest_env_destroy(&env);
}

static void test_ann_base_delta_update_delete_and_rebuild(void **state) {
  ytest_env_t env;
  YAP_V2_HTTP_RUNTIME runtime;
  YAP_V2_OPERATIONAL_STATE operational;
  char request[768];
  size_t i;
  (void)state;
  assert_int_equal(ytest_env_init(&env), 0);
  create_index(&env);
  YAP_V2_http_runtime_init(&runtime);
  assert_int_equal(YAP_V2_http_runtime_open(&runtime, env.tmp_root), YAP_V2_OK);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational), YAP_V2_OK);
  assert_int_equal(operational.ann_base_generation, 1U);
  assert_int_equal(operational.ann_delta_segments, 0U);

  for (i = 0U; i < 9U; i++) {
    yyjson_doc *document;
    assert_true(snprintf(
      request, sizeof(request),
      "{\"operations\":[{\"operation\":\"upsert\",\"id\":\"doc-live\","
      "\"url\":\"https://e.test/live\",\"title\":\"Live %zu\","
      "\"body\":\"live version %zu\",\"metadata\":{\"category\":\"fruit\"},"
      "\"vectors\":[[0.6,0.8]]}]}", i, i) > 0);
    document = runtime_execute(&runtime, YAP_V2_HTTP_INGEST, request, 200);
    yyjson_doc_free(document);
  }
  assert_runtime_vector_id(
    &runtime, 0.6f, 0.8f,
    "{\"eq\":{\"field\":\"category\",\"value\":\"fruit\"}}",
    "doc-live", 10U);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational), YAP_V2_OK);
  assert_int_equal(operational.ann_base_generation, 1U);
  assert_int_equal(operational.ann_delta_segments, 9U);
  assert_int_equal(operational.ann_base_search_calls, 1U);
  assert_int_equal(operational.ann_delta_search_calls, 9U);
  assert_int_equal(YAP_V2_http_runtime_maintain_ann(&runtime), YAP_V2_OK);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational), YAP_V2_OK);
  assert_int_equal(operational.ann_base_generation, 10U);
  assert_int_equal(operational.ann_base_vectors, 3U);
  assert_int_equal(operational.ann_delta_segments, 0U);
  assert_true(operational.ann_rebuilds >= 2U);
  assert_runtime_vector_id(&runtime, 0.6f, 0.8f, NULL, "doc-live", 10U);

  {
    yyjson_doc *document = runtime_execute(
      &runtime, YAP_V2_HTTP_INGEST,
      "{\"operations\":[{\"operation\":\"upsert\",\"id\":\"doc-live\","
      "\"url\":\"https://e.test/live\",\"title\":\"Live tech\","
      "\"body\":\"latest live version\",\"metadata\":{\"category\":\"tech\"},"
      "\"vectors\":[[0.8,0.6]]}]}", 200);
    yyjson_doc_free(document);
  }
  assert_runtime_vector_id(&runtime, 0.8f, 0.6f, NULL, "doc-live", 11U);
  assert_runtime_vector_id(
    &runtime, 0.8f, 0.6f,
    "{\"eq\":{\"field\":\"category\",\"value\":\"fruit\"}}",
    "doc-fruit", 11U);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational), YAP_V2_OK);
  assert_int_equal(operational.ann_delta_segments, 1U);
  assert_true(operational.ann_candidates_rejected > 0U);

  {
    yyjson_doc *document = runtime_execute(
      &runtime, YAP_V2_HTTP_INGEST,
      "{\"operations\":[{\"operation\":\"delete\",\"id\":\"doc-live\"}]}",
      200);
    yyjson_doc_free(document);
  }
  assert_runtime_vector_id(&runtime, 0.8f, 0.6f, NULL, "doc-fruit", 12U);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational), YAP_V2_OK);
  assert_int_equal(operational.ann_delta_segments, 2U);
  assert_true(operational.ann_candidates_rejected > 0U);

  YAP_V2_http_runtime_close(&runtime);
  YAP_V2_http_runtime_init(&runtime);
  assert_int_equal(YAP_V2_http_runtime_open(&runtime, env.tmp_root), YAP_V2_OK);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational), YAP_V2_OK);
  assert_int_equal(operational.ann_base_generation, 10U);
  assert_int_equal(operational.ann_delta_segments, 2U);
  assert_int_equal(operational.ann_rebuilds, 0U);
  assert_runtime_vector_id(&runtime, 0.8f, 0.6f, NULL, "doc-fruit", 12U);
  YAP_V2_http_runtime_close(&runtime);
  ytest_env_destroy(&env);
}

static void test_ingest_batch_publishes_one_generation(void **state) {
  static const char first[] =
    "{\"operations\":[{\"operation\":\"upsert\",\"id\":\"doc-batch-a\","
    "\"body\":\"batch alpha\",\"vectors\":[[1,0]]}]}";
  static const char second[] =
    "{\"operations\":[{\"operation\":\"upsert\",\"id\":\"doc-batch-b\","
    "\"body\":\"batch beta\",\"vectors\":[[0,1]]}]}";
  ytest_env_t env;
  YAP_V2_HTTP_RUNTIME runtime;
  YAP_V2_HTTP_INGEST_ITEM items[2];
  YAP_V2_OPERATIONAL_STATE operational;
  YAP_V2_MANIFEST manifest;
  char path[PATH_MAX];
  size_t i;
  (void)state;
  assert_int_equal(ytest_env_init(&env), 0);
  create_index(&env);
  YAP_V2_http_runtime_init(&runtime);
  assert_int_equal(YAP_V2_http_runtime_open(&runtime, env.tmp_root), YAP_V2_OK);
  memset(items, 0, sizeof(items));
  items[0].body = (const unsigned char *)first;
  items[0].body_bytes = sizeof(first) - 1U;
  items[1].body = (const unsigned char *)second;
  items[1].body_bytes = sizeof(second) - 1U;
  assert_int_equal(YAP_V2_http_runtime_execute_ingest_batch(
    &runtime, items, 2U), YAP_V2_OK);
  for (i = 0U; i < 2U; i++) {
    yyjson_doc *document;
    yyjson_val *root;
    assert_int_equal(items[i].result, 0);
    assert_int_equal(items[i].http_status, 200);
    document = yyjson_read(items[i].response, items[i].response_bytes, 0U);
    assert_non_null(document);
    root = yyjson_doc_get_root(document);
    assert_int_equal(yyjson_get_uint(yyjson_obj_get(root, "generation")), 2U);
    assert_int_equal(yyjson_get_uint(yyjson_obj_get(root, "accepted")), 1U);
    yyjson_doc_free(document);
    free(items[i].response);
  }
  assert_int_equal(ytest_path_join(path, sizeof(path), env.tmp_root,
                                   "manifest.yap2"), 0);
  YAP_V2_manifest_init(&manifest);
  assert_int_equal(YAP_V2_manifest_load(path, &manifest), YAP_V2_OK);
  assert_int_equal(manifest.generation, 2U);
  assert_int_equal(manifest.segment_count, 2U);
  YAP_V2_manifest_free(&manifest);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational),
                   YAP_V2_OK);
  assert_int_equal(operational.ingest_microbatches, 1U);
  assert_int_equal(operational.ingest_requests, 2U);
  assert_int_equal(operational.ingest_operations, 2U);
  assert_int_equal(operational.ingest_published_generations, 1U);
  assert_int_equal(operational.ingest_generations_saved, 1U);
  assert_int_equal(operational.ingest_max_batch_requests, 2U);
  assert_int_equal(operational.ingest_max_batch_operations, 2U);
  YAP_V2_http_runtime_record_maintenance_deferral(&runtime);
  assert_int_equal(YAP_V2_http_runtime_state(&runtime, &operational),
                   YAP_V2_OK);
  assert_int_equal(operational.maintenance_foreground_deferrals, 1U);
  assert_runtime_search_id(&runtime, "alpha", "doc-batch-a", 2U);
  assert_runtime_search_id(&runtime, "beta", "doc-batch-b", 2U);
  YAP_V2_http_runtime_close(&runtime);
  ytest_env_destroy(&env);
}

int main(void) {
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_real_search_and_retrieve_runtime),
    cmocka_unit_test(test_search_keeps_its_generation_across_publish),
    cmocka_unit_test(test_runtime_reload_reuses_reorders_and_replaces_segments),
    cmocka_unit_test(test_ingest_batch_publishes_one_generation),
    cmocka_unit_test(test_ann_base_delta_update_delete_and_rebuild)
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
