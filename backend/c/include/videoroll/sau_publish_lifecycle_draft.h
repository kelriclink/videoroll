#ifndef VIDEOROLL_SAU_PUBLISH_LIFECYCLE_DRAFT_H
#define VIDEOROLL_SAU_PUBLISH_LIFECYCLE_DRAFT_H
#include "videoroll/db.h"
#include <stdatomic.h>
/* Default-off synthetic DB-only. No production route, worker, media file,
 * credential, CLI, account/provider contact or execution. */
typedef enum {VR_SAU_DRAFT_HOLD,VR_SAU_DRAFT_EMPTY,VR_SAU_DRAFT_ACKNOWLEDGED,VR_SAU_DRAFT_CLAIMED} vr_sau_draft_claim_result;
typedef struct {
    char task[37],job[37],event[37],account[37],batch[37],platform[12],owner[64],key[64];
    char generation[24];
    bool account_valid;
} vr_sau_draft_work;
typedef enum {
    VR_SAU_DRAFT_BEFORE_ACCOUNT,VR_SAU_DRAFT_BEFORE_MEDIA,VR_SAU_DRAFT_BEFORE_CREDENTIAL,
    VR_SAU_DRAFT_BEFORE_FENCE,VR_SAU_DRAFT_EXPIRED
} vr_sau_draft_outcome;
int vr_sau_publish_admit_draft(vr_db_pool *,bool enabled,const char *marker,const char *platform,
    const char *json,size_t length,const atomic_bool *,char **response,vr_error *);
bool vr_sau_publish_claim_draft(vr_db_pool *,bool enabled,const char *marker,unsigned timeout_seconds,
    const atomic_bool *,vr_sau_draft_claim_result *,vr_sau_draft_work *,vr_error *);
/* Returns SQL-only ownership/typed saved metadata proof, not file proof or
 * authorization to start. No raw meta/secret/media path leaves this API. */
bool vr_sau_publish_media_snapshot_draft(vr_db_pool *,const char *marker,const vr_sau_draft_work *,
    const atomic_bool *,bool *owned,vr_error *);
/* Hard fail-closed browser boundary until descriptor media/credential and
 * execution are independently qualified; never writes started_at. */
bool vr_sau_publish_start_draft(const vr_sau_draft_work *,vr_error *);
bool vr_sau_publish_finish_draft(vr_db_pool *,const char *marker,const vr_sau_draft_work *,vr_sau_draft_outcome,
    const atomic_bool *,vr_error *);
bool vr_sau_publish_recover_ack_draft(vr_db_pool *,const char *marker,const atomic_bool *,size_t *count,vr_error *);
bool vr_sau_publish_recover_expired_draft(vr_db_pool *,const char *marker,const atomic_bool *,size_t *count,vr_error *);
#endif
