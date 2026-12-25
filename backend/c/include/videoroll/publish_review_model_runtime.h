#ifndef VIDEOROLL_PUBLISH_REVIEW_MODEL_RUNTIME_H
#define VIDEOROLL_PUBLISH_REVIEW_MODEL_RUNTIME_H
#include "videoroll/publish_review.h"
#include "videoroll/publish_review_model_core.h"
/* 200 actual aggregate, 502 actual provider/config/protocol unavailable
 * (Rust conservative negative review), 501 unqualified/local hold, 503
 * cancellation, 500 local allocation failure. No adapter is activated by
 * this function. Absent an independently qualified compile gate this
 * returns 501 before any DB/transport work. Caller holds no DB transaction
 * during requests. */
int vr_review_model_run(vr_db_pool *db,const char *task,
    vr_review_text title,vr_review_text summary,vr_review_text subtitle,vr_review_text rules,
    vr_review_transport transport,void *context,const atomic_bool *cancel,
    char **report,vr_error *error);
#endif
