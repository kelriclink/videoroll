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
/* Translation rows are validated after decoding. Keep billed tokens even on
 * unusable rows; no provider text or credentials enter the failure detail. */
bool vr_model_translation_usage(vr_db_pool *db,const char *endpoint,const char *model,
    const char *operation,const char *task,const vr_model_result *result,bool valid,vr_error *e);
/* H1 private asynchronous best-effort usage sink. Captures only one
 * actual terminal provider attempt from the trusted transport owner;
 * never captures response bodies, prompts, endpoint paths or credentials.
 * Successful receipt must carry the actual parsed envelope; known error
 * outcomes retain the existing zero-counter policy. The caller must not
 * synthesize a result, capture a retry twice, or re-submit a dropped event. */
typedef struct vr_model_usage_capture vr_model_usage_capture;
typedef struct vr_model_usage_queue vr_model_usage_queue;
bool vr_model_usage_recommend_capture(const char *endpoint,const char *model,
    const char *task_id,const vr_model_result *,vr_model_usage_capture **,vr_error *);
void vr_model_usage_capture_free(vr_model_usage_capture **);
/* Bounded fixed-capacity queue. Pool is a pre-opened dedicated owner
 * supplied outside request execution; no startup authority is minted here.
 * One externally supervised consumer only, never a detached thread. */
bool vr_model_usage_queue_create(vr_db_pool *dedicated,vr_model_usage_queue **,vr_error *);
/* Nonblocking trylock; consumes *capture on success OR explicit drop.
 * A false result never causes workflow failure or a retry. */
bool vr_model_usage_queue_try_enqueue(vr_model_usage_queue *,vr_model_usage_capture **);
typedef enum {
    VR_MODEL_USAGE_DRAIN_EMPTY,VR_MODEL_USAGE_DRAIN_STORED,
    VR_MODEL_USAGE_DRAIN_DROPPED,VR_MODEL_USAGE_DRAIN_BUSY,VR_MODEL_USAGE_DRAIN_STOPPED
} vr_model_usage_drain_result;
/* Consumer-only call, OFF request/reactor. Actual original pricing query
 * and insert may block in legacy libpq. Dequeues once, never retries. */
vr_model_usage_drain_result vr_model_usage_queue_drain_one(vr_model_usage_queue *,vr_error *);
/* Stop is atomic. Owner must exclude producers and join its actual
 * consumer before destroying; destroy refuses an active drain rather
 * than detaching/freeing active state. Queued remainder is dropped. */
void vr_model_usage_queue_stop(vr_model_usage_queue *);
bool vr_model_usage_queue_destroy(vr_model_usage_queue **);
#endif
