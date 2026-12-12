#include "server/yappo_observability_v2.h"

#include "config/yappo_config_v2.h"
#include "indexing/yappo_compact_v2.h"
#include "storage/yappo_manifest_v2.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <yyjson.h>

#define YAP_V2_COMPACTION_STATUS_FILE "compaction.state"
#define YAP_V2_METRICS_CAPACITY 32768U

static const uint64_t latency_bucket_us[YAP_V2_LATENCY_BUCKET_COUNT] = {
  5000U, 10000U, 25000U, 50000U, 100000U, 200000U, 500000U, 1000000U, UINT64_MAX
};
static const char *const latency_bucket_labels[YAP_V2_LATENCY_BUCKET_COUNT] = {
  "0.005", "0.010", "0.025", "0.050", "0.100", "0.200", "0.500", "1.000", "+Inf"
};
static const char *const operation_names[YAP_V2_OBSERVE_OPERATION_COUNT] = {
  "search", "retrieve", "ingest"
};

static void set_error(char *error, size_t capacity, const char *message) {
  if (error != NULL && capacity > 0U) (void)snprintf(error, capacity, "%s", message);
}

static uint64_t saturated_add(uint64_t left, uint64_t right) {
  return UINT64_MAX - left < right ? UINT64_MAX : left + right;
}

static int join_path(char *output, size_t capacity, const char *left, const char *right) {
  int written = snprintf(output, capacity, "%s/%s", left, right);
  return written < 0 || (size_t)written >= capacity ? -1 : 0;
}

void YAP_V2_operational_state_init(YAP_V2_OPERATIONAL_STATE *state) {
  if (state == NULL) return;
  memset(state, 0, sizeof(*state)); state->compaction_state = YAP_V2_COMPACTION_IDLE;
}

static YAP_V2_COMPACTION_STATE parse_compaction_state(const char *value) {
  if (strcmp(value, "running") == 0) return YAP_V2_COMPACTION_RUNNING;
  if (strcmp(value, "succeeded") == 0) return YAP_V2_COMPACTION_SUCCEEDED;
  if (strcmp(value, "failed") == 0) return YAP_V2_COMPACTION_FAILED;
  return YAP_V2_COMPACTION_UNKNOWN;
}

static void read_compaction_status(const char *index_dir, YAP_V2_OPERATIONAL_STATE *state) {
  char path[4096], line[256], version[32], value[32], trailing;
  long process_id; unsigned long long generation; long long updated; FILE *file;
  if (join_path(path, sizeof(path), index_dir, YAP_V2_COMPACTION_STATUS_FILE) != 0) {
    state->compaction_state = YAP_V2_COMPACTION_UNKNOWN; return;
  }
  file = fopen(path, "rb");
  if (file == NULL) {
    state->compaction_state = errno == ENOENT ? YAP_V2_COMPACTION_IDLE : YAP_V2_COMPACTION_UNKNOWN;
    return;
  }
  if (fgets(line, sizeof(line), file) == NULL) {
    (void)fclose(file); state->compaction_state = YAP_V2_COMPACTION_UNKNOWN; return;
  }
  {
    int extra = fgetc(file), read_error = ferror(file), close_error = fclose(file);
    if (extra != EOF || read_error || close_error != 0) {
      state->compaction_state = YAP_V2_COMPACTION_UNKNOWN; return;
    }
  }
  if (
      sscanf(line, "%31s\t%31s\t%ld\t%llu\t%lld%c", version, value, &process_id,
             &generation, &updated, &trailing) != 6 || strcmp(version, "YAP2-COMPACTION") != 0 ||
      trailing != '\n' || process_id < 0 || updated < 0) {
    state->compaction_state = YAP_V2_COMPACTION_UNKNOWN; return;
  }
  state->compaction_state = parse_compaction_state(value);
  state->compaction_generation = (uint64_t)generation;
  state->compaction_updated_at_unix = (int64_t)updated;
  if (state->compaction_state == YAP_V2_COMPACTION_RUNNING &&
      (process_id == 0 || (kill((pid_t)process_id, 0) != 0 && errno != EPERM)))
    state->compaction_state = YAP_V2_COMPACTION_INTERRUPTED;
}

int YAP_V2_operational_probe_index_with_policy(
    const char *index_dir, const YAP_V2_COMPACTION_POLICY *policy,
    YAP_V2_OPERATIONAL_STATE *state, char *error, size_t error_size) {
  YAP_V2_CONFIG config; YAP_V2_MANIFEST manifest; char config_path[4096], manifest_path[4096];
  char config_error[256] = {0}; size_t i, run = 0U; int status;
  if (index_dir == NULL || policy == NULL || state == NULL ||
      YAP_V2_compaction_policy_validate(policy) != YAP_V2_OK)
    return YAP_V2_INVALID_ARGUMENT;
  YAP_V2_operational_state_init(state); read_compaction_status(index_dir, state);
  YAP_V2_manifest_init(&manifest);
  if (join_path(config_path, sizeof(config_path), index_dir, "config.toml") != 0 ||
      join_path(manifest_path, sizeof(manifest_path), index_dir, "manifest.yap2") != 0) {
    set_error(error, error_size, "index path is too long"); return YAP_V2_OUT_OF_RANGE;
  }
  status = YAP_V2_config_load(config_path, &config, config_error, sizeof(config_error));
  if (status != YAP_V2_OK) { set_error(error, error_size, config_error); goto done; }
  status = YAP_V2_manifest_load_for_config(manifest_path, &config, &manifest);
  if (status != YAP_V2_OK) { set_error(error, error_size, "index snapshot is invalid"); goto done; }
  state->ready = 1; state->generation = manifest.generation;
  state->segment_count = manifest.segment_count;
  state->small_segment_threshold_bytes = policy->small_segment_bytes;
  state->auto_compaction_trigger_segments = policy->min_small_segments;
  state->auto_compaction_enabled = policy->enabled;
  for (i = 0U; i < manifest.segment_count; i++) {
    const YAP_V2_SEGMENT_DESCRIPTOR *segment = &manifest.segments[i];
    uint64_t segment_bytes = 0U;
    size_t j;
    state->document_records =
      saturated_add(state->document_records, segment->document_count);
    state->passage_records =
      saturated_add(state->passage_records, segment->passage_count);
    state->tombstone_records =
      saturated_add(state->tombstone_records, segment->tombstone_count);
    for (j = 0U; j < segment->component_count; j++) {
      const YAP_V2_COMPONENT_DESCRIPTOR *component = &segment->components[j];
      /* The manifest validator bounds file_type to the segment component types. */
      uint64_t *bytes = &state->component_bytes[component->file_type];
      *bytes = saturated_add(*bytes, component->file_bytes);
      segment_bytes = saturated_add(segment_bytes, component->file_bytes);
    }
    state->component_file_bytes =
      saturated_add(state->component_file_bytes, segment_bytes);
    if (i == 0U || segment_bytes < state->smallest_segment_bytes)
      state->smallest_segment_bytes = segment_bytes;
    if (segment_bytes > state->largest_segment_bytes)
      state->largest_segment_bytes = segment_bytes;
    if (segment_bytes < policy->small_segment_bytes) {
      run++;
      if (run > state->small_segment_run)
        state->small_segment_run = run;
    } else {
      run = 0U;
    }
  }
  status = YAP_V2_manifest_needs_compaction(
    &manifest, policy, &state->auto_compaction_needed, NULL);
  if (status != YAP_V2_OK) {
    set_error(error, error_size, "automatic compaction policy is invalid");
    goto done;
  }
  state->embedding_configured = config.vector_metric != YAP_V2_VECTOR_DISABLED;
  state->embedding_dimensions = config.vector_dimensions;
  memcpy(state->embedding_model_id, config.vector_model_id, strlen(config.vector_model_id) + 1U);
done:
  YAP_V2_manifest_free(&manifest); return status;
}

int YAP_V2_operational_probe_index(
    const char *index_dir, YAP_V2_OPERATIONAL_STATE *state,
    char *error, size_t error_size) {
  YAP_V2_COMPACTION_POLICY policy;
  YAP_V2_compaction_policy_init(&policy);
  return YAP_V2_operational_probe_index_with_policy(
    index_dir, &policy, state, error, error_size);
}

typedef struct {
  const YAP_V2_CONSOLE_SOURCE *source;
  YAP_V2_INFLIGHT query, ingest;
  uint64_t requests[YAP_V2_OBSERVE_OPERATION_COUNT][3];
  uint64_t elapsed[YAP_V2_OBSERVE_OPERATION_COUNT];
} console_snapshot_t;

static int add_inflight(yyjson_mut_doc *document, yyjson_mut_val *parent,
                        const char *name, const YAP_V2_INFLIGHT *load) {
  yyjson_mut_val *object = yyjson_mut_obj(document);
  return object != NULL &&
         yyjson_mut_obj_add_uint(document, object, "requests", load->requests) &&
         yyjson_mut_obj_add_uint(document, object, "bytes", load->bytes) &&
         yyjson_mut_obj_add_uint(document, object, "request_limit", load->request_limit) &&
         yyjson_mut_obj_add_uint(document, object, "byte_limit", load->byte_limit) &&
         yyjson_mut_obj_add_val(document, parent, name, object);
}

static int add_queue(yyjson_mut_doc *document, yyjson_mut_val *parent, const char *name,
                     const YAP_V2_EXECUTOR_STATE *queue) {
  yyjson_mut_val *object = yyjson_mut_obj(document);
  return object != NULL &&
         yyjson_mut_obj_add_uint(document, object, "workers", queue->worker_threads) &&
         yyjson_mut_obj_add_uint(document, object, "queued", queue->queued) &&
         yyjson_mut_obj_add_uint(document, object, "capacity", queue->queue_capacity) &&
         yyjson_mut_obj_add_uint(document, object, "rejected", queue->rejected) &&
         yyjson_mut_obj_add_val(document, parent, name, object);
}

static int add_core_load(yyjson_mut_doc *document, yyjson_mut_val *parent,
                         const YAP_V2_CORE_LOAD *load) {
  yyjson_mut_val *object;
  if (load->io_threads == 0U) return yyjson_mut_obj_add_null(document, parent, "load");
  object = yyjson_mut_obj(document);
  return object != NULL &&
         yyjson_mut_obj_add_uint(document, object, "io_threads", load->io_threads) &&
         add_inflight(document, object, "query", &load->query) &&
         add_inflight(document, object, "ingest", &load->ingest) &&
         add_queue(document, object, "search_queue", &load->search_queue) &&
         add_queue(document, object, "writer_queue", &load->writer_queue) &&
         yyjson_mut_obj_add_val(document, parent, "load", object);
}

static int add_console_fields(yyjson_mut_doc *document, yyjson_mut_val *root,
                              const YAP_V2_OPERATIONAL_STATE *state,
                              const console_snapshot_t *snapshot) {
  static const char *const component_names[] = {
    [YAP_V2_FILE_TERMS] = "terms", [YAP_V2_FILE_POSTINGS] = "postings",
    [YAP_V2_FILE_POSITIONS] = "positions", [YAP_V2_FILE_DOCUMENTS] = "documents",
    [YAP_V2_FILE_METADATA] = "metadata", [YAP_V2_FILE_VECTORS] = "vectors",
    [YAP_V2_FILE_TOMBSTONES] = "tombstones", [YAP_V2_FILE_ANN] = "ann"
  };
  yyjson_mut_val *components = yyjson_mut_obj(document);
  yyjson_mut_val *traffic = yyjson_mut_obj(document);
  yyjson_mut_val *front = yyjson_mut_obj(document);
  yyjson_mut_val *core = yyjson_mut_obj(document);
  const YAP_V2_CONSOLE_SOURCE *source = snapshot->source;
  size_t i;
  if (components == NULL || traffic == NULL || front == NULL || core == NULL) return 0;
  if (state->core_ready && state->search_generation != 0U) {
    if (!yyjson_mut_obj_add_uint(document, root, "search_generation",
                                 state->search_generation)) return 0;
  } else if (!yyjson_mut_obj_add_null(document, root, "search_generation")) return 0;
  for (i = 1U; i <= YAP_V2_FILE_ANN; i++) {
    if (state->component_bytes[i] != 0U &&
        !yyjson_mut_obj_add_uint(document, components, component_names[i],
                                 state->component_bytes[i])) return 0;
  }
  for (i = 0U; i < YAP_V2_OBSERVE_OPERATION_COUNT; i++) {
    yyjson_mut_val *operation = yyjson_mut_obj(document);
    if (operation == NULL ||
        !yyjson_mut_obj_add_uint(document, operation, "2xx", snapshot->requests[i][0]) ||
        !yyjson_mut_obj_add_uint(document, operation, "4xx", snapshot->requests[i][1]) ||
        !yyjson_mut_obj_add_uint(document, operation, "5xx", snapshot->requests[i][2]) ||
        !yyjson_mut_obj_add_uint(document, operation, "elapsed_us", snapshot->elapsed[i]) ||
        !yyjson_mut_obj_add_val(document, traffic, operation_names[i], operation)) return 0;
  }
  return yyjson_mut_obj_add_uint(document, root, "peer_count", source->peer_count) &&
         yyjson_mut_obj_add_uint(document, front, "io_threads", source->io_threads) &&
         add_inflight(document, front, "query", &snapshot->query) &&
         add_inflight(document, front, "ingest", &snapshot->ingest) &&
         yyjson_mut_obj_add_val(document, root, "front", front) &&
         yyjson_mut_obj_add_str(document, core, "host", source->core_host) &&
         yyjson_mut_obj_add_int(document, core, "port", source->core_port) &&
         yyjson_mut_obj_add_bool(document, core, "ready", state->core_ready != 0) &&
         (state->core_http_status > 0 ?
           yyjson_mut_obj_add_int(document, core, "http_status", state->core_http_status) :
           yyjson_mut_obj_add_null(document, core, "http_status")) &&
         add_core_load(document, core, &state->core_load) &&
         yyjson_mut_obj_add_val(document, root, "core", core) &&
         yyjson_mut_obj_add_val(document, root, "component_bytes", components) &&
         yyjson_mut_obj_add_val(document, root, "traffic", traffic);
}

static int render_state_json(const YAP_V2_OPERATIONAL_STATE *state, const char *service,
                             const YAP_V2_CORE_LOAD *core_load, const console_snapshot_t *snapshot,
                             char **json, size_t *json_bytes) {
  yyjson_mut_doc *document;
  yyjson_mut_val *root, *embedding, *ann, *compaction, *segment_health;
  yyjson_mut_val *update_pipeline;
  char *rendered;
  if (state == NULL || service == NULL || json == NULL || json_bytes == NULL) return YAP_V2_INVALID_ARGUMENT;
  *json = NULL; *json_bytes = 0U; document = yyjson_mut_doc_new(NULL);
  if (document == NULL) return YAP_V2_ALLOCATION_FAILED;
  root = yyjson_mut_obj(document); embedding = yyjson_mut_obj(document);
  ann = yyjson_mut_obj(document);
  compaction = yyjson_mut_obj(document);
  segment_health = yyjson_mut_obj(document);
  update_pipeline = yyjson_mut_obj(document);
  if (root == NULL || embedding == NULL || ann == NULL || compaction == NULL ||
      segment_health == NULL || update_pipeline == NULL ||
      !yyjson_mut_obj_add_str(document, root, "status", state->ready ? "ready" : "not_ready") ||
      !yyjson_mut_obj_add_str(document, root, "service", service) ||
      !yyjson_mut_obj_add_bool(document, root, "ready", state->ready != 0) ||
      !yyjson_mut_obj_add_uint(document, root, "generation", state->generation) ||
      !yyjson_mut_obj_add_uint(document, root, "segments", state->segment_count) ||
      !yyjson_mut_obj_add_uint(document, segment_health, "document_records",
                              state->document_records) ||
      !yyjson_mut_obj_add_uint(document, segment_health, "passage_records",
                              state->passage_records) ||
      !yyjson_mut_obj_add_uint(document, segment_health, "tombstone_records",
                              state->tombstone_records) ||
      !yyjson_mut_obj_add_uint(document, segment_health,
                              "component_file_bytes",
                              state->component_file_bytes) ||
      !yyjson_mut_obj_add_uint(document, segment_health,
                              "smallest_segment_bytes",
                              state->smallest_segment_bytes) ||
      !yyjson_mut_obj_add_uint(document, segment_health,
                              "largest_segment_bytes",
                              state->largest_segment_bytes) ||
      !yyjson_mut_obj_add_uint(document, segment_health,
                              "small_segment_run",
                              state->small_segment_run) ||
      !yyjson_mut_obj_add_uint(document, segment_health,
                              "small_segment_threshold_bytes",
                              state->small_segment_threshold_bytes) ||
      !yyjson_mut_obj_add_uint(document, segment_health,
                              "auto_compaction_trigger_segments",
                              state->auto_compaction_trigger_segments) ||
      !yyjson_mut_obj_add_bool(document, segment_health,
                              "auto_compaction_enabled",
                              state->auto_compaction_enabled != 0) ||
      !yyjson_mut_obj_add_bool(document, segment_health,
                              "auto_compaction_needed",
                              state->auto_compaction_needed != 0) ||
      !yyjson_mut_obj_add_val(document, root, "segment_health",
                             segment_health) ||
      !yyjson_mut_obj_add_str(document, embedding, "state",
        state->embedding_configured ? "precomputed_ready" : "disabled") ||
      !yyjson_mut_obj_add_str(document, embedding, "model_id", state->embedding_model_id) ||
      !yyjson_mut_obj_add_uint(document, embedding, "dimensions", state->embedding_dimensions) ||
      !yyjson_mut_obj_add_val(document, root, "embedding", embedding) ||
      !yyjson_mut_obj_add_uint(document, ann, "base_generation", state->ann_base_generation) ||
      !yyjson_mut_obj_add_uint(document, ann, "base_vectors", state->ann_base_vectors) ||
      !yyjson_mut_obj_add_uint(document, ann, "delta_segments", state->ann_delta_segments) ||
      !yyjson_mut_obj_add_uint(document, ann, "missing_base_segments",
                              state->ann_missing_base_segments) ||
      !yyjson_mut_obj_add_uint(document, ann, "base_search_calls",
                              state->ann_base_search_calls) ||
      !yyjson_mut_obj_add_uint(document, ann, "delta_search_calls",
                              state->ann_delta_search_calls) ||
      !yyjson_mut_obj_add_uint(document, ann, "retry_search_calls",
                              state->ann_retry_search_calls) ||
      !yyjson_mut_obj_add_uint(document, ann, "candidates_examined",
                              state->ann_candidates_examined) ||
      !yyjson_mut_obj_add_uint(document, ann, "candidates_rejected",
                              state->ann_candidates_rejected) ||
      !yyjson_mut_obj_add_uint(document, ann, "rebuilds", state->ann_rebuilds) ||
      !yyjson_mut_obj_add_uint(document, ann, "rebuild_failures",
                              state->ann_rebuild_failures) ||
      !yyjson_mut_obj_add_val(document, root, "ann", ann) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline, "microbatches",
                              state->ingest_microbatches) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline, "requests",
                              state->ingest_requests) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline, "operations",
                              state->ingest_operations) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline,
                              "published_generations",
                              state->ingest_published_generations) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline,
                              "generations_saved",
                              state->ingest_generations_saved) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline,
                              "max_batch_requests",
                              state->ingest_max_batch_requests) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline,
                              "max_batch_operations",
                              state->ingest_max_batch_operations) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline, "wal_recoveries",
                              state->update_wal_recoveries) ||
      !yyjson_mut_obj_add_uint(document, update_pipeline,
                              "maintenance_foreground_deferrals",
                              state->maintenance_foreground_deferrals) ||
      !yyjson_mut_obj_add_val(document, root, "update_pipeline",
                             update_pipeline) ||
      !yyjson_mut_obj_add_str(document, compaction, "state",
        YAP_V2_compaction_state_name(state->compaction_state)) ||
      !yyjson_mut_obj_add_uint(document, compaction, "generation", state->compaction_generation) ||
      !yyjson_mut_obj_add_sint(document, compaction, "updated_at_unix", state->compaction_updated_at_unix) ||
      !yyjson_mut_obj_add_val(document, root, "compaction", compaction) ||
      (core_load != NULL && !add_core_load(document, root, core_load)) ||
      (snapshot != NULL && !add_console_fields(document, root, state, snapshot))) {
    yyjson_mut_doc_free(document); return YAP_V2_ALLOCATION_FAILED;
  }
  yyjson_mut_doc_set_root(document, root);
  rendered = yyjson_mut_write_opts(document, YYJSON_WRITE_NOFLAG, NULL, json_bytes, NULL);
  yyjson_mut_doc_free(document);
  if (rendered == NULL) return YAP_V2_ALLOCATION_FAILED;
  *json = rendered; return YAP_V2_OK;
}

int YAP_V2_operational_state_json(const YAP_V2_OPERATIONAL_STATE *state, const char *service,
                                  char **json, size_t *json_bytes) {
  return render_state_json(state, service, NULL, NULL, json, json_bytes);
}

int YAP_V2_core_state_json(const YAP_V2_OPERATIONAL_STATE *state,
                           char **json, size_t *json_bytes) {
  if (state == NULL) return YAP_V2_INVALID_ARGUMENT;
  return render_state_json(state, "yappod_core", &state->core_load, NULL, json, json_bytes);
}

int YAP_V2_inflight_snapshot(YAP_V2_RUNTIME_LIMITER *limiter, YAP_V2_INFLIGHT *load) {
  if (load == NULL) return YAP_V2_INVALID_ARGUMENT;
  return YAP_V2_runtime_limiter_snapshot(limiter, &load->requests, &load->bytes,
                                        &load->request_limit, &load->byte_limit);
}

int YAP_V2_console_state_json(const YAP_V2_OPERATIONAL_STATE *state,
                              YAP_V2_METRICS *metrics, const YAP_V2_CONSOLE_SOURCE *source,
                              char **json, size_t *json_bytes) {
  console_snapshot_t snapshot;
  int status;
  if (metrics == NULL || !metrics->initialized || source == NULL || source->core_host == NULL)
    return YAP_V2_INVALID_ARGUMENT;
  snapshot.source = source;
  /* Sample each counter independently. Keep all locks out of JSON rendering. */
  status = YAP_V2_inflight_snapshot(source->query, &snapshot.query);
  if (status != YAP_V2_OK) return status;
  status = YAP_V2_inflight_snapshot(source->ingest, &snapshot.ingest);
  if (status != YAP_V2_OK) return status;
  pthread_mutex_lock(&metrics->lock);
  memcpy(snapshot.requests, metrics->requests, sizeof(snapshot.requests));
  memcpy(snapshot.elapsed, metrics->latency_microseconds, sizeof(snapshot.elapsed));
  pthread_mutex_unlock(&metrics->lock);
  return render_state_json(state, "yappod_front", NULL, &snapshot, json, json_bytes);
}

static int read_size(yyjson_val *object, const char *key, size_t *target) {
  yyjson_val *value = yyjson_obj_get(object, key);
  uint64_t n;
  if (!yyjson_is_uint(value)) return 0;
  n = yyjson_get_uint(value);
  *target = (size_t)n;
  return *target == n;
}

static int read_inflight(yyjson_val *object, YAP_V2_INFLIGHT *load) {
  return yyjson_is_obj(object) &&
         read_size(object, "requests", &load->requests) &&
         read_size(object, "bytes", &load->bytes) &&
         read_size(object, "request_limit", &load->request_limit) &&
         read_size(object, "byte_limit", &load->byte_limit);
}

static int read_queue(yyjson_val *object, YAP_V2_EXECUTOR_STATE *queue) {
  return yyjson_is_obj(object) &&
         read_size(object, "workers", &queue->worker_threads) &&
         read_size(object, "queued", &queue->queued) &&
         read_size(object, "capacity", &queue->queue_capacity) &&
         read_size(object, "rejected", &queue->rejected);
}

static void read_core_load(yyjson_val *object, YAP_V2_CORE_LOAD *load) {
  /* Older cores have no load measurements. Do not present missing values as zeros. */
  YAP_V2_CORE_LOAD parsed = {0};
  if (yyjson_is_obj(object) &&
      read_size(object, "io_threads", &parsed.io_threads) &&
      read_inflight(yyjson_obj_get(object, "query"), &parsed.query) &&
      read_inflight(yyjson_obj_get(object, "ingest"), &parsed.ingest) &&
      read_queue(yyjson_obj_get(object, "search_queue"), &parsed.search_queue) &&
      read_queue(yyjson_obj_get(object, "writer_queue"), &parsed.writer_queue))
    *load = parsed;
  else
    memset(load, 0, sizeof(*load));
}

int YAP_V2_operational_state_merge_core_json(YAP_V2_OPERATIONAL_STATE *state,
                                             const unsigned char *json,
                                             size_t json_bytes) {
  yyjson_doc *document;
  yyjson_val *root, *ann, *update_pipeline, *value;
  if (state == NULL || json == NULL || json_bytes == 0U) return YAP_V2_INVALID_ARGUMENT;
  document = yyjson_read((const char *)json, json_bytes, YYJSON_READ_NOFLAG);
  root = document == NULL ? NULL : yyjson_doc_get_root(document);
  ann = yyjson_is_obj(root) ? yyjson_obj_get(root, "ann") : NULL;
  update_pipeline = yyjson_is_obj(root) ?
                    yyjson_obj_get(root, "update_pipeline") : NULL;
  if (!yyjson_is_obj(ann) || !yyjson_is_obj(update_pipeline)) {
    if (document != NULL) yyjson_doc_free(document);
    return YAP_V2_INVALID_FORMAT;
  }
#define COPY_ANN_UINT(json_key, field) \
  value = yyjson_obj_get(ann, json_key); \
  if (!yyjson_is_uint(value)) { yyjson_doc_free(document); return YAP_V2_INVALID_FORMAT; } \
  state->field = yyjson_get_uint(value)
  COPY_ANN_UINT("base_generation", ann_base_generation);
  COPY_ANN_UINT("base_vectors", ann_base_vectors);
  COPY_ANN_UINT("delta_segments", ann_delta_segments);
  COPY_ANN_UINT("missing_base_segments", ann_missing_base_segments);
  COPY_ANN_UINT("base_search_calls", ann_base_search_calls);
  COPY_ANN_UINT("delta_search_calls", ann_delta_search_calls);
  COPY_ANN_UINT("retry_search_calls", ann_retry_search_calls);
  COPY_ANN_UINT("candidates_examined", ann_candidates_examined);
  COPY_ANN_UINT("candidates_rejected", ann_candidates_rejected);
  COPY_ANN_UINT("rebuilds", ann_rebuilds);
  COPY_ANN_UINT("rebuild_failures", ann_rebuild_failures);
#undef COPY_ANN_UINT
#define COPY_UPDATE_UINT(json_key, field) \
  value = yyjson_obj_get(update_pipeline, json_key); \
  if (!yyjson_is_uint(value)) { yyjson_doc_free(document); return YAP_V2_INVALID_FORMAT; } \
  state->field = yyjson_get_uint(value)
  COPY_UPDATE_UINT("microbatches", ingest_microbatches);
  COPY_UPDATE_UINT("requests", ingest_requests);
  COPY_UPDATE_UINT("operations", ingest_operations);
  COPY_UPDATE_UINT("published_generations", ingest_published_generations);
  COPY_UPDATE_UINT("generations_saved", ingest_generations_saved);
  COPY_UPDATE_UINT("max_batch_requests", ingest_max_batch_requests);
  COPY_UPDATE_UINT("max_batch_operations", ingest_max_batch_operations);
  COPY_UPDATE_UINT("wal_recoveries", update_wal_recoveries);
  COPY_UPDATE_UINT("maintenance_foreground_deferrals",
                   maintenance_foreground_deferrals);
#undef COPY_UPDATE_UINT
  value = yyjson_obj_get(root, "generation");
  state->search_generation = yyjson_is_uint(value) ? yyjson_get_uint(value) : 0U;
  read_core_load(yyjson_obj_get(root, "load"), &state->core_load);
  yyjson_doc_free(document);
  return YAP_V2_OK;
}

int YAP_V2_metrics_init(YAP_V2_METRICS *metrics) {
  if (metrics == NULL) return YAP_V2_INVALID_ARGUMENT;
  memset(metrics, 0, sizeof(*metrics));
  if (pthread_mutex_init(&metrics->lock, NULL) != 0) return YAP_V2_IO_ERROR;
  metrics->initialized = 1; return YAP_V2_OK;
}

void YAP_V2_metrics_close(YAP_V2_METRICS *metrics) {
  if (metrics == NULL || !metrics->initialized) return;
  (void)pthread_mutex_destroy(&metrics->lock); memset(metrics, 0, sizeof(*metrics));
}

void YAP_V2_metrics_record(YAP_V2_METRICS *metrics, YAP_V2_OBSERVE_OPERATION operation,
                           int http_status, uint64_t elapsed_microseconds) {
  size_t status_class, i;
  if (metrics == NULL || !metrics->initialized || operation < 0 ||
      operation >= YAP_V2_OBSERVE_OPERATION_COUNT) return;
  status_class = http_status >= 200 && http_status < 300 ? 0U :
                 http_status >= 400 && http_status < 500 ? 1U : 2U;
  pthread_mutex_lock(&metrics->lock);
  metrics->requests[operation][status_class] = saturated_add(metrics->requests[operation][status_class], 1U);
  metrics->latency_count[operation] = saturated_add(metrics->latency_count[operation], 1U);
  metrics->latency_microseconds[operation] = saturated_add(metrics->latency_microseconds[operation], elapsed_microseconds);
  for (i = 0U; i < YAP_V2_LATENCY_BUCKET_COUNT; i++)
    if (elapsed_microseconds <= latency_bucket_us[i])
      metrics->latency_buckets[operation][i] = saturated_add(metrics->latency_buckets[operation][i], 1U);
  pthread_mutex_unlock(&metrics->lock);
}

static int append(char *output, size_t capacity, size_t *used, const char *format, ...) {
  va_list args; int written;
  if (*used >= capacity) return -1;
  va_start(args, format); written = vsnprintf(output + *used, capacity - *used, format, args); va_end(args);
  if (written < 0 || (size_t)written >= capacity - *used) return -1;
  *used += (size_t)written; return 0;
}

int YAP_V2_metrics_render(YAP_V2_METRICS *metrics, const YAP_V2_OPERATIONAL_STATE *state,
                          size_t inflight, size_t inflight_bytes, size_t max_inflight,
                          size_t max_inflight_bytes, char **output, size_t *output_bytes) {
  uint64_t requests[YAP_V2_OBSERVE_OPERATION_COUNT][3];
  uint64_t counts[YAP_V2_OBSERVE_OPERATION_COUNT], sums[YAP_V2_OBSERVE_OPERATION_COUNT];
  uint64_t buckets[YAP_V2_OBSERVE_OPERATION_COUNT][YAP_V2_LATENCY_BUCKET_COUNT];
  char *rendered; size_t used = 0U, operation, bucket;
  if (metrics == NULL || !metrics->initialized || state == NULL || output == NULL || output_bytes == NULL)
    return YAP_V2_INVALID_ARGUMENT;
  *output = NULL; *output_bytes = 0U;
  pthread_mutex_lock(&metrics->lock);
  memcpy(requests, metrics->requests, sizeof(requests)); memcpy(counts, metrics->latency_count, sizeof(counts));
  memcpy(sums, metrics->latency_microseconds, sizeof(sums)); memcpy(buckets, metrics->latency_buckets, sizeof(buckets));
  pthread_mutex_unlock(&metrics->lock);
  rendered = malloc(YAP_V2_METRICS_CAPACITY); if (rendered == NULL) return YAP_V2_ALLOCATION_FAILED;
  if (append(rendered,YAP_V2_METRICS_CAPACITY,&used,"# HELP yappod_v2_requests_total Completed v2 HTTP requests.\n# TYPE yappod_v2_requests_total counter\n") != 0) goto range;
  for (operation = 0U; operation < YAP_V2_OBSERVE_OPERATION_COUNT; operation++) {
    static const char *const classes[] = {"2xx","4xx","5xx"}; size_t status_class;
    for (status_class = 0U; status_class < 3U; status_class++)
      if (append(rendered,YAP_V2_METRICS_CAPACITY,&used,
          "yappod_v2_requests_total{operation=\"%s\",status_class=\"%s\"} %llu\n",
          operation_names[operation], classes[status_class],
          (unsigned long long)requests[operation][status_class]) != 0) goto range;
  }
  if (append(rendered,YAP_V2_METRICS_CAPACITY,&used,"# HELP yappod_v2_request_duration_seconds End-to-end v2 HTTP request latency.\n# TYPE yappod_v2_request_duration_seconds histogram\n") != 0) goto range;
  for (operation = 0U; operation < YAP_V2_OBSERVE_OPERATION_COUNT; operation++) {
    for (bucket = 0U; bucket < YAP_V2_LATENCY_BUCKET_COUNT; bucket++)
      if (append(rendered,YAP_V2_METRICS_CAPACITY,&used,
          "yappod_v2_request_duration_seconds_bucket{operation=\"%s\",le=\"%s\"} %llu\n",
          operation_names[operation], latency_bucket_labels[bucket],
          (unsigned long long)buckets[operation][bucket]) != 0) goto range;
    if (append(rendered,YAP_V2_METRICS_CAPACITY,&used,
        "yappod_v2_request_duration_seconds_sum{operation=\"%s\"} %.6f\n"
        "yappod_v2_request_duration_seconds_count{operation=\"%s\"} %llu\n",
        operation_names[operation], (double)sums[operation] / 1000000.0,
        operation_names[operation], (unsigned long long)counts[operation]) != 0) goto range;
  }
  if (append(rendered,YAP_V2_METRICS_CAPACITY,&used,
      "# TYPE yappod_v2_ready gauge\nyappod_v2_ready %d\n"
      "# TYPE yappod_v2_manifest_generation gauge\nyappod_v2_manifest_generation %llu\n"
      "# TYPE yappod_v2_manifest_segments gauge\nyappod_v2_manifest_segments %zu\n"
      "# TYPE yappod_v2_manifest_document_records gauge\nyappod_v2_manifest_document_records %llu\n"
      "# TYPE yappod_v2_manifest_passage_records gauge\nyappod_v2_manifest_passage_records %llu\n"
      "# TYPE yappod_v2_manifest_tombstone_records gauge\nyappod_v2_manifest_tombstone_records %llu\n"
      "# TYPE yappod_v2_manifest_component_file_bytes gauge\nyappod_v2_manifest_component_file_bytes %llu\n"
      "# TYPE yappod_v2_smallest_segment_bytes gauge\nyappod_v2_smallest_segment_bytes %llu\n"
      "# TYPE yappod_v2_largest_segment_bytes gauge\nyappod_v2_largest_segment_bytes %llu\n"
      "# TYPE yappod_v2_small_segment_run gauge\nyappod_v2_small_segment_run %zu\n"
      "# TYPE yappod_v2_small_segment_threshold_bytes gauge\nyappod_v2_small_segment_threshold_bytes %zu\n"
      "# TYPE yappod_v2_auto_compaction_trigger_segments gauge\nyappod_v2_auto_compaction_trigger_segments %zu\n"
      "# TYPE yappod_v2_auto_compaction_enabled gauge\nyappod_v2_auto_compaction_enabled %d\n"
      "# TYPE yappod_v2_auto_compaction_needed gauge\nyappod_v2_auto_compaction_needed %d\n"
      "# TYPE yappod_v2_inflight_requests gauge\nyappod_v2_inflight_requests %zu\n"
      "# TYPE yappod_v2_inflight_request_bytes gauge\nyappod_v2_inflight_request_bytes %zu\n"
      "# TYPE yappod_v2_inflight_request_limit gauge\nyappod_v2_inflight_request_limit %zu\n"
      "# TYPE yappod_v2_inflight_byte_limit gauge\nyappod_v2_inflight_byte_limit %zu\n"
      "# TYPE yappod_v2_embedding_configured gauge\nyappod_v2_embedding_configured %d\n"
      "# TYPE yappod_v2_ann_base_generation gauge\nyappod_v2_ann_base_generation %llu\n"
      "# TYPE yappod_v2_ann_base_vectors gauge\nyappod_v2_ann_base_vectors %llu\n"
      "# TYPE yappod_v2_ann_delta_segments gauge\nyappod_v2_ann_delta_segments %zu\n"
      "# TYPE yappod_v2_ann_missing_base_segments gauge\nyappod_v2_ann_missing_base_segments %zu\n"
      "# TYPE yappod_v2_ann_search_calls_total counter\nyappod_v2_ann_search_calls_total{kind=\"base\"} %llu\n"
      "yappod_v2_ann_search_calls_total{kind=\"delta\"} %llu\n"
      "# TYPE yappod_v2_ann_retry_search_calls_total counter\nyappod_v2_ann_retry_search_calls_total %llu\n"
      "# TYPE yappod_v2_ann_candidates_total counter\nyappod_v2_ann_candidates_total{result=\"examined\"} %llu\n"
      "yappod_v2_ann_candidates_total{result=\"rejected\"} %llu\n"
      "# TYPE yappod_v2_ann_rebuilds_total counter\nyappod_v2_ann_rebuilds_total{result=\"success\"} %llu\n"
      "yappod_v2_ann_rebuilds_total{result=\"failure\"} %llu\n"
      "# TYPE yappod_v2_ingest_microbatches_total counter\nyappod_v2_ingest_microbatches_total %llu\n"
      "# TYPE yappod_v2_ingest_requests_total counter\nyappod_v2_ingest_requests_total %llu\n"
      "# TYPE yappod_v2_ingest_operations_total counter\nyappod_v2_ingest_operations_total %llu\n"
      "# TYPE yappod_v2_ingest_published_generations_total counter\nyappod_v2_ingest_published_generations_total %llu\n"
      "# TYPE yappod_v2_ingest_generations_saved_total counter\nyappod_v2_ingest_generations_saved_total %llu\n"
      "# TYPE yappod_v2_ingest_max_batch_requests gauge\nyappod_v2_ingest_max_batch_requests %llu\n"
      "# TYPE yappod_v2_ingest_max_batch_operations gauge\nyappod_v2_ingest_max_batch_operations %llu\n"
      "# TYPE yappod_v2_update_wal_recoveries_total counter\nyappod_v2_update_wal_recoveries_total %llu\n"
      "# TYPE yappod_v2_maintenance_foreground_deferrals_total counter\nyappod_v2_maintenance_foreground_deferrals_total %llu\n"
      "# TYPE yappod_v2_compaction_state gauge\nyappod_v2_compaction_state{state=\"%s\"} 1\n"
      "# TYPE yappod_v2_compaction_generation gauge\nyappod_v2_compaction_generation %llu\n",
      state->ready != 0, (unsigned long long)state->generation,
      state->segment_count,
      (unsigned long long)state->document_records,
      (unsigned long long)state->passage_records,
      (unsigned long long)state->tombstone_records,
      (unsigned long long)state->component_file_bytes,
      (unsigned long long)state->smallest_segment_bytes,
      (unsigned long long)state->largest_segment_bytes,
      state->small_segment_run, state->small_segment_threshold_bytes,
      state->auto_compaction_trigger_segments,
      state->auto_compaction_enabled != 0,
      state->auto_compaction_needed != 0,
      inflight, inflight_bytes,
      max_inflight, max_inflight_bytes, state->embedding_configured != 0,
      (unsigned long long)state->ann_base_generation,
      (unsigned long long)state->ann_base_vectors,
      state->ann_delta_segments, state->ann_missing_base_segments,
      (unsigned long long)state->ann_base_search_calls,
      (unsigned long long)state->ann_delta_search_calls,
      (unsigned long long)state->ann_retry_search_calls,
      (unsigned long long)state->ann_candidates_examined,
      (unsigned long long)state->ann_candidates_rejected,
      (unsigned long long)state->ann_rebuilds,
      (unsigned long long)state->ann_rebuild_failures,
      (unsigned long long)state->ingest_microbatches,
      (unsigned long long)state->ingest_requests,
      (unsigned long long)state->ingest_operations,
      (unsigned long long)state->ingest_published_generations,
      (unsigned long long)state->ingest_generations_saved,
      (unsigned long long)state->ingest_max_batch_requests,
      (unsigned long long)state->ingest_max_batch_operations,
      (unsigned long long)state->update_wal_recoveries,
      (unsigned long long)state->maintenance_foreground_deferrals,
      YAP_V2_compaction_state_name(state->compaction_state),
      (unsigned long long)state->compaction_generation) != 0) goto range;
  *output = rendered; *output_bytes = used; return YAP_V2_OK;
range:
  free(rendered); return YAP_V2_OUT_OF_RANGE;
}

uint64_t YAP_V2_monotonic_microseconds(void) {
  struct timespec value;
  if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0U;
  return (uint64_t)value.tv_sec * UINT64_C(1000000) + (uint64_t)value.tv_nsec / 1000U;
}
