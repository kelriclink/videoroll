#ifndef VIDEOROLL_PUBLISH_REVIEW_MODEL_RUNTIME_H
#define VIDEOROLL_PUBLISH_REVIEW_MODEL_RUNTIME_H
#include "videoroll/publish_review.h"
#include "videoroll/publish_review_model_core.h"
#include "videoroll/publish_review_social_draft.h"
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
/* No constructor exists: only future independently qualified ingress/
 * work ownership may mint this private authority. No callback, context,
 * host or token. Hard-off even with configured compile gates absent the
 * unique unexported authority identity. */
bool vr_review_trusted_authority_is_valid(const vr_review_trusted_authority *authority);
int vr_review_model_run_trusted(vr_db_pool *db,const char *task,
    vr_review_text title,vr_review_text summary,vr_review_text subtitle,vr_review_text rules,
    const vr_review_trusted_authority *authority,const atomic_bool *cancel,char **report,vr_error *error);
int vr_review_model_run_fixture(vr_db_pool *db,const char *task,
    vr_review_text title,vr_review_text summary,vr_review_text subtitle,vr_review_text rules,
    const vr_review_fixture_context *,const atomic_bool *,char **report,vr_error *);
#endif
