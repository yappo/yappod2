#include "server/yappo_search_generation_v2.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "storage/yappo_manifest_v2.h"

#define YAP_V2_ANN_MAX_DELTA_SEGMENTS 8U

typedef struct {
  pthread_mutex_t references_lock;
  size_t references;
  YAP_V2_SNAPSHOT_MANAGER manager;
} MANAGER_RESOURCE;

typedef struct {
  pthread_mutex_t references_lock;
  size_t references;
  YAP_V2_LEXICAL_SEGMENT lexical;
  YAP_V2_VECTOR_SEGMENT vectors;
  YAP_V2_ANN_SEGMENT ann;
  YAP_V2_METADATA_INDEX metadata;
  int has_lexical;
  int has_vector;
  int has_metadata;
} SEGMENT_RESOURCE;

typedef struct {
  pthread_mutex_t references_lock;
  size_t references;
  YAP_V2_ANN_CORPUS corpus;
} ANN_RESOURCE;

struct YAP_V2_SEARCH_GENERATION {
  pthread_mutex_t references_lock;
  size_t references;
  int references_initialized;
  YAP_V2_CONFIG config;
  YAP_V2_MANIFEST manifest;
  MANAGER_RESOURCE *manager_resource;
  YAP_V2_SEARCH_SNAPSHOT *snapshot;
  YAP_V2_QUERY_SEGMENT *query;
  SEGMENT_RESOURCE **segments;
  YAP_V2_QUERY_CORPUS_STATS corpus_stats;
  ANN_RESOURCE *ann_resource;
  YAP_V2_ANN_QUERY_PLAN ann_plan;
  pthread_mutex_t ann_stats_lock;
  YAP_V2_QUERY_STATS ann_stats;
  uint64_t ann_rebuilds;
  uint64_t ann_rebuild_failures;
  int ann_stats_initialized;
  size_t count;
};

struct YAP_V2_GENERATION_STORE {
  pthread_mutex_t lock;
  const char *index_dir;
  YAP_V2_SEARCH_GENERATION *current;
};

static int path_join(char *out, size_t capacity, const char *a, const char *b) {
  int written = snprintf(out, capacity, "%s/%s", a, b);
  return written < 0 || (size_t)written >= capacity ? -1 : 0;
}

static uint64_t saturated_add_u64(uint64_t left, uint64_t right) {
  return UINT64_MAX - left < right ? UINT64_MAX : left + right;
}

static void runtime_record_ann_stats(YAP_V2_SEARCH_GENERATION *runtime,
                                     const YAP_V2_QUERY_STATS *stats) {
  if (runtime == NULL || stats == NULL || !runtime->ann_stats_initialized) return;
  pthread_mutex_lock(&runtime->ann_stats_lock);
  runtime->ann_stats.base_search_calls = saturated_add_u64(
    runtime->ann_stats.base_search_calls, stats->base_search_calls);
  runtime->ann_stats.delta_search_calls = saturated_add_u64(
    runtime->ann_stats.delta_search_calls, stats->delta_search_calls);
  runtime->ann_stats.retry_search_calls = saturated_add_u64(
    runtime->ann_stats.retry_search_calls, stats->retry_search_calls);
  runtime->ann_stats.candidates_examined = saturated_add_u64(
    runtime->ann_stats.candidates_examined, stats->candidates_examined);
  runtime->ann_stats.candidates_rejected = saturated_add_u64(
    runtime->ann_stats.candidates_rejected, stats->candidates_rejected);
  pthread_mutex_unlock(&runtime->ann_stats_lock);
}

static const YAP_V2_COMPONENT_DESCRIPTOR *component(const YAP_V2_SEGMENT_DESCRIPTOR *segment,
                                                     uint32_t type) {
  size_t i;
  for (i = 0U; i < segment->component_count; i++)
    if (segment->components[i].file_type == type) return &segment->components[i];
  return NULL;
}

static void manager_resource_retain(MANAGER_RESOURCE *resource) {
  if (resource == NULL) return;
  pthread_mutex_lock(&resource->references_lock);
  resource->references++;
  pthread_mutex_unlock(&resource->references_lock);
}

static void manager_resource_release(MANAGER_RESOURCE *resource) {
  int destroy = 0;
  if (resource == NULL) return;
  pthread_mutex_lock(&resource->references_lock);
  if (resource->references > 0U) {
    resource->references--;
    destroy = resource->references == 0U;
  }
  pthread_mutex_unlock(&resource->references_lock);
  if (destroy) {
    YAP_V2_snapshot_manager_close(&resource->manager);
    pthread_mutex_destroy(&resource->references_lock);
    free(resource);
  }
}

static int manager_resource_open(const char *index_dir,
                                 const char *manifest_path,
                                 const YAP_V2_CONFIG *config,
                                 MANAGER_RESOURCE **output) {
  MANAGER_RESOURCE *resource;
  int status;
  resource = calloc(1U, sizeof(*resource));
  if (resource == NULL) return YAP_V2_ALLOCATION_FAILED;
  if (pthread_mutex_init(&resource->references_lock, NULL) != 0) {
    free(resource);
    return YAP_V2_IO_ERROR;
  }
  resource->references = 1U;
  YAP_V2_snapshot_manager_init(&resource->manager);
  status = YAP_V2_snapshot_manager_open(&resource->manager, index_dir,
                                        manifest_path, config);
  if (status != YAP_V2_OK) {
    pthread_mutex_destroy(&resource->references_lock);
    free(resource);
    return status;
  }
  *output = resource;
  return YAP_V2_OK;
}

static void ann_resource_retain(ANN_RESOURCE *resource) {
  if (resource == NULL) return;
  pthread_mutex_lock(&resource->references_lock);
  resource->references++;
  pthread_mutex_unlock(&resource->references_lock);
}

static void ann_resource_release(ANN_RESOURCE *resource) {
  int destroy = 0;
  if (resource == NULL) return;
  pthread_mutex_lock(&resource->references_lock);
  if (resource->references > 0U) {
    resource->references--;
    destroy = resource->references == 0U;
  }
  pthread_mutex_unlock(&resource->references_lock);
  if (destroy) {
    YAP_V2_ann_corpus_free(&resource->corpus);
    pthread_mutex_destroy(&resource->references_lock);
    free(resource);
  }
}

static int ann_resource_create(ANN_RESOURCE **output) {
  ANN_RESOURCE *resource = calloc(1U, sizeof(*resource));
  if (resource == NULL) return YAP_V2_ALLOCATION_FAILED;
  if (pthread_mutex_init(&resource->references_lock, NULL) != 0) {
    free(resource);
    return YAP_V2_IO_ERROR;
  }
  resource->references = 1U;
  YAP_V2_ann_corpus_init(&resource->corpus);
  *output = resource;
  return YAP_V2_OK;
}

static void runtime_segment_close(YAP_V2_LEXICAL_SEGMENT *lexical,
                                  YAP_V2_VECTOR_SEGMENT *vectors,
                                  YAP_V2_ANN_SEGMENT *ann,
                                  YAP_V2_METADATA_INDEX *metadata) {
  YAP_V2_ann_segment_close(ann);
  YAP_V2_vector_segment_close(vectors);
  YAP_V2_lexical_segment_close(lexical);
  YAP_V2_metadata_index_free(metadata);
}

static void segment_resource_retain(SEGMENT_RESOURCE *resource) {
  if (resource == NULL) return;
  pthread_mutex_lock(&resource->references_lock);
  resource->references++;
  pthread_mutex_unlock(&resource->references_lock);
}

static void segment_resource_release(SEGMENT_RESOURCE *resource) {
  int destroy = 0;
  if (resource == NULL) return;
  pthread_mutex_lock(&resource->references_lock);
  if (resource->references > 0U) {
    resource->references--;
    destroy = resource->references == 0U;
  }
  pthread_mutex_unlock(&resource->references_lock);
  if (destroy) {
    runtime_segment_close(&resource->lexical, &resource->vectors,
                          &resource->ann, &resource->metadata);
    pthread_mutex_destroy(&resource->references_lock);
    free(resource);
  }
}

static void segment_resource_bind(SEGMENT_RESOURCE *resource,
                                  YAP_V2_QUERY_SEGMENT *query) {
  memset(query, 0, sizeof(*query));
  if (resource->has_lexical) query->lexical = &resource->lexical;
  if (resource->has_vector) query->vector = &resource->ann;
  if (resource->has_metadata) query->metadata = &resource->metadata;
}

static int runtime_segment_open(
  const char *index_dir, const YAP_V2_CONFIG *config,
  const YAP_V2_SEGMENT_DESCRIPTOR *descriptor,
  YAP_V2_QUERY_SEGMENT *query, YAP_V2_LEXICAL_SEGMENT *lexical,
  YAP_V2_VECTOR_SEGMENT *vectors, YAP_V2_ANN_SEGMENT *ann,
  YAP_V2_METADATA_INDEX *metadata) {
  const YAP_V2_COMPONENT_DESCRIPTOR *ann_file;
  char segment_dir[4096], file_path[4096];
  int written;
  int status = YAP_V2_OK;
  memset(query, 0, sizeof(*query));
  YAP_V2_lexical_segment_init(lexical);
  YAP_V2_vector_segment_init(vectors);
  YAP_V2_ann_segment_init(ann);
  YAP_V2_metadata_index_init(metadata);
  written = snprintf(segment_dir, sizeof(segment_dir), "%s/segments/%s",
                     index_dir, descriptor->id);
  if (written < 0 || (size_t)written >= sizeof(segment_dir))
    return YAP_V2_INVALID_ARGUMENT;
  if (component(descriptor, YAP_V2_FILE_TERMS) != NULL) {
    status = YAP_V2_lexical_segment_open(segment_dir, 0U, lexical);
    if (status != YAP_V2_OK) return status;
    query->lexical = lexical;
  }
  if (component(descriptor, YAP_V2_FILE_VECTORS) != NULL) {
    if (path_join(file_path, sizeof(file_path), segment_dir, "vectors.yap2") != 0)
      return YAP_V2_INVALID_ARGUMENT;
    status = YAP_V2_vector_segment_open(file_path, 0U, config, vectors, NULL);
    if (status != YAP_V2_OK) return status;
    ann->vectors = vectors;
    ann_file = component(descriptor, YAP_V2_FILE_ANN);
    if (ann_file != NULL) {
      if (path_join(file_path, sizeof(file_path), segment_dir, ann_file->name) != 0)
        return YAP_V2_INVALID_ARGUMENT;
      status = YAP_V2_ann_view(file_path, vectors, 64U, ann, NULL);
      if (status != YAP_ANN_OK) return YAP_V2_CONFLICT;
    }
    query->vector = ann;
  }
  if (component(descriptor, YAP_V2_FILE_METADATA) != NULL) {
    if (path_join(file_path, sizeof(file_path), segment_dir, "metadata.yap2") != 0)
      return YAP_V2_INVALID_ARGUMENT;
    status = YAP_V2_metadata_read(file_path, 0U, config, metadata, NULL);
    if (status != YAP_V2_OK) return status;
    query->metadata = metadata;
  }
  return YAP_V2_OK;
}

static int segment_resource_open(
    const char *index_dir, const YAP_V2_CONFIG *config,
    const YAP_V2_SEGMENT_DESCRIPTOR *descriptor,
    SEGMENT_RESOURCE **output) {
  SEGMENT_RESOURCE *resource;
  YAP_V2_QUERY_SEGMENT query;
  int status;
  resource = calloc(1U, sizeof(*resource));
  if (resource == NULL) return YAP_V2_ALLOCATION_FAILED;
  if (pthread_mutex_init(&resource->references_lock, NULL) != 0) {
    free(resource);
    return YAP_V2_IO_ERROR;
  }
  resource->references = 1U;
  status = runtime_segment_open(
    index_dir, config, descriptor, &query, &resource->lexical,
    &resource->vectors, &resource->ann, &resource->metadata);
  if (status != YAP_V2_OK) {
    runtime_segment_close(&resource->lexical, &resource->vectors,
                          &resource->ann, &resource->metadata);
    pthread_mutex_destroy(&resource->references_lock);
    free(resource);
    return status;
  }
  resource->has_lexical = query.lexical != NULL;
  resource->has_vector = query.vector != NULL;
  resource->has_metadata = query.metadata != NULL;
  *output = resource;
  return YAP_V2_OK;
}

static int runtime_ann_views(const YAP_V2_SEARCH_GENERATION *runtime,
                             YAP_V2_ANN_SEGMENT **output) {
  YAP_V2_ANN_SEGMENT *views;
  size_t i;
  if (runtime == NULL || output == NULL || runtime->count == 0U)
    return YAP_V2_INVALID_ARGUMENT;
  *output = NULL;
  views = calloc(runtime->count, sizeof(*views));
  if (views == NULL) return YAP_V2_ALLOCATION_FAILED;
  for (i = 0U; i < runtime->count; i++) {
    if (runtime->segments[i] == NULL) {
      free(views);
      return YAP_V2_CONFLICT;
    }
    views[i] = runtime->segments[i]->ann;
    views[i].vectors = runtime->segments[i]->has_vector ?
                       &runtime->segments[i]->vectors : NULL;
  }
  *output = views;
  return YAP_V2_OK;
}

static int runtime_build_ann_corpus(const YAP_V2_SEARCH_GENERATION *runtime,
                                    YAP_V2_ANN_CORPUS *corpus) {
  YAP_V2_ANN_SEGMENT *views = NULL;
  int status;
  status = runtime_ann_views(runtime, &views);
  if (status != YAP_V2_OK) return status;
  status = YAP_V2_ann_corpus_build(&runtime->manifest, runtime->snapshot,
                                   views, runtime->count, corpus);
  free(views);
  return status;
}

static void runtime_close(YAP_V2_SEARCH_GENERATION *runtime) {
  size_t i;
  if (runtime == NULL) return;
  if (runtime->segments != NULL)
    for (i = 0U; i < runtime->count; i++)
      segment_resource_release(runtime->segments[i]);
  free(runtime->segments);
  free(runtime->query);
  YAP_V2_ann_query_plan_free(&runtime->ann_plan);
  ann_resource_release(runtime->ann_resource);
  if (runtime->snapshot != NULL) YAP_V2_snapshot_release(runtime->snapshot);
  manager_resource_release(runtime->manager_resource);
  YAP_V2_manifest_free(&runtime->manifest);
  if (runtime->ann_stats_initialized) pthread_mutex_destroy(&runtime->ann_stats_lock);
  if (runtime->references_initialized)
    pthread_mutex_destroy(&runtime->references_lock);
  memset(runtime, 0, sizeof(*runtime));
}

static int runtime_enable_references(YAP_V2_SEARCH_GENERATION *runtime) {
  if (runtime == NULL || runtime->references_initialized)
    return YAP_V2_INVALID_ARGUMENT;
  if (pthread_mutex_init(&runtime->references_lock, NULL) != 0)
    return YAP_V2_IO_ERROR;
  runtime->references = 1U;
  runtime->references_initialized = 1;
  return YAP_V2_OK;
}

static void runtime_retain(YAP_V2_SEARCH_GENERATION *runtime) {
  if (runtime == NULL || !runtime->references_initialized) return;
  pthread_mutex_lock(&runtime->references_lock);
  runtime->references++;
  pthread_mutex_unlock(&runtime->references_lock);
}

void YAP_V2_generation_release(YAP_V2_SEARCH_GENERATION *runtime) {
  int destroy = 0;
  if (runtime == NULL || !runtime->references_initialized) return;
  pthread_mutex_lock(&runtime->references_lock);
  if (runtime->references > 0U) {
    runtime->references--;
    destroy = runtime->references == 0U;
  }
  pthread_mutex_unlock(&runtime->references_lock);
  if (destroy) {
    runtime_close(runtime);
    free(runtime);
  }
}

static int runtime_open_once(YAP_V2_SEARCH_GENERATION *runtime, const char *index_dir) {
  char config_path[4096], manifest_path[4096];
  char error[256]; size_t i; int status;
  memset(runtime, 0, sizeof(*runtime));
  YAP_V2_ann_query_plan_init(&runtime->ann_plan);
  if (pthread_mutex_init(&runtime->ann_stats_lock, NULL) != 0) return YAP_V2_IO_ERROR;
  runtime->ann_stats_initialized = 1;
  YAP_V2_manifest_init(&runtime->manifest);
  if (path_join(config_path, sizeof(config_path), index_dir, "config.toml") != 0 ||
      path_join(manifest_path, sizeof(manifest_path), index_dir, "manifest.yap2") != 0)
    return YAP_V2_INVALID_ARGUMENT;
  status = YAP_V2_config_load(config_path, &runtime->config, error, sizeof(error));
  if (status != YAP_V2_OK) return status;
  status = YAP_V2_manifest_load_for_config(manifest_path, &runtime->config, &runtime->manifest);
  if (status != YAP_V2_OK) return status;
  status = manager_resource_open(index_dir, manifest_path, &runtime->config,
                                 &runtime->manager_resource);
  if (status != YAP_V2_OK) return status;
  runtime->snapshot = YAP_V2_snapshot_acquire(&runtime->manager_resource->manager);
  runtime->count = runtime->manifest.segment_count;
  if (runtime->snapshot == NULL || runtime->count == 0U ||
      !YAP_V2_snapshot_matches_manifest(runtime->snapshot, &runtime->manifest))
    return YAP_V2_CONFLICT;
  runtime->query = calloc(runtime->count, sizeof(*runtime->query));
  runtime->segments = calloc(runtime->count, sizeof(*runtime->segments));
  if (runtime->query == NULL || runtime->segments == NULL)
    return YAP_V2_ALLOCATION_FAILED;
  for (i = 0U; i < runtime->count; i++) {
    status = segment_resource_open(index_dir, &runtime->config,
                                   &runtime->manifest.segments[i],
                                   &runtime->segments[i]);
    if (status != YAP_V2_OK) return status;
    segment_resource_bind(runtime->segments[i], &runtime->query[i]);
  }
  status = YAP_V2_query_corpus_stats_build(runtime->snapshot, runtime->query,
                                           runtime->count, &runtime->corpus_stats);
  if (status == YAP_V2_OK) status = ann_resource_create(&runtime->ann_resource);
  if (status == YAP_V2_OK && runtime->config.vector_metric != YAP_V2_VECTOR_DISABLED) {
    int cache_status = YAP_V2_ann_corpus_load_cache(index_dir, &runtime->config,
                                                    &runtime->manifest,
                                                    &runtime->ann_resource->corpus);
    if (cache_status != YAP_V2_OK) {
      status = runtime_build_ann_corpus(runtime, &runtime->ann_resource->corpus);
      if (status == YAP_V2_OK) {
        runtime->ann_rebuilds = saturated_add_u64(runtime->ann_rebuilds, 1U);
        if (runtime->ann_resource->corpus.vector_count > 0U)
          (void)YAP_V2_ann_corpus_save_cache(
            index_dir, &runtime->ann_resource->corpus);
      }
    }
  }
  if (status == YAP_V2_OK && runtime->config.vector_metric != YAP_V2_VECTOR_DISABLED)
    status = YAP_V2_ann_query_plan_build(&runtime->ann_resource->corpus,
                                         &runtime->manifest,
                                         &runtime->ann_plan);
  return status;
}

static int runtime_open(YAP_V2_SEARCH_GENERATION *runtime, const char *index_dir) {
  size_t attempt;
  int status = YAP_V2_CONFLICT;
  for (attempt = 0U; attempt < 4U; attempt++) {
    status = runtime_open_once(runtime, index_dir);
    if (status != YAP_V2_OK) {
      runtime_close(runtime);
      return status;
    }
    if (YAP_V2_snapshot_generation(runtime->snapshot) == runtime->manifest.generation)
      return YAP_V2_OK;
    runtime_close(runtime);
  }
  return YAP_V2_CONFLICT;
}

int YAP_V2_generation_open(const char *index_dir, YAP_V2_SEARCH_GENERATION **output) {
  YAP_V2_SEARCH_GENERATION *runtime;
  int status;
  if (index_dir == NULL || output == NULL) return YAP_V2_INVALID_ARGUMENT;
  *output = NULL;
  runtime = calloc(1U, sizeof(*runtime));
  if (runtime == NULL) return YAP_V2_ALLOCATION_FAILED;
  status = runtime_open(runtime, index_dir);
  if (status == YAP_V2_OK) status = runtime_enable_references(runtime);
  if (status != YAP_V2_OK) {
    runtime_close(runtime);
    free(runtime);
    return status;
  }
  *output = runtime;
  return YAP_V2_OK;
}

static int runtime_allocate_candidate(
    YAP_V2_SEARCH_GENERATION *previous, const char *index_dir,
    ANN_RESOURCE *replacement_ann, YAP_V2_SEARCH_GENERATION **output) {
  YAP_V2_SEARCH_GENERATION *runtime = NULL;
  YAP_V2_MANIFEST_SEGMENT_MAP previous_segments;
  char manifest_path[4096];
  size_t i;
  int manager_changed = 0;
  int status = YAP_V2_OK;
  if (previous == NULL || index_dir == NULL || output == NULL)
    return YAP_V2_INVALID_ARGUMENT;
  *output = NULL;
  YAP_V2_manifest_segment_map_init(&previous_segments);
  runtime = calloc(1U, sizeof(*runtime));
  if (runtime == NULL) return YAP_V2_ALLOCATION_FAILED;
  runtime->config = previous->config;
  YAP_V2_manifest_init(&runtime->manifest);
  YAP_V2_ann_query_plan_init(&runtime->ann_plan);
  if (pthread_mutex_init(&runtime->ann_stats_lock, NULL) != 0) {
    free(runtime);
    return YAP_V2_IO_ERROR;
  }
  runtime->ann_stats_initialized = 1;
  if (path_join(manifest_path, sizeof(manifest_path), index_dir,
                "manifest.yap2") != 0) {
    status = YAP_V2_INVALID_ARGUMENT;
    goto done;
  }
  status = YAP_V2_manifest_load_for_config(manifest_path, &runtime->config,
                                           &runtime->manifest);
  if (status != YAP_V2_OK) goto done;
  runtime->manager_resource = previous->manager_resource;
  manager_resource_retain(runtime->manager_resource);
  status = YAP_V2_snapshot_manager_reload(
    &runtime->manager_resource->manager, &manager_changed);
  if (status != YAP_V2_OK) goto done;
  runtime->snapshot = YAP_V2_snapshot_acquire(&runtime->manager_resource->manager);
  runtime->count = runtime->manifest.segment_count;
  if (runtime->snapshot == NULL || runtime->count == 0U ||
      !YAP_V2_snapshot_matches_manifest(runtime->snapshot, &runtime->manifest)) {
    status = YAP_V2_CONFLICT;
    goto done;
  }
  runtime->query = calloc(runtime->count, sizeof(*runtime->query));
  runtime->segments = calloc(runtime->count, sizeof(*runtime->segments));
  if (runtime->query == NULL || runtime->segments == NULL) {
    status = YAP_V2_ALLOCATION_FAILED;
    goto done;
  }
  status = YAP_V2_manifest_segment_map_build(&previous_segments,
                                              &previous->manifest);
  if (status != YAP_V2_OK) goto done;
  for (i = 0U; i < runtime->count; i++) {
    size_t previous_index = 0U;
    const YAP_V2_SEGMENT_DESCRIPTOR *descriptor = &runtime->manifest.segments[i];
    if (YAP_V2_manifest_segment_map_find(&previous_segments, descriptor->id,
                                         &previous_index) == YAP_V2_OK &&
        YAP_V2_segment_descriptor_equal(
          descriptor, &previous->manifest.segments[previous_index])) {
      runtime->segments[i] = previous->segments[previous_index];
      segment_resource_retain(runtime->segments[i]);
    } else {
      status = segment_resource_open(index_dir, &runtime->config, descriptor,
                                     &runtime->segments[i]);
      if (status != YAP_V2_OK) goto done;
    }
    segment_resource_bind(runtime->segments[i], &runtime->query[i]);
  }
  status = YAP_V2_query_corpus_stats_build(runtime->snapshot, runtime->query,
                                           runtime->count,
                                           &runtime->corpus_stats);
  if (status != YAP_V2_OK) goto done;
  runtime->ann_resource = replacement_ann != NULL ? replacement_ann :
                          previous->ann_resource;
  ann_resource_retain(runtime->ann_resource);
  if (runtime->ann_resource == NULL) {
    status = YAP_V2_CONFLICT;
    goto done;
  }
  if (runtime->config.vector_metric != YAP_V2_VECTOR_DISABLED) {
    status = YAP_V2_ann_query_plan_build(&runtime->ann_resource->corpus,
                                         &runtime->manifest,
                                         &runtime->ann_plan);
    if (status != YAP_V2_OK) goto done;
  }
  status = runtime_enable_references(runtime);
done:
  YAP_V2_manifest_segment_map_free(&previous_segments);
  if (status != YAP_V2_OK) {
    runtime_close(runtime);
    free(runtime);
    return status;
  }
  *output = runtime;
  return YAP_V2_OK;
}

YAP_V2_SEARCH_GENERATION *YAP_V2_generation_acquire(YAP_V2_GENERATION_STORE *state) {
  YAP_V2_SEARCH_GENERATION *current;
  pthread_mutex_lock(&state->lock);
  current = state->current;
  runtime_retain(current);
  pthread_mutex_unlock(&state->lock);
  return current;
}

static void runtime_copy_observability(YAP_V2_SEARCH_GENERATION *candidate,
                                       YAP_V2_SEARCH_GENERATION *previous) {
  if (candidate == NULL || previous == NULL) return;
  pthread_mutex_lock(&previous->ann_stats_lock);
  candidate->ann_stats = previous->ann_stats;
  candidate->ann_rebuilds = previous->ann_rebuilds;
  candidate->ann_rebuild_failures = previous->ann_rebuild_failures;
  pthread_mutex_unlock(&previous->ann_stats_lock);
}

static int runtime_state_publish_replacement(YAP_V2_GENERATION_STORE *state,
                                             YAP_V2_SEARCH_GENERATION *expected,
                                             YAP_V2_SEARCH_GENERATION **candidate) {
  YAP_V2_SEARCH_GENERATION *published_previous = NULL;
  int status = YAP_V2_CONFLICT;
  if (state == NULL || expected == NULL || candidate == NULL || *candidate == NULL)
    return YAP_V2_INVALID_ARGUMENT;
  pthread_mutex_lock(&state->lock);
  if (state->current == expected) {
    published_previous = state->current;
    state->current = *candidate;
    *candidate = NULL;
    status = YAP_V2_OK;
  }
  pthread_mutex_unlock(&state->lock);
  YAP_V2_generation_release(published_previous);
  return status;
}

static int runtime_manifest_relation(const YAP_V2_SEARCH_GENERATION *current,
                                     const char *index_dir, int *changed) {
  YAP_V2_MANIFEST manifest;
  char manifest_path[4096];
  size_t i;
  int status;
  if (current == NULL || index_dir == NULL || changed == NULL)
    return YAP_V2_INVALID_ARGUMENT;
  *changed = 0;
  YAP_V2_manifest_init(&manifest);
  if (path_join(manifest_path, sizeof(manifest_path), index_dir,
                "manifest.yap2") != 0)
    return YAP_V2_INVALID_ARGUMENT;
  status = YAP_V2_manifest_load_for_config(manifest_path, &current->config,
                                           &manifest);
  if (status != YAP_V2_OK) goto done;
  if (manifest.generation < current->manifest.generation) {
    status = YAP_V2_CONFLICT;
    goto done;
  }
  if (manifest.generation > current->manifest.generation) {
    *changed = 1;
    goto done;
  }
  if (manifest.segment_count != current->manifest.segment_count) {
    status = YAP_V2_CONFLICT;
    goto done;
  }
  for (i = 0U; i < manifest.segment_count; i++) {
    if (!YAP_V2_segment_descriptor_equal(&manifest.segments[i],
                                         &current->manifest.segments[i])) {
      status = YAP_V2_CONFLICT;
      break;
    }
  }
done:
  YAP_V2_manifest_free(&manifest);
  return status;
}

int YAP_V2_generation_store_reload(YAP_V2_GENERATION_STORE *state) {
  YAP_V2_SEARCH_GENERATION *previous, *candidate = NULL;
  int changed = 0;
  int status;
  previous = YAP_V2_generation_acquire(state);
  if (previous == NULL) return YAP_V2_CONFLICT;
  status = runtime_manifest_relation(previous, state->index_dir, &changed);
  if (status != YAP_V2_OK || !changed) {
    YAP_V2_generation_release(previous);
    return status;
  }
  status = runtime_allocate_candidate(previous, state->index_dir, NULL,
                                      &candidate);
  if (status != YAP_V2_OK) {
    YAP_V2_generation_release(previous);
    return status;
  }
  if (candidate->manifest.generation <= previous->manifest.generation) {
    YAP_V2_generation_release(candidate);
    YAP_V2_generation_release(previous);
    return YAP_V2_CONFLICT;
  }
  runtime_copy_observability(candidate, previous);
  status = runtime_state_publish_replacement(state, previous, &candidate);
  YAP_V2_generation_release(candidate);
  YAP_V2_generation_release(previous);
  return status;
}

int YAP_V2_generation_store_open(const char *index_dir, YAP_V2_GENERATION_STORE **output) {
  YAP_V2_GENERATION_STORE *store;
  int status;
  if (index_dir == NULL || output == NULL) return YAP_V2_INVALID_ARGUMENT;
  *output = NULL;
  store = calloc(1U, sizeof(*store));
  if (store == NULL) return YAP_V2_ALLOCATION_FAILED;
  if (pthread_mutex_init(&store->lock, NULL) != 0) {
    free(store);
    return YAP_V2_IO_ERROR;
  }
  store->index_dir = index_dir;
  status = YAP_V2_generation_open(index_dir, &store->current);
  if (status != YAP_V2_OK) {
    pthread_mutex_destroy(&store->lock);
    free(store);
    return status;
  }
  *output = store;
  return YAP_V2_OK;
}

void YAP_V2_generation_store_close(YAP_V2_GENERATION_STORE *store) {
  if (store == NULL) return;
  YAP_V2_generation_release(store->current);
  pthread_mutex_destroy(&store->lock);
  free(store);
}

const YAP_V2_CONFIG *YAP_V2_generation_config(const YAP_V2_SEARCH_GENERATION *generation) {
  return &generation->config;
}

const YAP_V2_SEARCH_SNAPSHOT *YAP_V2_generation_snapshot(const YAP_V2_SEARCH_GENERATION *generation) {
  return generation->snapshot;
}

int YAP_V2_generation_search(YAP_V2_SEARCH_GENERATION *generation,
                             const YAP_V2_QUERY_REQUEST *request, YAP_V2_QUERY_HIT *hits,
                             size_t capacity, size_t *hit_count) {
  int use_ann = generation->config.vector_metric != YAP_V2_VECTOR_DISABLED;
  YAP_V2_QUERY_STATS stats = {0};
  int status = YAP_V2_query_execute_with_ann(
    generation->snapshot, generation->query, generation->count, &generation->corpus_stats,
    use_ann ? &generation->ann_resource->corpus : NULL, use_ann ? &generation->ann_plan : NULL,
    request, hits, capacity, hit_count, &stats);
  runtime_record_ann_stats(generation, &stats);
  return status;
}

void YAP_V2_generation_observe(YAP_V2_SEARCH_GENERATION *current,
                               YAP_V2_OPERATIONAL_STATE *operational) {
  operational->ready = current != NULL;
  if (current != NULL) {
    operational->generation = current->manifest.generation;
    operational->segment_count = current->manifest.segment_count;
    operational->embedding_configured =
      current->config.vector_metric != YAP_V2_VECTOR_DISABLED;
    operational->embedding_dimensions = current->config.vector_dimensions;
    memcpy(operational->embedding_model_id, current->config.vector_model_id,
           strlen(current->config.vector_model_id) + 1U);
    operational->ann_base_generation = current->ann_resource->corpus.generation;
    operational->ann_base_vectors = current->ann_resource->corpus.vector_count;
    operational->ann_delta_segments = current->ann_plan.delta_segment_count;
    operational->ann_missing_base_segments = current->ann_plan.missing_base_segment_count;
    pthread_mutex_lock(&current->ann_stats_lock);
    operational->ann_base_search_calls = current->ann_stats.base_search_calls;
    operational->ann_delta_search_calls = current->ann_stats.delta_search_calls;
    operational->ann_retry_search_calls = current->ann_stats.retry_search_calls;
    operational->ann_candidates_examined = current->ann_stats.candidates_examined;
    operational->ann_candidates_rejected = current->ann_stats.candidates_rejected;
    operational->ann_rebuilds = current->ann_rebuilds;
    operational->ann_rebuild_failures = current->ann_rebuild_failures;
    pthread_mutex_unlock(&current->ann_stats_lock);
  }
}

int YAP_V2_generation_store_maintain_ann(YAP_V2_GENERATION_STORE *state) {
  YAP_V2_SEARCH_GENERATION *base = NULL, *replacement = NULL;
  ANN_RESOURCE *replacement_ann = NULL;
  int status = YAP_V2_OK, needed = 0;
  base = YAP_V2_generation_acquire(state);
  if (base != NULL && base->config.vector_metric != YAP_V2_VECTOR_DISABLED &&
      (base->ann_plan.delta_segment_count > YAP_V2_ANN_MAX_DELTA_SEGMENTS ||
       base->ann_plan.missing_base_segment_count > 0U)) {
    needed = 1;
    status = ann_resource_create(&replacement_ann);
    if (status == YAP_V2_OK)
      status = runtime_build_ann_corpus(base, &replacement_ann->corpus);
  }
  if (!needed) {
    YAP_V2_generation_release(base);
    return YAP_V2_OK;
  }
  if (status != YAP_V2_OK) {
    pthread_mutex_lock(&base->ann_stats_lock);
    base->ann_rebuild_failures = saturated_add_u64(
      base->ann_rebuild_failures, 1U);
    pthread_mutex_unlock(&base->ann_stats_lock);
    goto done;
  }
  if (replacement_ann->corpus.vector_count > 0U)
    (void)YAP_V2_ann_corpus_save_cache(state->index_dir,
                                       &replacement_ann->corpus);
  status = runtime_allocate_candidate(base, state->index_dir, replacement_ann,
                                      &replacement);
  if (status == YAP_V2_OK &&
      replacement->manifest.generation != base->manifest.generation)
    status = YAP_V2_CONFLICT;
  if (status == YAP_V2_OK) {
    runtime_copy_observability(replacement, base);
    pthread_mutex_lock(&replacement->ann_stats_lock);
    replacement->ann_rebuilds = saturated_add_u64(
      replacement->ann_rebuilds, 1U);
    pthread_mutex_unlock(&replacement->ann_stats_lock);
    status = runtime_state_publish_replacement(state, base, &replacement);
  }
  if (status != YAP_V2_OK) {
    pthread_mutex_lock(&base->ann_stats_lock);
    base->ann_rebuild_failures = saturated_add_u64(
      base->ann_rebuild_failures, 1U);
    pthread_mutex_unlock(&base->ann_stats_lock);
  }
done:
  YAP_V2_generation_release(replacement);
  ann_resource_release(replacement_ann);
  YAP_V2_generation_release(base);
  return status;
}
