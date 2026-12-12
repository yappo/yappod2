#ifndef YAPPO_OBSERVABILITY_V2_H
#define YAPPO_OBSERVABILITY_V2_H

#include "storage/yappo_compaction_status_v2.h"
#include "storage/yappo_storage_v2.h"
#include "config/yappo_compaction_policy_v2.h"
#include "config/yappo_config_v2.h"
#include "config/yappo_runtime_policy_v2.h"
#include "server/yappo_executor_v2.h"

#include <pthread.h>

#define YAP_V2_LATENCY_BUCKET_COUNT 9U

typedef enum {
  YAP_V2_OBSERVE_SEARCH = 0,
  YAP_V2_OBSERVE_RETRIEVE = 1,
  YAP_V2_OBSERVE_INGEST = 2,
  YAP_V2_OBSERVE_OPERATION_COUNT = 3
} YAP_V2_OBSERVE_OPERATION;

typedef struct {
  size_t requests, bytes, request_limit, byte_limit;
} YAP_V2_INFLIGHT;

typedef struct {
  size_t io_threads;
  YAP_V2_INFLIGHT query, ingest;
  YAP_V2_EXECUTOR_STATE search_queue, writer_queue;
} YAP_V2_CORE_LOAD;

typedef struct {
  const char *core_host;
  int core_port;
  size_t io_threads, peer_count;
  YAP_V2_RUNTIME_LIMITER *query, *ingest;
} YAP_V2_CONSOLE_SOURCE;

typedef struct {
  int ready;
  uint64_t generation;
  /* Front keeps the core's generation separate from the on-disk manifest. */
  uint64_t search_generation;
  int core_http_status, core_ready;
  YAP_V2_CORE_LOAD core_load;
  size_t segment_count;
  uint64_t document_records;
  uint64_t passage_records;
  uint64_t tombstone_records;
  uint64_t component_file_bytes;
  uint64_t component_bytes[YAP_V2_FILE_ANN + 1U];
  uint64_t smallest_segment_bytes;
  uint64_t largest_segment_bytes;
  size_t small_segment_run;
  size_t small_segment_threshold_bytes;
  size_t auto_compaction_trigger_segments;
  int auto_compaction_enabled;
  int auto_compaction_needed;
  int embedding_configured;
  char embedding_model_id[YAP_V2_MAX_MODEL_ID_BYTES + 1U];
  uint32_t embedding_dimensions;
  uint64_t ann_base_generation;
  uint64_t ann_base_vectors;
  size_t ann_delta_segments;
  size_t ann_missing_base_segments;
  uint64_t ann_base_search_calls;
  uint64_t ann_delta_search_calls;
  uint64_t ann_retry_search_calls;
  uint64_t ann_candidates_examined;
  uint64_t ann_candidates_rejected;
  uint64_t ann_rebuilds;
  uint64_t ann_rebuild_failures;
  uint64_t ingest_microbatches;
  uint64_t ingest_requests;
  uint64_t ingest_operations;
  uint64_t ingest_published_generations;
  uint64_t ingest_generations_saved;
  uint64_t ingest_max_batch_requests;
  uint64_t ingest_max_batch_operations;
  uint64_t update_wal_recoveries;
  uint64_t maintenance_foreground_deferrals;
  YAP_V2_COMPACTION_STATE compaction_state;
  uint64_t compaction_generation;
  int64_t compaction_updated_at_unix;
} YAP_V2_OPERATIONAL_STATE;

typedef struct {
  pthread_mutex_t lock;
  uint64_t requests[YAP_V2_OBSERVE_OPERATION_COUNT][3];
  uint64_t latency_count[YAP_V2_OBSERVE_OPERATION_COUNT];
  uint64_t latency_microseconds[YAP_V2_OBSERVE_OPERATION_COUNT];
  uint64_t latency_buckets[YAP_V2_OBSERVE_OPERATION_COUNT][YAP_V2_LATENCY_BUCKET_COUNT];
  int initialized;
} YAP_V2_METRICS;

void YAP_V2_operational_state_init(YAP_V2_OPERATIONAL_STATE *state);
int YAP_V2_operational_probe_index(const char *index_dir, YAP_V2_OPERATIONAL_STATE *state,
                                   char *error, size_t error_size);
int YAP_V2_operational_probe_index_with_policy(
  const char *index_dir, const YAP_V2_COMPACTION_POLICY *policy,
  YAP_V2_OPERATIONAL_STATE *state, char *error, size_t error_size);
int YAP_V2_operational_state_json(const YAP_V2_OPERATIONAL_STATE *state, const char *service,
                                  char **json, size_t *json_bytes);
int YAP_V2_inflight_snapshot(YAP_V2_RUNTIME_LIMITER *limiter, YAP_V2_INFLIGHT *load);
int YAP_V2_core_state_json(const YAP_V2_OPERATIONAL_STATE *state,
                           char **json, size_t *json_bytes);
int YAP_V2_console_state_json(const YAP_V2_OPERATIONAL_STATE *state,
                              YAP_V2_METRICS *metrics, const YAP_V2_CONSOLE_SOURCE *source,
                              char **json, size_t *json_bytes);
int YAP_V2_operational_state_merge_core_json(YAP_V2_OPERATIONAL_STATE *state,
                                             const unsigned char *json,
                                             size_t json_bytes);
int YAP_V2_metrics_init(YAP_V2_METRICS *metrics);
void YAP_V2_metrics_close(YAP_V2_METRICS *metrics);
void YAP_V2_metrics_record(YAP_V2_METRICS *metrics, YAP_V2_OBSERVE_OPERATION operation,
                           int http_status, uint64_t elapsed_microseconds);
int YAP_V2_metrics_render(YAP_V2_METRICS *metrics, const YAP_V2_OPERATIONAL_STATE *state,
                          size_t inflight, size_t inflight_bytes, size_t max_inflight,
                          size_t max_inflight_bytes, char **output, size_t *output_bytes);
uint64_t YAP_V2_monotonic_microseconds(void);

#endif
