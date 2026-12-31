#ifndef VR_BILIBILI_NATIVE_AUTHORITY_H
#define VR_BILIBILI_NATIVE_AUTHORITY_H

/* The physical stage lease distinguishes a C claim from an arbitrary
 * Rust WorkItem token. Compatibility views still use the legacy engine. */
#define VR_BILI_NATIVE_OWNER "c-bilibili-v1"
#define VR_BILI_NATIVE_LEASE_SQL "EXISTS(SELECT 1 FROM operation_inbox bj" \
    " WHERE bj.runtime_engine='rust-v2' AND bj.stage='publish' AND bj.status='running'" \
    " AND bj.lease_owner='" VR_BILI_NATIVE_OWNER "' AND isfinite(bj.lease_until)" \
    " AND bj.lease_until>clock_timestamp() AND bj.lease_token="

/* YouTube is only eligible through a versioned, licensed automatic admission.
 * Keep inherited policy live at both claim and the irreversible wire fence. */
#define VR_BILI_SOURCE_SCOPE \
    "(t.source_type::text<>'youtube' OR (t.runtime_origin='youtube_auto' AND t.origin_kind='auto_youtube'" \
    " AND w.configuration->'youtube_auto_policy_v1'='true'::jsonb AND p.batch_id IS NOT NULL" \
    " AND w.configuration->'legacy_auto_runtime_profile'='true'::jsonb" \
    " AND COALESCE(w.configuration->'auto_publish',(SELECT value_json->'auto_publish' FROM app_settings" \
    " WHERE key='subtitle.auto_profile'))='true'::jsonb AND p.meta_json#>>'{meta,source}'=t.source_url" \
    " AND p.meta_json#>'{meta,copyright}'='2'::jsonb))"

/* No aggregate inference: only the exact, first direct single-target batch
 * admitted by the task action. Aliases t and p are the task and its job. */
#ifdef VR_BILI_PRODUCTION_WORKER
#define VR_BILI_DIRECT_SCOPE \
    "((p.batch_id IS NULL AND t.active_publish_batch_id IS NULL) OR EXISTS(" \
    " SELECT 1 FROM publish_batches b WHERE b.task_id=t.id AND b.id=p.batch_id AND b.id=t.active_publish_batch_id" \
    " AND b.state='active' AND b.finished_at IS NULL AND b.cleanup_enqueued_at IS NULL AND b.cleanup_delivery_version=2" \
    " AND b.outcomes_json='{}'::jsonb AND b.request_json->'platforms'=jsonb_build_array('bilibili'::text)" \
    " AND NOT (b.request_json ?| ARRAY['runtime','auto_parent'])" \
    " AND b.expected_targets=jsonb_build_array(jsonb_build_object('platform','bilibili','account_id',p.account_id," \
    " 'key','bilibili:'||COALESCE(p.account_id::text,'default')))" \
    " AND NOT EXISTS(SELECT 1 FROM publish_batches x WHERE x.task_id=t.id AND x.id<>b.id)" \
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs x WHERE (x.task_id=t.id OR x.batch_id=b.id) AND x.id<>p.id)" \
    " AND NOT EXISTS(SELECT 1 FROM outbox_events x WHERE x.aggregate_type='publish_batch' AND x.aggregate_id=b.id::text)))"
#else
#define VR_BILI_DIRECT_SCOPE "p.batch_id IS NULL"
#endif

#endif
