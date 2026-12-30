#ifndef VIDEOROLL_BILIBILI_RECOMMEND_TRUSTED_H
#define VIDEOROLL_BILIBILI_RECOMMEND_TRUSTED_H
#include "videoroll/db.h"
#include <stdatomic.h>
typedef struct vr_model_usage_queue vr_model_usage_queue;
/* Pure typed input, no credentials, provider or side effects. */
int vr_bili_recommend_request_preflight(const char *,size_t,bool *,vr_error *);
/* Authenticated V1 route, invoked from a bounded HTTP worker. On 200 the
 * caller owns the JSON response, including the original AI soft failures. */
int vr_bili_recommend_v1(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,
    char **response,bool *plain_error,vr_error *error);
/* Production source requires an independent ingress/worker gate. Exact fixed trusted endpoint
 * and public IPv4 pins are separately supplied/qualified in a future build.
 * Normal target returns 501 before input, DB, credential or socket access. */
int vr_bili_recommend_trusted(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,const atomic_bool *stopping,
    char **response,bool *plain_error,vr_error *error);
/* Absolute CLOCK_MONOTONIC ms; first-hop worker owns both cancellation
 * flags, DB/config lifetime, and result until completion. Requires dedicated fixed-ID interruptible read-only DB lease;
 * fixed transport gates remain mandatory. No synchronous usage write. */
int vr_bili_recommend_owned_deadline(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,
    char **response,bool *plain_error,vr_error *error);
/* Optional private startup-owned accounting queue, retained by the
 * listener owner through the call. Only typed actual terminal usage is
 * submitted best effort; no blocking SQL, no callback, no new authority.
 * NULL queue retains explicit omitted-accounting compatibility. */
int vr_bili_recommend_owned_deadline_with_usage(vr_db_pool *db,const char *body,size_t length,
    const atomic_bool *cancel,const atomic_bool *stopping,int64_t deadline_ms,
    vr_model_usage_queue *usage,char **response,bool *plain_error,vr_error *error);
#endif
