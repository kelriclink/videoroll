//! V1-shaped subtitle task queue, backed by *real* persistent PostgreSQL
//! execution leases. Combines Python's legacy queue candidates and native V2
//! jobs; never derives a running task merely from Task.status.
//!
//! Python source: subtitle_service/main.py _download_queue_settings,
//! _read_task_queue and youtube_ingest/download_dispatch.py.
//! In V2, broker observability is PostgreSQL, not Celery/Redis Kombu.
use crate::{AppError, AppResult, api::AppState};
use axum::{
    Json, Router,
    extract::{Query, State},
    routing::get,
};
use chrono::{DateTime, Utc};
use serde::Deserialize;
use serde_json::{Value, json};
use sqlx::Row;
use uuid::Uuid;

const DOWNLOAD_KEY: &str = "workflow.youtube_download_concurrency";
fn bad(s: &str) -> AppError {
    AppError::Invalid(s.into())
}
fn visible_stage_error(live: bool, previous_error: Option<String>) -> Option<String> {
    if live { None } else { previous_error }
}
fn write_enabled() -> bool {
    matches!(
        std::env::var("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES")
            .ok()
            .as_deref(),
        Some("true" | "1")
    )
}
pub(crate) fn read_concurrency(data: &Value) -> i64 {
    // Python's read_download_concurrency defaults to 2 when setting is absent,
    // malformed, or non-numeric; values are clamped between 1 and 16.
    let requested = data.get("max_concurrent");
    let requested = match requested {
        Some(Value::String(s)) => s.parse::<i64>().ok(),
        Some(Value::Number(n)) => n.as_i64(),
        _ => None,
    };
    requested.unwrap_or(2).clamp(1, 16)
}
pub(crate) async fn settings_snapshot(state: &AppState) -> AppResult<Value> {
    let saved: Option<Value> =
        sqlx::query_scalar("SELECT value_json FROM app_settings WHERE key=$1")
            .bind(DOWNLOAD_KEY)
            .fetch_optional(&state.db.pool)
            .await?;
    let concurrency = read_concurrency(&saved.unwrap_or(Value::Null));

    // Do not confuse a pending download inbox record with a live lease.
    let activity=sqlx::query(r#"
      SELECT
        COUNT(*) FILTER (WHERE status='processing' AND lease_until>now())::BIGINT AS active,
        COUNT(*) FILTER (WHERE status='pending'
                 OR (status='processing' AND (lease_until IS NULL OR lease_until<=now())))::BIGINT AS pending
      FROM operation_inbox WHERE operation_key LIKE 'youtube-download:%'
    "#).fetch_one(&state.db.pool).await?;
    let legacy_active: i64 = activity.try_get("active")?;
    let legacy_pending: i64 = activity.try_get("pending")?;

    // Native jobs use the original inbox via the V2 view. Match the
    // scheduler's ownership, generation, current stage and retry budget.
    let own=sqlx::query(r#"
      SELECT COUNT(*) FILTER (WHERE j.state='running' AND j.lease_until>now())::BIGINT AS active,
        COUNT(*) FILTER (WHERE j.attempts<j.max_attempts AND (j.state='pending' OR
          (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=now()))))::BIGINT AS pending
      FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
      JOIN tasks t ON t.id=j.task_id
      WHERE j.stage='download' AND w.state='running'
        AND t.runtime_owner='rust' AND t.status::text<>'canceled'
        AND w.current_stage=j.stage AND w.generation=j.generation
        AND j.state IN ('pending','running')
    "#).fetch_one(&state.db.pool).await?;
    let v2_active: i64 = own.try_get("active")?;
    let v2_pending: i64 = own.try_get("pending")?;
    // The native API remains native even when no job is queued.
    let pause = crate::scheduler::Scheduler::queue_pause_info(&state.db).await?;
    Ok(json!({
        "scheduler":"rust-v2",
        "paused":pause["paused"]==true,
        "pause_info":pause,
        "dubbing_slots":std::env::var("VIDEOROLL_V2_DUBBING_SLOTS").ok().and_then(|v|v.parse::<i64>().ok()).unwrap_or(1).clamp(1,2),
        "dubbing_cpu_extra":crate::media::dubbing::cpu_extra_slots(),
        "subtitle_worker_slots":state.config.worker_count,
        "download_concurrency":concurrency,
        "active_downloads":legacy_active+v2_active,
        "pending_downloads":legacy_pending+v2_pending
    }))
}
#[derive(Deserialize)]
struct DownloadUpdate {
    max_concurrent: i64,
}
async fn queue_settings_put(
    State(state): State<AppState>,
    Json(payload): Json<DownloadUpdate>,
) -> AppResult<Json<Value>> {
    if !write_enabled() {
        return Err(AppError::Conflict(
            "V1 download queue settings writes disabled".into(),
        ));
    }
    if !(1..=16).contains(&payload.max_concurrent) {
        return Err(bad("simultaneous downloads must be 1..16"));
    }
    sqlx::query(
        "INSERT INTO app_settings(key,value_json,version) VALUES($1,$2,1)
         ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,
         updated_at=now()",
    )
    .bind(DOWNLOAD_KEY)
    .bind(json!({"max_concurrent":payload.max_concurrent}))
    .execute(&state.db.pool)
    .await?;
    Ok(Json(settings_snapshot(&state).await?))
}
#[derive(Debug, Deserialize)]
struct QueueQuery {
    limit: Option<i64>,
}
fn task_limit(v: Option<i64>) -> i64 {
    // Python: int(v or 200), clamp 1..2000
    match v {
        None | Some(0) => 200,
        Some(n) => n.clamp(1, 2000),
    }
}
fn secs_since(since: DateTime<Utc>, now: DateTime<Utc>) -> i64 {
    (now - since).num_seconds().max(0)
}
async fn queue_get(
    State(state): State<AppState>,
    Query(q): Query<QueueQuery>,
) -> AppResult<Json<Value>> {
    let limit = task_limit(q.limit);
    let now = Utc::now();
    // Restrict the JOINs to actual queue candidates, not the entire Tasks
    // table, and only expose active V2 workflows. Legacy queued subtitle rows
    // without an active workflow are NOT considered executable work.
    let rows = sqlx::query(
        r#"
      WITH candidates AS (
        SELECT j.task_id FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
          WHERE w.state='running' AND w.current_stage=j.stage AND w.generation=j.generation
            AND j.state IN ('pending','running','awaiting')
        UNION
        SELECT task_id FROM render_jobs WHERE status::text IN('queued','running')
        UNION
        SELECT task_id FROM subtitle_jobs WHERE status::text IN('queued','running')
        UNION
        SELECT task_id FROM pipeline_runs
          WHERE workflow_name='VideoPipelineV1'
          AND state IN('submitting','submitted','running','cancel_requested','launch_failed')
        UNION
        SELECT (substring(operation_key from 18))::uuid AS task_id FROM operation_inbox
          WHERE operation_key ~ '^youtube-download:[0-9a-fA-F-]{36}$'
          AND status IN ('pending','processing')
      )
      SELECT t.id AS task_id,t.priority,t.created_at AS task_created,t.updated_at AS task_updated,
             t.error_message AS task_error,t.status::text AS task_status,COALESCE(t.publish_meta_json->>'title',t.publish_meta_json#>>'{meta,title}',t.source_url) AS task_title,
             v.result AS v_result,v.id AS v_id,v.stage AS v_stage,v.state AS v_state,
             v.lease_until AS v_lease,v.last_error AS v_error,v.attempts AS v_attempts,v.max_attempts AS v_max_attempts,v.available_at AS v_available,
             v.created_at AS v_created,v.updated_at AS v_updated,
             sv.id AS subtitle_id,sv.status::text AS subtitle_state,
             sv.progress AS subtitle_progress,sv.error_message AS subtitle_error,
             sv.created_at AS subtitle_created,sv.updated_at AS subtitle_updated,
             rj.id AS render_id,rj.subtitle_job_id AS render_subtitle_id,
             rj.status::text AS render_state,rj.progress AS render_progress,
             rj.error_message AS render_error,rj.created_at AS render_created,
             rj.updated_at AS render_updated,
             p.state AS pipeline_state,p.error_message AS pipeline_error,
             p.created_at AS pipeline_created,p.updated_at AS pipeline_updated,
             d.status AS download_state,d.lease_until AS download_lease,
             d.last_error AS download_error,d.created_at AS download_created,
             d.updated_at AS download_updated,
             prog.percent AS download_progress
      FROM tasks t JOIN candidates c ON c.task_id=t.id
      LEFT JOIN LATERAL (
         SELECT j.id,j.stage,j.state,j.lease_until,j.last_error,j.created_at,j.updated_at,j.attempts,j.max_attempts,j.available_at,j.result
         FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
         WHERE j.task_id=t.id AND t.runtime_owner='rust' AND w.state='running'
             AND w.current_stage=j.stage AND w.generation=j.generation
             AND j.state IN ('pending','running','awaiting')
         ORDER BY w.generation DESC,j.created_at DESC LIMIT 1
      ) v ON TRUE
      LEFT JOIN LATERAL (
         SELECT sj.id,sj.status,sj.progress,sj.error_message,sj.created_at,sj.updated_at
         FROM subtitle_jobs sj
         WHERE sj.task_id=t.id AND sj.status::text IN ('queued','running')
           AND (
             (v.stage='subtitle' AND sj.id=v.id)
             OR (sj.status::text='running' AND sj.lease_owner IS NOT NULL AND
                sj.lease_owner<>'' AND sj.lease_until>now())
             OR EXISTS (
                SELECT 1 FROM pipeline_runs q
                WHERE q.task_id=t.id AND q.workflow_name='SubtitleJobV1'
                  AND q.state IN ('submitting','submitted','running','cancel_requested')
                  AND q.request_json->>'job_id'=sj.id::text)
           )
         ORDER BY (sj.id=v.id) DESC NULLS LAST,sj.updated_at DESC,sj.created_at DESC LIMIT 1
      ) sv ON TRUE
      LEFT JOIN LATERAL (
         SELECT r.id,r.subtitle_job_id,r.status,r.progress,r.error_message,
           r.created_at,r.updated_at
         FROM render_jobs r
         WHERE r.task_id=t.id AND
           (r.status::text='queued' OR
             (r.status::text='running' AND r.lease_owner IS NOT NULL AND
              r.lease_owner<>'' AND r.lease_until>now()))
         ORDER BY r.updated_at DESC,r.created_at DESC LIMIT 1
      ) rj ON TRUE
      LEFT JOIN LATERAL (
         SELECT state,error_message,created_at,updated_at FROM pipeline_runs p
         WHERE p.task_id=t.id AND p.workflow_name='VideoPipelineV1'
         AND p.state IN ('submitting','submitted','running','cancel_requested','launch_failed')
         ORDER BY p.created_at DESC LIMIT 1
      ) p ON TRUE
      LEFT JOIN LATERAL (
         SELECT status,lease_until,last_error,created_at,updated_at FROM operation_inbox op
         WHERE op.operation_key='youtube-download:'||t.id::text
           AND op.status IN ('pending','processing')
         ORDER BY op.created_at ASC LIMIT 1
      ) d ON TRUE
      LEFT JOIN LATERAL (
         SELECT percent FROM vr2_download_progress dp
         WHERE dp.task_id=t.id AND dp.job_id=v.id LIMIT 1
      ) prog ON TRUE
      WHERE t.status::text<>'canceled'
        AND (v.id IS NOT NULL OR (t.runtime_owner<>'rust' AND t.status::text<>'published' AND (sv.id IS NOT NULL OR
             rj.id IS NOT NULL OR p.state IS NOT NULL OR d.status IS NOT NULL)))
      ORDER BY t.priority DESC,t.created_at ASC
      LIMIT $1
    "#,
    )
    .bind(limit)
    .fetch_all(&state.db.pool)
    .await?;
    let mut items = Vec::<Value>::new();
    for row in rows {
        let task_id: Uuid = row.try_get("task_id")?;
        let priority: i32 = row.try_get("priority")?;
        let task_created: DateTime<Utc> = row.try_get("task_created")?;
        let task_updated: DateTime<Utc> = row.try_get("task_updated")?;
        let task_error: Option<String> = row.try_get("task_error")?;
        let mut state = "queued".to_string();
        let mut stage = "workflow".to_string();
        let mut progress = 0i32;
        let mut error = task_error;
        let mut historical_error: Option<String> = None;
        let mut waiting_reason: Option<String> = None;
        let mut created = task_created;
        let mut updated = task_updated;
        let mut since = task_created;
        let mut subtitle_id: Option<Uuid> = row.try_get("subtitle_id")?;
        let mut render_id: Option<Uuid> = row.try_get("render_id")?;
        let v_id: Option<Uuid> = row.try_get("v_id")?;
        let mut dubbing_progress:Option<Value>=None;
        let mut render_progress:Option<Value>=None;
        let mut local_render_ready=false;
        let mut estimated_render_seconds=None::<u64>;
        if v_id.is_some() {
            let v_stage: String = row.try_get("v_stage")?;
            let v_state: String = row.try_get("v_state")?;
            let v_lease: Option<DateTime<Utc>> = row.try_get("v_lease")?;
            let live =
                v_state == "awaiting" || (v_state == "running" && v_lease.is_some_and(|v| v > now));
            state = if live { "running" } else { "queued" }.into();
            stage = match (v_stage.as_str(), live) {
                ("download", false) => "waiting_download".into(),
                ("render", false) => "waiting_render".into(),
                ("publish", false) => "waiting_publish".into(),
                ("dubbing", false) => "waiting_dubbing".into(),
                _ => v_stage,
            };
            let when: DateTime<Utc> = row.try_get("v_created")?;
            created = when;
            since = when;
            updated = row.try_get("v_updated")?;
            // Keep last_error for audit/recovery, but hide it while a fresh lease is active.
            historical_error = row.try_get("v_error")?;
            error = visible_stage_error(live, historical_error.clone());
            if !live && v_state == "pending" {
                let available: DateTime<Utc> = row.try_get("v_available")?;
                if available <= now {
                    waiting_reason = Some("等待调度槽位".into());
                    error = None;
                } else {
                    waiting_reason = Some("等待延迟重试或资源恢复".into());
                }
            }
            // Keep stranded tasks visible while the recovery worker settles
            // them, rather than incorrectly advertising them as claimable.
            if !live {
                let attempts: i32 = row.try_get("v_attempts")?;
                let max: i32 = row.try_get("v_max_attempts")?;
                if v_state == "running" && stage == "waiting_publish" {
                    error = Some("投稿租约已失效，等待未知回执核对".into());
                } else if attempts >= max {
                    error = Some("阶段尝试次数已耗尽，等待恢复结算".into());
                }
            }
            if stage == "download" || stage == "waiting_download" {
                progress = row
                    .try_get::<Option<i16>, _>("download_progress")?
                    .unwrap_or(0) as i32;
            }
            if matches!(stage.as_str(),"dubbing"|"waiting_dubbing") {
                let result:Option<Value>=row.try_get("v_result")?;
                local_render_ready=result.as_ref().is_some_and(|v|v["local_render_ready"]==true);
                estimated_render_seconds=result.as_ref().and_then(|v|v["estimated_render_seconds"].as_u64());
                render_progress=result.as_ref().and_then(|v|v.get("render_progress").cloned());
                dubbing_progress=result.and_then(|v|v.get("dubbing_progress").cloned());
                progress=if stage=="dubbing"{dubbing_progress.as_ref().and_then(|v|v["progress"].as_i64()).unwrap_or(0).clamp(0,99) as i32}else{0};
            }
            if stage == "subtitle" {
                if subtitle_id==v_id {
                    progress=row.try_get::<Option<i32>,_>("subtitle_progress")?.unwrap_or(0);
                }
                subtitle_id = v_id;
            }
            if stage == "render" || stage == "waiting_render" {
                render_id = v_id;
                let result:Option<Value>=row.try_get("v_result")?;
                render_progress=result.and_then(|v|v.get("render_progress").cloned());
                if let Some(v)=render_progress.as_ref().and_then(|r|r["progress"].as_f64()){progress=v.clamp(0.0,99.0) as i32;}
            }
        } else if render_id.is_some() {
            let status: String = row.try_get("render_state")?;
            let running = status == "running";
            state = if running { "running" } else { "queued" }.into();
            stage = if running { "render" } else { "waiting_render" }.into();
            progress = row.try_get::<i32, _>("render_progress")?;
            error = row.try_get("render_error")?;
            let when: DateTime<Utc> = row.try_get("render_created")?;
            created = when;
            since = when;
            updated = row.try_get("render_updated")?;
            subtitle_id = row
                .try_get::<Option<Uuid>, _>("render_subtitle_id")?
                .or(subtitle_id);
        } else if subtitle_id.is_some() {
            let status: String = row.try_get("subtitle_state")?;
            state = if status == "running" {
                "running"
            } else {
                "queued"
            }
            .into();
            stage = "subtitle".into();
            progress = row.try_get::<i32, _>("subtitle_progress")?;
            error = row.try_get("subtitle_error")?;
            let when: DateTime<Utc> = row.try_get("subtitle_created")?;
            created = when;
            since = when;
            updated = row.try_get("subtitle_updated")?;
        } else {
            let pipeline: Option<String> = row.try_get("pipeline_state")?;
            if let Some(p) = pipeline {
                let when: DateTime<Utc> = row.try_get("pipeline_created")?;
                created = when;
                since = when;
                updated = row.try_get("pipeline_updated")?;
                state = if p == "running" { "running" } else { "queued" }.into();
                if p == "launch_failed" {
                    stage = "workflow_retry".into();
                    let message: Option<String> = row.try_get("pipeline_error")?;
                    error = Some(format!(
                        "Waiting to retry Hatchet launch: {}",
                        message
                            .filter(|s| !s.is_empty())
                            .unwrap_or_else(|| "workflow service unavailable".into())
                    ));
                }
            }
            let ds: Option<String> = row.try_get("download_state")?;
            if let Some(ds) = ds {
                let lease: Option<DateTime<Utc>> = row.try_get("download_lease")?;
                state = if ds == "processing" && lease.is_some_and(|d| d > now) {
                    "running"
                } else {
                    "queued"
                }
                .into();
                stage = "waiting_download".into();
                let when: DateTime<Utc> = row.try_get("download_created")?;
                created = when;
                since = when;
                updated = row.try_get("download_updated")?;
                error = row.try_get("download_error")?;
            }
        }
        items.push(json!({
           "task_id":task_id,"state":state,"stage":stage,
           "task_status":row.try_get::<String,_>("task_status")?,"task_title":row.try_get::<Option<String>,_>("task_title")?,
           "dubbing_progress":dubbing_progress,"render_progress":render_progress,"native_job_id":v_id,
           "local_render_ready":local_render_ready,"estimated_render_seconds":estimated_render_seconds,
           "priority":priority,"subtitle_job_id":subtitle_id,
           "render_job_id":render_id,"progress":progress.clamp(0,100),
           "stage_elapsed_seconds":secs_since(since,now),
           "error_message":error,"historical_error":historical_error,"waiting_reason":waiting_reason,"created_at":created,"updated_at":updated
        }));
    }
    // Python chooses candidates by Task.priority then sorts selected rows for
    // display with live running work first.
    items.sort_by(|a, b| {
        let key = |v: &Value| {
            (
                if v["state"] == "running" { 0 } else { 1 },
                -v["priority"].as_i64().unwrap_or(0),
            )
        };
        key(a)
            .cmp(&key(b))
            .then_with(|| a["created_at"].as_str().cmp(&b["created_at"].as_str()))
    });
    // Broker reports live per-request admission waits; they are not historical errors.
    if items.iter().any(|v|v["state"]=="running"&&v["stage"]=="subtitle") {
        let runtime=crate::asr_broker::status(&state.config.storage_root).await;
        let waits=runtime["backends"].as_array().into_iter().flatten()
            .flat_map(|b|b["admission_waits"].as_array().into_iter().flatten());
        for wait in waits {
            if let Some(item)=items.iter_mut().find(|v|v["native_job_id"]==wait["job_id"]&&v["state"]=="running"&&v["stage"]=="subtitle") {
                item["gpu_admission_wait_ms"]=wait["wait_ms"].clone();
                item["waiting_reason"]=json!("等待 ASR 推理资源");
            }
        }
    }
    let running = items.iter().filter(|v| v["state"] == "running").count();
    let queued = items.len() - running;
    // One task may be translating/rendering while Index-Echo is running.
    // Keep the original task-deduplicated queue and independently expose the
    // real dubbing operations; do not derive this panel from the P1 cursor.
    let mut dubbing_tasks=sqlx::query_scalar::<_,Value>(r#"SELECT jsonb_build_object(
        'task_id',t.id,'dubbing_job_id',j.id,'native_job_id',j.id,
        'task_title',COALESCE(NULLIF(title.value_json->>'translated_title',''),NULLIF(title.value_json->>'source_title',''),t.publish_meta_json->>'title',t.source_url),
        'task_status',t.status::text,'priority',t.priority,
        'state',CASE WHEN j.state='awaiting' OR (j.state='running' AND j.lease_until>now()) THEN 'running' ELSE 'queued' END,
        'stage',CASE WHEN j.state='awaiting' OR (j.state='running' AND j.lease_until>now()) THEN 'dubbing' ELSE 'waiting_dubbing' END,
        'progress',CASE WHEN jsonb_typeof(j.result#>'{dubbing_progress,progress}')='number' THEN LEAST(99,GREATEST(0,(j.result#>>'{dubbing_progress,progress}')::int)) ELSE 0 END,
        'attempt',j.attempts,'max_attempts',j.max_attempts,
        'dubbing_progress',j.result->'dubbing_progress','render_progress',j.result->'render_progress',
        'local_render_ready',COALESCE(j.result->'local_render_ready'='true'::jsonb,false),
        'estimated_render_seconds',j.result->'estimated_render_seconds',
        'stage_elapsed_seconds',GREATEST(0,EXTRACT(EPOCH FROM now()-j.created_at)::bigint),
        'error_message',j.last_error,'created_at',j.created_at,'updated_at',j.updated_at)
        FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id
        LEFT JOIN app_settings title ON title.key='task.title.'||t.id::text
        WHERE j.stage='dubbing' AND j.state IN ('pending','running','awaiting')
          AND w.state='running' AND w.generation=j.generation
          AND (w.current_stage=j.stage OR (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb))
          AND t.runtime_owner='rust' AND t.status::text<>'canceled'
        ORDER BY (j.state='running' AND j.lease_until>now()) DESC NULLS LAST,t.priority DESC,j.created_at LIMIT $1"#)
        .bind(limit).fetch_all(&state.db.pool).await?;
    // Historical attempts without claim events remain explicitly unknown.
    // Fetch one bounded aggregate for both views instead of a query per row.
    let ids=items.iter().chain(dubbing_tasks.iter()).filter_map(|v|v["native_job_id"].as_str().and_then(|s|Uuid::parse_str(s).ok())).collect::<Vec<_>>();
    let timing=sqlx::query_as::<_,(Uuid,Value)>(r#"WITH events AS (
        SELECT e.job_id,e.kind,e.created_at,e.details,
          lead(e.kind) OVER part AS next_kind,lead(e.created_at) OVER part AS next_at,lead(e.details) OVER part AS next_details
        FROM workflow_events e WHERE e.workflow_id IN (SELECT workflow_id FROM vr2_jobs WHERE id=ANY($1)) AND e.job_id=ANY($1) AND e.kind IN ('job.claimed','job.succeeded','job.failed_attempt','job.global_paused','job.infrastructure_deferred','job.local_render_ready','job.awaiting','job.operator_recovered','job.reboot_recovered')
        WINDOW part AS(PARTITION BY e.job_id ORDER BY e.created_at,e.id)
      ), observed AS (
        SELECT job_id,min(created_at) FILTER(WHERE kind='job.claimed') AS first_claim,
          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.claimed' AND (next_kind IN ('job.succeeded','job.failed_attempt','job.global_paused','job.infrastructure_deferred','job.local_render_ready','job.awaiting') OR next_kind IS NULL) AND COALESCE(next_details->>'reason','')<>'lease_attempt_budget_exhausted') AS execution,
          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.failed_attempt' AND details->>'state'='pending') AS retry_wait,
          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.infrastructure_deferred') AS infrastructure_wait,
          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.global_paused') AS pause_wait,
          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.local_render_ready') AS render_wait,
          sum(extract(epoch from next_at-created_at)) FILTER(WHERE kind='job.claimed' AND (next_kind IN ('job.claimed','job.reboot_recovered') OR next_details->>'reason'='lease_attempt_budget_exhausted')) AS interrupted_unknown,
          count(*) FILTER(WHERE kind='job.claimed') AS claims
        FROM events GROUP BY job_id
      )
      SELECT j.id,jsonb_build_object(
        'initial_queue_seconds',GREATEST(0,extract(epoch from COALESCE(j.started_at,now())-j.created_at)::bigint),
        'observed_execution_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.execution,0)::bigint END,
        'observed_retry_wait_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.retry_wait,0)::bigint END,
        'observed_infrastructure_wait_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.infrastructure_wait,0)::bigint END,
        'observed_pause_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.pause_wait,0)::bigint END,
        'observed_render_queue_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.render_wait,0)::bigint END,
        'interrupted_unattributed_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.interrupted_unknown,0)::bigint END,
        'partial_history',o.first_claim IS NULL OR j.started_at<o.first_claim-interval '1 second')
      FROM vr2_jobs j LEFT JOIN observed o ON o.job_id=j.id WHERE j.id=ANY($1)"#)
      .bind(&ids).fetch_all(&state.db.pool).await?;
    let timing=timing.into_iter().collect::<std::collections::HashMap<_,_>>();
    for row in items.iter_mut().chain(dubbing_tasks.iter_mut()){
        if let Some(v)=row["native_job_id"].as_str().and_then(|s|Uuid::parse_str(s).ok()).and_then(|id|timing.get(&id)){row["timing"]=v.clone();}
    }
    Ok(Json(json!({
        "settings":settings_snapshot(&state).await?,
        "running_count":running,"queued_count":queued,"tasks":items,"dubbing_tasks":dubbing_tasks
    })))
}
// Shared snapshot for REST and WS. These flags use the same predicates as
// Scheduler::claim. Ready means eligible before concurrency admission.
pub(crate) async fn broker_snapshot(state: &AppState) -> AppResult<Value> {
    let now = Utc::now();
    let rows = sqlx::query(
        r#"
    WITH current_jobs AS (
        SELECT j.*, (j.state='running' AND j.lease_until>now()) AS live,
          (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=now())) AS expired
        FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
        JOIN tasks t ON t.id=j.task_id
        WHERE w.state='running' AND (w.current_stage=j.stage OR (j.stage='dubbing' AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb))) AND w.generation=j.generation
          AND t.runtime_owner='rust' AND t.status::text<>'canceled'
          AND j.state IN ('pending','running','awaiting')
    ), classified AS (
        SELECT *, CASE
          WHEN state='awaiting' THEN 'awaiting'
          WHEN live THEN 'active'
          WHEN expired AND stage='publish' THEN 'unknown'
          WHEN attempts>=max_attempts THEN 'exhausted'
          WHEN state='pending' AND available_at>now() THEN 'delayed'
          WHEN (state='pending' AND available_at<=now()) OR expired THEN 'ready'
          ELSE 'unknown' END AS bucket
        FROM current_jobs
    )
    SELECT stage AS name,
        COUNT(*) FILTER (WHERE bucket='ready')::bigint AS ready,
        COUNT(*) FILTER (WHERE bucket='active')::bigint AS active,
        COUNT(*) FILTER (WHERE bucket='awaiting')::bigint AS awaiting,
        COUNT(*) FILTER (WHERE bucket='delayed')::bigint AS delayed,
        COUNT(*) FILTER (WHERE bucket='unknown')::bigint AS unknown,
        COUNT(*) FILTER (WHERE bucket='exhausted')::bigint AS exhausted,
        COALESCE(SUM(attempts) FILTER (WHERE bucket='ready'),0)::bigint AS attempts,
        MIN(created_at) FILTER (WHERE bucket='ready') AS oldest
    FROM classified GROUP BY stage ORDER BY stage
    "#,
    )
    .fetch_all(&state.db.pool)
    .await?;
    let mut queues = Vec::new();
    for r in rows {
        let name: String = r.try_get("name")?;
        let ready: i64 = r.try_get("ready")?;
        let oldest: Option<DateTime<Utc>> = r.try_get("oldest")?;
        queues.push(
            json!({"name":format!("v2:{name}"),"ready":ready,"reserved":null,
          "active":r.try_get::<i64,_>("active")?,"unacked":0,"unacked_applicable":false,
          "oldest_wait_seconds":if ready==0{Some(0)}else{oldest.map(|x|secs_since(x,now))},
          "ready_retry_attempts":r.try_get::<i64,_>("attempts")?,
          "sampled_ready":ready,"scan_truncated":false,
          "awaiting_external":r.try_get::<i64,_>("awaiting")?,
          "delayed":r.try_get::<i64,_>("delayed")?,
          "unknown_receipt":r.try_get::<i64,_>("unknown")?,
          "exhausted":r.try_get::<i64,_>("exhausted")?}),
        );
    }
    Ok(
        json!({"observed_at":now,"worker_observed":false,"scheduler":"rust-v2","queues":queues,
        "warnings":["Ready 为满足阶段、代数、租约及尝试预算的待领取任务；实际领取仍受并发限制",
            "Active 依据有效租约，不等于独立 Worker 心跳验证；Awaiting 等待外部执行",
            "Rust PostgreSQL 队列没有 Celery Reserved / Unacked 计数"]}),
    )
}
async fn queue_broker(State(state): State<AppState>) -> AppResult<Json<Value>> {
    Ok(Json(broker_snapshot(&state).await?))
}
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct QueuePauseUpdate { paused: bool }
async fn queue_pause_put(State(state): State<AppState>, Json(payload): Json<QueuePauseUpdate>) -> AppResult<Json<Value>> {
    state.scheduler.set_queue_paused(payload.paused).await?;
    Ok(Json(json!({"paused":crate::scheduler::Scheduler::queue_paused(&state.db).await?})))
}
pub fn router() -> Router<AppState> {
    Router::new()
        .route("/subtitle/task_queue/pause",axum::routing::put(queue_pause_put))
        .route("/subtitle/task_queue", get(queue_get))
        .route(
            "/subtitle/task_queue/settings",
            axum::routing::put(queue_settings_put),
        )
        .route("/subtitle/task_queue/broker", get(queue_broker))
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn active_job_hides_previous_attempt_error() {
        assert_eq!(visible_stage_error(true, Some("GPU not ready".into())), None);
        assert_eq!(visible_stage_error(false, Some("GPU not ready".into())), Some("GPU not ready".into()));
        assert_eq!(visible_stage_error(true, None), None);
    }
    #[test]
    fn python_queue_clamp_defaults() {
        assert_eq!(task_limit(None), 200);
        assert_eq!(task_limit(Some(0)), 200);
        assert_eq!(task_limit(Some(-1)), 1);
        assert_eq!(task_limit(Some(3000)), 2000);
        assert_eq!(read_concurrency(&json!({})), 2);
        assert_eq!(read_concurrency(&json!({"max_concurrent":0})), 1);
        assert_eq!(read_concurrency(&json!({"max_concurrent":99})), 16);
        assert_eq!(read_concurrency(&json!({"max_concurrent":"oops"})), 2);
    }
}
