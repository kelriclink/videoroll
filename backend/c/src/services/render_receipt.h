#ifndef VIDEO_ROLL_RENDER_RECEIPT_H
#define VIDEO_ROLL_RENDER_RECEIPT_H

#include "videoroll/db.h"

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
} vr_render_asset;

bool vr_render_read_output_asset(vr_db_pool *database,
                                 const vr_render_receipt *receipt,
                                 bool require_digest, vr_render_asset *asset);
int vr_render_replay_completed(vr_db_pool *database, const char *storage_root,
                               const vr_render_receipt *receipt);
bool vr_render_settle_failed(vr_db_pool *database, const char *job_id,
                             const char *execution_id, const char *error,
                             size_t error_length, int *status);

#endif
