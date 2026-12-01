#ifndef YAPPO_SEARCH_GENERATION_V2_H
#define YAPPO_SEARCH_GENERATION_V2_H

#include "query/yappo_query_v2.h"
#include "server/yappo_observability_v2.h"

typedef struct YAP_V2_SEARCH_GENERATION YAP_V2_SEARCH_GENERATION;
typedef struct YAP_V2_GENERATION_STORE YAP_V2_GENERATION_STORE;

/* index_dir must outlive the store. Serialize reload/maintenance with index updates. */
int YAP_V2_generation_store_open(const char *index_dir, YAP_V2_GENERATION_STORE **output);
void YAP_V2_generation_store_close(YAP_V2_GENERATION_STORE *store);
int YAP_V2_generation_store_reload(YAP_V2_GENERATION_STORE *store);
int YAP_V2_generation_store_maintain_ann(YAP_V2_GENERATION_STORE *store);

/* Open or acquire an owned reference. Returned views and hits borrow this generation. */
int YAP_V2_generation_open(const char *index_dir, YAP_V2_SEARCH_GENERATION **output);
YAP_V2_SEARCH_GENERATION *YAP_V2_generation_acquire(YAP_V2_GENERATION_STORE *store);
void YAP_V2_generation_release(YAP_V2_SEARCH_GENERATION *generation);
const YAP_V2_CONFIG *YAP_V2_generation_config(const YAP_V2_SEARCH_GENERATION *generation);
const YAP_V2_SEARCH_SNAPSHOT *YAP_V2_generation_snapshot(const YAP_V2_SEARCH_GENERATION *generation);
int YAP_V2_generation_search(YAP_V2_SEARCH_GENERATION *generation,
                             const YAP_V2_QUERY_REQUEST *request, YAP_V2_QUERY_HIT *hits,
                             size_t capacity, size_t *hit_count);
void YAP_V2_generation_observe(YAP_V2_SEARCH_GENERATION *generation,
                               YAP_V2_OPERATIONAL_STATE *operational);

#endif
