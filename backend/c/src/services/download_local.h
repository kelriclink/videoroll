#ifndef VR_DOWNLOAD_LOCAL_H
#define VR_DOWNLOAD_LOCAL_H

#include "videoroll/download_runtime.h"
#include <signal.h>

/* Aliases j, w, t and a refer to the exact job, workflow, task and newest raw. */
#define VR_LOCAL_DOWNLOAD_SCOPE \
        " w.task_id=t.id AND t.source_type='local' AND t.status IN ('created','ingested','downloaded')" \
        " AND t.stopped_status IS NULL AND NOT (w.configuration ? 'source_recovery')" \
        " AND NOT COALESCE(w.configuration->'manual_download_only'='true'::jsonb,false)" \
        " AND NOT COALESCE(w.configuration->'manual_download_enqueued'='true'::jsonb,false)" \
        " AND j.operation_key='vr2:'||w.id::text||':download:'||j.generation::text" \
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation)" \
        " AND NOT EXISTS(SELECT 1 FROM operation_inbox n WHERE n.operation_key='vr2:'||w.id::text||':subtitle:'||j.generation::text)" \
        " AND a.size_bytes>0 AND a.sha256 COLLATE \"C\" ~ '^[A-Fa-f0-9]{64}$' AND octet_length(a.storage_key)<=1024" \
        " AND a.storage_key COLLATE \"C\" ~ ('^v2/raw/'||t.id::text||'(/[A-Za-z0-9_-][A-Za-z0-9_.-]*)+$')" \
        " AND NOT EXISTS(SELECT 1 FROM storage_objects o WHERE o.storage_key=a.storage_key" \
        " AND (o.state<>'live' OR o.size_bytes<>a.size_bytes OR" \
        " lower(o.checksum_sha256) IS DISTINCT FROM lower(a.sha256)))" \
        " AND (SELECT count(*) FROM assets x WHERE x.storage_key=a.storage_key)=1"

/* Only the local resident requests this additional proof from the claim. */
typedef struct {
    const volatile sig_atomic_t *stop;
    char id[37], key[1025], sha[65], size[21];
} vr_local_raw;

bool vr_download_claim_local(vr_db_pool *database, unsigned int seconds, vr_local_raw *raw,
                             vr_download_job_lease *lease, bool *claimed, vr_error *error);

#endif
