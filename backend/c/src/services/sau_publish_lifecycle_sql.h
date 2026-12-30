/* Exact Rust pending/ready/terminal acknowledgement SQL predicates. */
#define VR_SAU_PENDING_FENCE \
    "e.task_name='social_publisher.process_job' AND e.event_type='publish.dispatch' " \
    "AND e.aggregate_type='publish_job' AND e.aggregate_id=j.id::text " \
    "AND e.operation_key='publish-job:'||j.id::text " \
    "AND e.args_json->'args'=jsonb_build_array(j.id::text) " \
    "AND COALESCE(e.args_json->'kwargs','{}'::jsonb)='{}'::jsonb " \
    "AND e.status='native_pending' AND e.attempt_count=0 " \
    "AND e.lease_owner IS NULL AND e.lease_until IS NULL AND e.delivered_at IS NULL " \
    "AND i.runtime_engine='rust-sau-publish' AND i.status='pending' " \
    "AND i.request_json->>'job_id'=j.id::text AND i.attempt_count=0 " \
    "AND i.lease_owner IS NULL AND i.lease_until IS NULL AND i.lease_token IS NULL " \
    "AND i.started_at IS NULL AND i.finished_at IS NULL AND i.completed_at IS NULL AND i.result_json IS NULL " \
    "AND j.platform::text IN ('douyin','xiaohongshu','kuaishou') " \
    "AND j.lease_owner IS NULL AND j.lease_until IS NULL " \
    "AND NOT EXISTS(SELECT 1 FROM outbox_events dup WHERE dup.operation_key=e.operation_key AND dup.id<>e.id) " \
    "AND ((j.state::text='submitting' AND j.started_at IS NULL AND j.finished_at IS NULL " \
    "AND NOT j.upload_active AND j.upload_progress=0 AND j.response_json IS NULL " \
    "AND COALESCE(j.external_id,'')='' AND COALESCE(j.external_url,'')='' " \
    "AND COALESCE(j.bvid,'')='' AND COALESCE(j.aid,'')='') " \
    "OR (j.state::text IN ('submitted','published','failed','unknown') AND j.finished_at IS NOT NULL)) "
#define VR_SAU_PENDING_READY \
    "AND e.available_at<=now() AND (i.available_at IS NULL OR i.available_at<=now()) " \
    "AND (i.retry_after IS NULL OR i.retry_after<=now()) " \
    "AND NOT EXISTS(SELECT 1 FROM accounts a JOIN operation_inbox login " \
    "ON login.runtime_engine='rust-sau-login' AND login.status IN ('pending','processing') " \
    "AND login.request_json->>'platform'=a.platform::text AND login.request_json->>'account_name'=a.name " \
    "WHERE a.id=j.account_id) "
#define VR_SAU_TERMINAL_ACK_FENCE \
    "e.task_name='social_publisher.process_job' AND e.event_type='publish.dispatch' " \
    "AND e.aggregate_type='publish_job' AND e.aggregate_id=j.id::text " \
    "AND e.operation_key='publish-job:'||j.id::text " \
    "AND e.args_json->'args'=jsonb_build_array(j.id::text) " \
    "AND e.status='native_running' AND e.lease_until<=now() " \
    "AND e.lease_owner LIKE 'rust-sau-publish:%' AND e.delivered_at IS NULL " \
    "AND e.attempt_count>0 AND e.attempt_count=i.attempt_count " \
    "AND j.platform::text IN ('douyin','xiaohongshu','kuaishou') " \
    "AND j.state::text IN ('submitted','published','failed','unknown') " \
    "AND j.finished_at IS NOT NULL AND j.lease_owner IS NULL AND j.lease_until IS NULL AND NOT j.upload_active " \
    "AND i.runtime_engine='rust-sau-publish' AND i.status='completed' " \
    "AND i.request_json->>'job_id'=j.id::text AND i.result_json->>'job_id'=j.id::text " \
    "AND i.result_json->>'status'=j.state::text AND i.completed_at IS NOT NULL " \
    "AND i.lease_owner IS NULL AND i.lease_until IS NULL AND i.lease_token IS NULL " \
    "AND NOT EXISTS(SELECT 1 FROM outbox_events dup WHERE dup.operation_key=e.operation_key AND dup.id<>e.id) "

/* Shared by candidate selection and the locked finalization recheck. A
 * running delivery is never made pending again, even without started_at. */
#define VR_SAU_RUNNING_FENCE \
    "e.task_name='social_publisher.process_job' AND e.event_type='publish.dispatch' " \
    "AND e.aggregate_type='publish_job' AND e.aggregate_id=j.id::text " \
    "AND e.operation_key='publish-job:'||j.id::text AND e.args_json->'args'=jsonb_build_array(j.id::text) " \
    "AND e.status='native_running' AND e.delivered_at IS NULL " \
    "AND j.platform::text IN ('douyin','xiaohongshu','kuaishou') AND j.state::text='submitting' " \
    "AND j.lease_owner=e.lease_owner AND i.lease_owner=e.lease_owner " \
    "AND i.runtime_engine='rust-sau-publish' AND i.status='processing' AND i.lease_token IS NULL " \
    "AND i.completed_at IS NULL AND i.request_json->>'job_id'=j.id::text " \
    "AND COALESCE(j.external_id,'')='' AND COALESCE(j.external_url,'')='' " \
    "AND COALESCE(j.bvid,'')='' AND COALESCE(j.aid,'')='' " \
    "AND NOT EXISTS(SELECT 1 FROM outbox_events dup WHERE dup.operation_key=e.operation_key AND dup.id<>e.id) "
#define VR_SAU_ALL_EXPIRED \
    "j.lease_until<=now() AND e.lease_until<=now() AND i.lease_until<=now() "
