#ifndef VIDEOROLL_DOWNLOAD_QUEUE_H
#define VIDEOROLL_DOWNLOAD_QUEUE_H

#include "videoroll/download_runtime.h"

/* Shared by admission and the final-attempt recheck under row locks.
 * Manual downloads without the enqueue flag belong to the HTTP handler. */
#define VR_DOWNLOAD_RESIDENT_SCOPE \
    "(j.stage='download' AND w.task_id=j.task_id" \
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=j.task_id AND newer.generation>w.generation)" \
    " AND NOT EXISTS(SELECT 1 FROM operation_inbox op WHERE op.operation_key='youtube-download:'||j.task_id::text" \
    " AND (op.status NOT IN ('completed','succeeded','failed','canceled') OR op.lease_owner IS NOT NULL OR op.lease_until IS NOT NULL))" \
    " AND (" \
    " (NOT (w.configuration ? 'source_recovery')" \
    " AND NOT COALESCE(w.configuration->'manual_download_only'='true'::jsonb,false))" \
    " OR (t.source_type='youtube' AND t.source_url IS NOT NULL AND t.stopped_status IS NULL" \
    " AND t.status NOT IN ('published','publishing')" \
    " AND ((NOT (w.configuration ? 'source_recovery') AND w.configuration->'manual_download_only'='true'::jsonb" \
    " AND w.configuration->'manual_download_enqueued'='true'::jsonb)" \
    " OR (t.source_license<>'unknown' AND jsonb_typeof(w.configuration->'source_recovery')='object'" \
    " AND w.configuration->'source_recovery'->>'asset_id' ~ '^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$'" \
    " AND w.configuration->'source_recovery'->>'storage_key' LIKE 'v2/raw/'||j.task_id::text||'/%'" \
    " AND w.configuration->'source_recovery'->>'sha256' ~ '^[0-9a-f]{64}$'" \
    " AND jsonb_typeof(w.configuration->'source_recovery'->'size_bytes')='number'" \
    " AND w.configuration->'source_recovery'->>'size_bytes' ~ '^[1-9][0-9]*$'" \
    " AND w.configuration->'source_recovery'->>'video_id' ~ '^[A-Za-z0-9_-]{11}$'" \
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=j.task_id)" \
    " AND NOT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=j.task_id))))))"

typedef enum {
    VR_QUEUE_ORDINARY,
    VR_QUEUE_MANUAL,
    VR_QUEUE_RECOVERY
} vr_download_queue_kind;

/* The claim owns the transaction. Prepare may create the scoped workflow
 * only on that transaction, and must not commit or run the downloader. */
typedef bool (*vr_download_prepare_manual)(vr_db_transaction *transaction,
    const char *task_id, const void *context, char workflow_id[37], vr_error *error);

bool vr_download_start_manual(vr_db_pool *database, const char *task_id,
    unsigned int lease_seconds, vr_download_prepare_manual prepare, const void *context,
    vr_download_job_lease *lease, bool *claimed, vr_error *error);

bool vr_download_claim_resident(vr_db_pool *database, unsigned int lease_seconds,
                                vr_download_job_lease *lease, vr_download_queue_kind *kind,
                                bool *claimed, vr_error *error);

#endif
