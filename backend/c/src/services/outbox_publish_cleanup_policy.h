#ifndef VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_POLICY_H
#define VIDEOROLL_OUTBOX_PUBLISH_CLEANUP_POLICY_H
#include "videoroll/outbox_delivery_guard.h"

/* Exact canonical aggregate join in both the selector and locked recheck. */
#define VR_PUBLISH_CLEANUP_BATCH_JOIN " JOIN publish_batches b ON b.id=CASE WHEN e.aggregate_id COLLATE \"C\"" \
    " ~ '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$' THEN e.aggregate_id::uuid END"

#define VR_CLEANUP_ENVELOPE(task,batch) \
    " (e.event_type='publish.cleanup' AND e.aggregate_type='publish_batch'" \
    " AND e.operation_key='publish-cleanup:'||" batch "::text" \
    " AND e.args_json->'args'=jsonb_build_array(" task "," batch ")" \
    " AND COALESCE(e.args_json->'kwargs','{}'::jsonb)='{}'::jsonb)"

#define VR_BATCH_RECEIPT(clock) \
    " i.runtime_engine='rust-publish-batch' AND i.status='completed'" \
    " AND isfinite(i.completed_at) AND i.completed_at<=" clock " AND i.lease_owner IS NULL" \
    " AND i.lease_until IS NULL AND i.lease_token IS NULL"

#define VR_CLEANUP_RECEIPT(task,batch) \
    " AND EXISTS(SELECT 1 FROM outbox_events original WHERE original.operation_key=i.operation_key" \
    " AND original.id::text=i.request_json->>'outbox_event_id' AND original.status='native_completed'" \
    " AND original.task_name='rust.publish.cleanup' AND original.aggregate_id=" batch "::text" \
    " AND original.args_json->'args'=jsonb_build_array(" task "," batch ")" \
    " AND original.attempt_count=1 AND original.delivered_at=i.completed_at)" \
    " AND (i.result_json->>'status' IN ('superseded','canceled','already_scheduled') OR" \
    " (i.result_json->>'status'='scheduled' AND i.result_json->'task_id'=to_jsonb(" task ")" \
    " AND i.result_json->'publish_batch_id'=to_jsonb(" batch ")" \
    " AND jsonb_typeof(i.result_json->'released_refs')='number'" \
    " AND (i.result_json->>'released_refs') ~ '^[0-9]+$'" \
    " AND EXISTS(SELECT 1 FROM publish_batches WHERE id=" batch " AND cleanup_delivery_version=2" \
    " AND cleanup_enqueued_at=i.completed_at)))"

#define VR_FINISHED_ENVELOPE(task,batch) \
    " (e.aggregate_type='publish_batch' AND e.event_type='workflow.publish.finished'" \
    " AND e.args_json->'args'->>1 IN ('succeeded','failed','partial_failed')" \
    " AND e.args_json->'args'=jsonb_build_array(" batch ",e.args_json->'args'->>1," task ")" \
    " AND e.operation_key='workflow-publish-finished:'||" batch "::text||':'||(e.args_json->'args'->>1)" \
    " AND COALESCE(e.args_json->'kwargs','{}'::jsonb)='{}'::jsonb)"

#define VR_EVENT_REJECTION(envelope) \
    " CASE WHEN " envelope " IS NOT TRUE THEN 'batch event envelope does not match original record'" \
    " WHEN (e.attempt_count=0 AND e.delivered_at IS NULL AND e.lease_owner IS NULL" \
    " AND e.lease_until IS NULL AND e.heartbeat_at IS NULL AND isfinite(e.available_at)" \
    " AND isfinite(e.created_at)) IS NOT TRUE THEN 'existing operation requires reconciliation' END"

/* Eligibility at the delivery boundary. A consumable event can still be
 * deferred by the locked business checks (e.g. active media references). */
#define VR_BATCH_DISPOSITION \
    " COALESCE((SELECT CASE WHEN t.runtime_owner IS DISTINCT FROM 'rust' OR" \
    " (" VR_DELIVERY_ADMISSIBLE ") IS NOT TRUE OR EXISTS(SELECT 1 FROM app_settings a WHERE a.key=" VR_DELIVERY_INTENT ") OR" \
    " (CASE WHEN e.task_name='rust.publish.cleanup' THEN " VR_EVENT_REJECTION(VR_CLEANUP_ENVELOPE("t.id","b.id")) \
    " ELSE " VR_EVENT_REJECTION(VR_FINISHED_ENVELOPE("t.id","b.id")) " END) IS NOT NULL" \
    " OR (e.task_name='rust.publish.batch_finished' AND b.state NOT IN ('active','succeeded','failed','partial_failed'))" \
    " OR (i.id IS NOT NULL AND (" VR_BATCH_RECEIPT("now()") \
    " AND (e.task_name='rust.publish.batch_finished' OR (true" \
    VR_CLEANUP_RECEIPT("t.id","b.id") \
    " ))) IS NOT TRUE) THEN 'requires_reconciliation'" \
    " WHEN e.available_at>now() OR e.created_at>now() OR EXISTS(SELECT 1 FROM pipeline_runs p" \
    " WHERE p.task_id=t.id AND p.engine<>'rust-v2' AND p.state NOT IN ('succeeded','failed','canceled','completed','superseded'))" \
    " THEN 'native_batch_deferred' ELSE 'native_batch_queue' END" \
    " FROM publish_batches b JOIN tasks t ON t.id=b.task_id WHERE b.id::text=e.aggregate_id),'requires_reconciliation')"

#endif
