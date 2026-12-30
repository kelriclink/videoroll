#ifndef VR_PUBLISH_REVIEW_MODEL_RUNTIME_PRIVATE_H
#define VR_PUBLISH_REVIEW_MODEL_RUNTIME_PRIVATE_H

#include "videoroll/publish_review_model_runtime.h"

int vr_review_model_run_v1(vr_db_pool *db,const char *task,
    vr_review_text title,vr_review_text summary,vr_review_text subtitle,vr_review_text rules,
    const atomic_bool *cancel,char **report,vr_error *error);
#endif
