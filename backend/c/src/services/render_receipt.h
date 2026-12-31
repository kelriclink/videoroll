#ifndef VIDEO_ROLL_RENDER_RECEIPT_H
#define VIDEO_ROLL_RENDER_RECEIPT_H

#include "videoroll/db.h"
#include <sys/stat.h>

/* Common admission for a *new* external write, not an idempotent read.
 * j=operation_inbox, w=pipeline_runs, t=tasks. A parallel P2 may finish
 * beside P1, but post-publication P2 owns only the dubbing cursor. */
#define VR_RENDER_CURRENT_PARENT \
    " AND w.generation=j.generation AND w.state='running' AND t.runtime_owner='rust'" \
    " AND t.stopped_status IS NULL AND t.status NOT IN ('canceled','failed')" \
    " AND NOT EXISTS(SELECT FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation)" \
    " AND ((NOT (w.request_json ? 'post_publish_p2') AND t.status NOT IN ('publishing','published')" \
    " AND (w.current_stage=j.stage OR (j.stage='dubbing' AND w.current_stage IN ('render','publish')" \
    " AND (w.request_json->'parallel_echo'='true'::jsonb OR w.request_json->'parallel_youdub'='true'::jsonb))))" \
    " OR (j.stage='dubbing' AND w.current_stage='dubbing' AND t.status='published'" \
    " AND jsonb_typeof(w.request_json->'post_publish_p2')='string'))"

/* Parents are already locked in task -> workflow order. Recheck the
 * relationship and current generation as we acquire the operation lock. */
#define VR_RENDER_JOB_PARENT \
    " FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id AND w.engine='rust-v2'" \
    " JOIN tasks t ON t.id=w.task_id AND t.id=j.task_id" \
    " WHERE j.id=$1::uuid AND j.task_id=$2::uuid AND j.workflow_id=$3::uuid AND j.runtime_engine='rust-v2'"

typedef struct {
    const char *id;
    const char *job_id;
    const char *task_id;
    const char *workflow_id;
    const char *mode;
    const char *asset_id;
    const char *render_spec;
    const char *output_json;
} vr_render_receipt;

typedef struct {
    char key[2048];
    char sha256[65];
    uint64_t size;
    struct stat identity;
} vr_receipt_asset;

bool vr_artifact_verify_for_settlement(vr_db_pool *database, const char *root,
                                       const vr_render_receipt *receipt,
                                       const char *noop_key, bool registering,
                                       vr_receipt_asset *asset);
bool vr_receipt_asset_unchanged(const char *root, const vr_receipt_asset *asset);
int vr_render_replay_completed(vr_db_pool *database, const char *storage_root,
                               const vr_render_receipt *receipt);
bool vr_render_settle_failed(vr_db_pool *database, const char *job_id,
                             const char *execution_id, const char *error,
                             size_t error_length, int *status);

#endif
