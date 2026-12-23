#ifndef VIDEOROLL_NATIVE_SUBTITLE_LEASE_H
#define VIDEOROLL_NATIVE_SUBTITLE_LEASE_H
#include "videoroll/db.h"
typedef struct {
    char job_id[37], workflow_id[37], task_id[37], lease_token[37];
    int32_t attempts, max_attempts, generation;
} vr_native_subtitle_lease;
/* Explicit single-stage scope only. No dispatch, media or auto-start. */
bool vr_native_subtitle_claim(vr_db_pool *db,const char *task,const char *workflow,
    unsigned seconds,vr_native_subtitle_lease *lease,bool *claimed,vr_error *error);
bool vr_native_subtitle_heartbeat(vr_db_pool *db,const char *job,const char *token,
    unsigned seconds,bool *held,vr_error *error);
#endif
