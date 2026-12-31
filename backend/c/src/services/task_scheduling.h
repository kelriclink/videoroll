#ifndef VR_TASK_SCHEDULING_H
#define VR_TASK_SCHEDULING_H

#include "videoroll/consumer_ready.h"
#include "bilibili_native_authority.h"

/* PID visibility is opt-in. A missing monitor is not evidence of zero workers.
 * Only the inference role publishes heartbeats; skip-only never does. */
static const char *local_consumer(const char *root, const char *role) {
    if (!root || *root != '/') return NULL;
    return vr_consumer_ready(root, role) ? "1" : "0";
}

/* Advisory, read-only diagnosis, not authority to claim. w is already limited
 * to the newest generation (including terminal workflows). Never return raw
 * errors, configuration, paths or credentials from this projection. */
static const char task_scheduling_sql[] =
    " LEFT JOIN LATERAL (WITH policy AS (SELECT w.configuration cfg,"
    " COALESCE(CASE WHEN jsonb_typeof(w.configuration#>'{dubbing,enabled}')='boolean'"
    " THEN w.configuration#>'{dubbing,enabled}' END,"
    " CASE WHEN jsonb_typeof(w.configuration->'auto_dub_p2')='boolean' THEN w.configuration->'auto_dub_p2' END,"
    " a.value_json->'auto_dub_p2','false'::jsonb)='true'::jsonb AS p2,"
    " COALESCE(CASE WHEN jsonb_typeof(w.configuration->'auto_publish')='boolean' THEN w.configuration->'auto_publish' END,"
    " a.value_json->'auto_publish') AS publish,"
    " COALESCE(w.configuration->'auto_publish_platforms',a.value_json->'auto_publish_platforms','[]'::jsonb) targets"
    " FROM (VALUES(1)) seed(n) LEFT JOIN app_settings a ON a.key='subtitle.auto_profile' WHERE w.state='running'),"
    " route AS (SELECT policy.*,CASE w.current_stage"
    " WHEN 'download' THEN 'download-worker' WHEN 'subtitle' THEN 'subtitle-worker' WHEN 'render' THEN 'render-worker'"
    " WHEN 'dubbing' THEN CASE WHEN NOT p2 OR EXISTS(SELECT FROM vr2_jobs s WHERE s.workflow_id=w.id"
    " AND s.task_id=task.id AND s.generation=w.generation AND s.stage='subtitle' AND s.state='succeeded'"
    " AND s.result->'no_speech'='true'::jsonb) THEN 'dubbing_skip' ELSE 'youdub' END"
    " WHEN 'publish' THEN CASE WHEN cfg ? 'bilibili_direct_v1' THEN 'bilibili'"
    " WHEN publish='false'::jsonb THEN 'publish_skip' ELSE 'auto_publish' END"
    " WHEN 'cleanup' THEN 'cleanup' END AS consumer FROM policy),"
    " diagnosis AS (SELECT consumer,j.status,j.available_at,j.lease_until,"
    " CASE consumer WHEN 'download-worker' THEN $2::int WHEN 'subtitle-worker' THEN $3::int"
    " WHEN 'render-worker' THEN $4::int WHEN 'dubbing_skip' THEN $5::int"
    " WHEN 'youdub' THEN (SELECT count(*) FROM app_settings WHERE key LIKE 'runtime:dubbing:%'"
    " AND key='runtime:dubbing:'||(value_json->>'worker_id') AND value_json->>'role'='dubbing-worker'"
    " AND value_json->>'state' IN ('idle','busy') AND value_json->>'last_successful_poll_at' IS NOT NULL"
    " AND value_json->>'last_heartbeat_at' IS NOT NULL AND updated_at BETWEEN now()-interval '15 seconds' AND now())"
    " ELSE CASE WHEN consumer IS NULL THEN 0 ELSE $6::int END END AS live,";

static const char task_queue_conditions[] =
    " CASE WHEN j.id IS NULL THEN '当前工作流缺少本阶段作业，无法调度。'"
    " WHEN j.status='running' AND (j.lease_until IS NULL OR j.lease_until<=now()) THEN '运行租约已失效，等待消费者回收作业。'"
    " WHEN j.status='unknown' THEN '上次执行结果未确认，需要人工复核后再继续。'"
    " WHEN j.status NOT IN ('pending','retry') THEN NULL"
    " WHEN task.stopped_status IS NOT NULL THEN '任务已停止，请恢复任务。'"
    " WHEN t.runtime_owner IS DISTINCT FROM 'rust' THEN '任务不属于当前流水线，消费者不能领取。'"
    " WHEN EXISTS(SELECT FROM app_settings WHERE key='workflow.global_pause' AND value_json->'paused'='true'::jsonb)"
    " THEN '工作流已全局暂停，请恢复调度。'"
    " WHEN j.attempt_count>=j.max_attempts THEN '已用尽本阶段的重试次数。'"
    " WHEN j.available_at>now() THEN '尚未到达作业的可领取时间。'"
    " WHEN consumer IS NULL THEN '当前阶段没有对应的消费者。'"
    " WHEN consumer IN ('dubbing_skip','youdub','publish_skip','cleanup','bilibili') AND cfg->'parallel_echo'='true'::jsonb"
    " THEN '当前消费者不支持并行 Index-Echo 配音。'"
    " WHEN consumer IN ('dubbing_skip','publish_skip','cleanup') THEN CASE"
    " WHEN task.status<>'RENDERED' THEN '跳过策略要求任务处于已渲染状态。'"
    " WHEN consumer='dubbing_skip' AND cfg->'parallel_youdub'='true'::jsonb THEN '并行 YouDub 作业不能由普通配音跳过策略领取。'"
    " WHEN consumer IN ('publish_skip','cleanup') AND publish IS DISTINCT FROM 'false'::jsonb THEN '未关闭自动发布，不能跳过发布或清理。'"
    " WHEN consumer IN ('publish_skip','cleanup') AND CASE WHEN jsonb_typeof(targets)='array' THEN jsonb_array_length(targets)>4"
    " OR NOT targets <@ '[\"bilibili\",\"douyin\",\"xiaohongshu\",\"kuaishou\"]'::jsonb ELSE true END"
    " THEN '发布目标列表无效或包含跳过策略不支持的平台。'"
    " WHEN cfg ?| ARRAY['manual_dub_request','manual_dub_operation_key','post_publish_p2','post_publish_auto_append',"
    " 'auto_publish_dubbing_job_id','p1_first','after_render_input','after_render_publish','source_recovery','subtitle_resume_plan',"
    " 'selective_retranslate','historical_adoption','manual_download_only','manual_download_enqueued','bilibili_direct_v1']"
    " THEN '手动、恢复或专用工作流不适用普通跳过策略。'"
    " WHEN j.attempt_count<>0 OR j.external_ticket IS NOT NULL OR j.lease_token IS NOT NULL OR j.started_at IS NOT NULL"
    " OR (j.last_error IS NOT NULL AND NOT (j.stage='publish' AND starts_with(j.last_error,'auto_publish_blocked:')))"
    " OR j.recovery_count<>0 OR j.request_json<>'{}' OR COALESCE(j.result_json,'{}')<>'{}'"
    " OR j.lease_owner IS NOT NULL OR j.lease_until IS NOT NULL OR j.completed_at IS NOT NULL OR j.finished_at IS NOT NULL"
    " OR j.heartbeat_at IS NOT NULL OR j.restart_token IS NOT NULL"
    " OR EXISTS(SELECT FROM workflow_events e WHERE e.job_id=j.id AND (e.kind IN ('job.claimed','job.succeeded','job.awaiting','job.failed_attempt')"
    " OR (consumer='dubbing_skip' AND e.kind='job.local_render_ready')))"
    " OR j.operation_key<>'vr2:'||w.id::text||':'||j.stage||':'||w.generation::text"
    " THEN '跳过策略仅处理未经领取、重试或修改的普通作业。'";

static const char task_media_conditions[] =
    " WHEN consumer='dubbing_skip' AND EXISTS(SELECT FROM operation_inbox x WHERE x.task_id=task.id AND x.id<>j.id"
    " AND x.stage IN ('dubbing','publish')) THEN '存在其他配音或发布作业，不能自动跳过配音。'"
    " WHEN (consumer='publish_skip' AND (j.max_attempts<>1 OR EXISTS(SELECT FROM operation_inbox c WHERE c.workflow_id=w.id AND c.stage='cleanup')))"
    " OR (consumer='cleanup' AND j.max_attempts<>5) THEN '发布或清理作业的重试上限或后续作业不符合跳过策略。'"
    " WHEN NOT EXISTS(SELECT FROM vr2_jobs r WHERE r.workflow_id=w.id AND r.task_id=task.id AND r.generation=w.generation"
    " AND r.stage='render' AND r.state='succeeded' AND r.external_ticket IS NULL) THEN '缺少本代工作流的本地渲染成功记录。'"
    " WHEN consumer<>'dubbing_skip' AND NOT EXISTS(SELECT FROM vr2_jobs d WHERE d.workflow_id=w.id AND d.task_id=task.id"
    " AND d.generation=w.generation AND d.stage='dubbing' AND d.external_ticket IS NULL AND (d.state='succeeded'"
    " OR (d.state='failed' AND cfg->'parallel_youdub'='true'::jsonb))) THEN '配音尚未完成，不满足跳过发布的条件。'"
    " WHEN consumer='cleanup' AND NOT EXISTS(SELECT FROM vr2_jobs p WHERE p.workflow_id=w.id AND p.generation=w.generation"
    " AND p.stage='publish' AND p.state='succeeded' AND p.result->>'skipped'='automatic publishing has no enabled platform targets')"
    " THEN '缺少跳过发布的成功回执，清理消费者不能领取。'"
    " WHEN EXISTS(SELECT FROM render_executions WHERE task_id=task.id) THEN '存在远程渲染记录，不能走本地跳过策略。'"
    " WHEN EXISTS(SELECT FROM publish_jobs WHERE task_id=task.id) OR EXISTS(SELECT FROM publish_batches WHERE task_id=task.id)"
    " THEN '已有发布作业或批次，不能重复跳过。'"
    " WHEN consumer='dubbing_skip' AND (EXISTS(SELECT FROM dubbing_jobs WHERE task_id=task.id) OR EXISTS(SELECT FROM assets"
    " WHERE task_id=task.id AND kind IN ('video_dubbed','dubbing_audio'))) THEN '已有配音作业或成品，不能自动跳过配音。' END"
    " WHEN consumer='youdub' THEN CASE"
    " WHEN cfg->'parallel_youdub' IS DISTINCT FROM 'true'::jsonb OR cfg ? 'post_publish_p2'"
    " THEN 'P2 已启用，但常驻推理消费者仅领取并行 YouDub 作业，不处理发布后配音。'"
    " WHEN COALESCE(cfg#>>'{dubbing,provider}',cfg#>>'{dubbing,tts_provider}','voxcpm2')<>'voxcpm2'"
    " THEN '当前配音消费者仅支持 VoxCPM2。'"
    " WHEN NOT COALESCE((SELECT storage_key LIKE 'v2/subtitles/'||task.id::text||'/%' OR"
    " storage_key LIKE 'v2/sub/'||task.id::text||'/%/subtitle.srt' FROM assets WHERE task_id=task.id"
    " AND kind='subtitle_srt' ORDER BY created_at DESC,id DESC LIMIT 1),false) THEN 'YouDub 缺少可用的本地 SRT 字幕。'"
    " WHEN j.external_ticket IS NOT NULL OR EXISTS(SELECT FROM vr2_dubbing_runs WHERE job_id=j.id)"
    " THEN '已有配音执行记录或外部票据，不能重复领取。' END";

static const char task_publish_conditions[] =
    " WHEN consumer IN ('bilibili','auto_publish') THEN CASE"
    " WHEN consumer='auto_publish' AND j.last_error IN ('auto_publish_blocked:policy','auto_publish_blocked:platform',"
    " 'auto_publish_blocked:license','auto_publish_blocked:metadata','auto_publish_blocked:credential','auto_publish_blocked:review',"
    " 'auto_publish_blocked:media','auto_publish_blocked:history','auto_publish_blocked:dubbing') THEN CASE j.last_error"
    " WHEN 'auto_publish_blocked:policy' THEN '历史任务，自动发布策略待确认。'"
    " WHEN 'auto_publish_blocked:platform' THEN '自动发布目标不受支持或平台未启用，请检查 B 站单平台配置。'"
    " WHEN 'auto_publish_blocked:license' THEN '来源授权未确认，无法自动发布。'"
    " WHEN 'auto_publish_blocked:metadata' THEN '发布元数据不完整，请检查投稿信息。'"
    " WHEN 'auto_publish_blocked:credential' THEN '未找到有效的 B 站账号凭证。'"
    " WHEN 'auto_publish_blocked:review' THEN '自动发布前需要人工审核。'"
    " WHEN 'auto_publish_blocked:media' THEN '缺少可发布的成片。'"
    " WHEN 'auto_publish_blocked:history' THEN '存在历史发布记录，需人工确认以避免重复投稿。'"
    " WHEN 'auto_publish_blocked:dubbing' THEN '配音结果尚未满足自动发布条件。' END"
    " WHEN consumer='auto_publish' AND publish IS DISTINCT FROM 'true'::jsonb THEN '自动发布开关未明确，无法选择发布或跳过策略。'"
    " WHEN targets<>'[\"bilibili\"]'::jsonb THEN '当前发布消费者仅支持单独发布到 B 站，请检查目标平台。'"
    " WHEN task.source_license='unknown' THEN '来源授权未确认，无法发布。'"
    " WHEN EXISTS(SELECT FROM app_settings WHERE key='publish.platforms' AND value_json->'bilibili'='false'::jsonb) THEN 'B 站发布平台已停用。'"
    " WHEN EXISTS(SELECT FROM app_settings WHERE key='bilibili.publish' AND value_json->'ai_activity_enabled'='true'::jsonb) THEN 'B 站原生发布不支持 AI 活动投稿。'"
    " WHEN consumer='auto_publish' AND (t.runtime_origin IS DISTINCT FROM 'youtube_auto' OR cfg->'legacy_auto_runtime_profile' IS DISTINCT FROM 'true'::jsonb)"
    " THEN '自动发布消费者仅支持 YouTube 自动工作流。'"
    " WHEN consumer='auto_publish' AND cfg->'youtube_auto_policy_v1' IS DISTINCT FROM 'true'::jsonb THEN '历史任务，自动发布策略待确认。'"
    " WHEN consumer='bilibili' AND (task.status<>'PUBLISHING' OR"
    " COALESCE(cfg#>>'{bilibili_direct_v1,typeid_mode}','') NOT IN ('meta','bilibili_predict')) THEN 'B 站直发要求发布中状态和有效分区模式。'"
    " WHEN consumer='bilibili' AND (j.attempt_count<>0 OR j.max_attempts<>1 OR j.lease_token IS NOT NULL"
    " OR j.operation_key<>'vr2:'||w.id::text||':publish:'||w.generation::text) THEN 'B 站直发仅允许首次领取原始发布作业。'"
    " WHEN consumer='bilibili' AND (cfg ?| ARRAY['bilibili_auto_job_id','post_publish_p2'] OR cfg->'parallel_youdub'='true'::jsonb)"
    " THEN 'B 站直发不支持并行配音或发布后追加作业。'";

static const char task_bilibili_conditions[] =
    " WHEN consumer='bilibili' AND task.source_type='youtube' AND cfg->'youtube_auto_policy_v1' IS DISTINCT FROM 'true'::jsonb"
    " THEN '历史任务，自动发布策略待确认。'"
    " WHEN consumer='bilibili' AND NOT EXISTS(SELECT FROM publish_jobs p JOIN operation_inbox i ON i.operation_key='publish-job:'||p.id::text"
    " WHERE p.task_id=task.id AND p.id::text=cfg#>>'{bilibili_direct_v1,publish_job_id}' AND p.platform='bilibili'"
    " AND " VR_BILI_DIRECT_SCOPE
#ifdef VR_BILI_SOURCE_SCOPE
    " AND " VR_BILI_SOURCE_SCOPE
#else
    " AND t.source_type::text<>'youtube'"
#endif
    " AND p.state='submitting' AND p.started_at IS NULL AND p.lease_owner='rust-v2' AND p.lease_until>now()"
    " AND i.runtime_engine='python' AND i.status='processing' AND i.lease_owner='rust-v2' AND i.lease_until>now())"
    " THEN 'B 站直发的来源、投稿批次或交接租约未通过校验。' END END reason";

static const char task_scheduling_result[] =
    " FROM route JOIN tasks t ON t.id=task.id LEFT JOIN LATERAL (SELECT * FROM operation_inbox o"
    " WHERE o.workflow_id=w.id AND o.generation=w.generation AND o.task_id=task.id AND o.stage=w.current_stage"
    " AND o.runtime_engine='rust-v2' ORDER BY o.updated_at DESC,o.id DESC LIMIT 1) j ON true)"
    " SELECT jsonb_build_object('current_stage',w.current_stage,'state',CASE WHEN status='running' AND reason IS NOT NULL"
    " THEN 'expired' ELSE COALESCE(status,'missing') END,'consumer',consumer,"
    " 'wait_seconds',CASE WHEN status IN ('pending','retry') AND isfinite(available_at) THEN greatest(0,floor(extract(epoch FROM now()-available_at)))"
    " WHEN status='running' AND lease_until<=now() AND isfinite(lease_until) THEN floor(extract(epoch FROM now()-lease_until)) END,"
    " 'available_consumers',live,"
    " 'blocking_reason',COALESCE(reason,CASE WHEN status IN ('pending','retry') AND live=0 THEN CASE WHEN consumer='youdub'"
    " THEN '最近 15 秒没有可用的 YouDub 推理心跳，仅跳过配音的进程不能执行推理。'"
    " ELSE '未检测到对应的本机消费者，请检查服务进程和 PID 文件。' END END)) AS info FROM diagnosis) sched ON true";

#endif
