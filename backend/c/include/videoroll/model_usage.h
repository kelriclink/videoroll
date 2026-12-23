#ifndef VIDEOROLL_MODEL_USAGE_H
#define VIDEOROLL_MODEL_USAGE_H
#include "videoroll/db.h"
#include "videoroll/model_client.h"
#include <stdint.h>
#include <stdbool.h>
#include <yyjson.h>

typedef struct {
    int32_t input_tokens,output_tokens,total_tokens;
} vr_model_token_counts;

/* Pure counters and pricing, matching Rust ai_usage. */
vr_model_token_counts vr_model_usage_counts(yyjson_val *usage);
bool vr_model_usage_estimated_cost(yyjson_val *pricing,const char *provider,const char *model,
                                   int32_t input,int32_t output,int64_t *cost);
bool vr_model_usage_reported_cost(yyjson_val *pricing,const char *provider,const char *model,
                                  yyjson_val *usage,uint64_t *cost);

/* One best-effort per-attempt insert. Caller must invoke off HTTP reactor,
 * ignore false without altering model result, and never retry blindly.
 * No pending, local failure, or canceled attempts are accounted currently.
 * No raw prompt, response, credential, URL path/query or error body stored.
 * This callback is dormant until shared model admission is integrated. */
bool vr_model_usage_record(vr_db_pool *database,const char *endpoint,const char *model,
                           const char *operation,const char *task_id,const vr_model_result *result,
                           vr_error *error);
#endif
