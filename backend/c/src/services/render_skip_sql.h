#ifndef VR_RENDER_SKIP_SQL_H
#define VR_RENDER_SKIP_SQL_H

/* r is the successful current-generation vr2_jobs render. Retain the
 * original local/no-history path. Only the exact remote P1 receipt may
 * account for the execution; no live or unrelated work can be skipped.
 * The read-only scheduling projection uses the same predicate without locks. */
#define VR_SKIP_RENDER_EVIDENCE(locks) \
    " AND NOT EXISTS(SELECT FROM render_executions y WHERE (y.task_id=r.task_id OR y.job_id IN (r.id,j.id))" \
    " AND y.id::text IS DISTINCT FROM r.external_ticket)" \
    " AND (r.external_ticket IS NULL OR EXISTS(SELECT FROM render_executions x" \
    " JOIN assets a ON a.task_id=x.task_id AND a.kind='video_final'" \
    " JOIN storage_objects o ON o.storage_key=a.storage_key AND o.state='live'" \
    " AND o.size_bytes=a.size_bytes AND o.checksum_sha256=a.sha256" \
    " JOIN storage_object_refs b ON b.storage_key=a.storage_key AND b.owner_type='workflow'" \
    " AND b.owner_id=x.workflow_id AND b.role='video_final'" \
    " WHERE x.job_id=r.id AND x.task_id=r.task_id AND x.workflow_id=r.workflow_id AND x.id::text=r.external_ticket" \
    " AND x.runtime_engine='rust-v2' AND x.state='completed' AND x.lease_until IS NULL" \
    " AND a.size_bytes>0 AND length(a.sha256)=64 AND x.output_json=r.result" \
    " AND r.result=jsonb_build_object('remote_execution_id',x.id,'asset_id',x.uploaded_asset_id," \
    " 'storage_key',a.storage_key,'mode',x.mode,'remote_completed',true)" \
    " AND ((x.mode IN ('burn_in','soft_sub') AND x.uploaded_asset_id=a.id) OR" \
    " (x.mode='noop' AND x.uploaded_asset_id IS NULL AND a.storage_key=x.render_spec#>>'{request,input_key}'))" \
    locks "))"

#endif
