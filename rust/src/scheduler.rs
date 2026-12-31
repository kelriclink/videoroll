use crate::{
    AppError, AppResult, Database,
    domain::{Stage, StageOutcome, TaskInfo, WorkItem, WorkflowInfo},
};
use serde_json::{Value, json};
use sqlx::{Postgres, Row, Transaction};
use std::time::Duration;
use uuid::Uuid;

// Duplicate operator clicks are idempotent ONLY when their actual effective
// settings match. A second click with different options must not claim that
// the original already-queued work adopted the new settings.
fn requested_settings_match(saved: &Value, changes: &serde_json::Map<String, Value>) -> bool {
    changes.iter().all(|(key, requested)| {
        if (key == "subtitle" || key == "render")
            && let Some(fields) = requested.as_object()
        {
            return fields.iter().all(|(name, value)| {
                saved.get(key).and_then(|parent| parent.get(name)) == Some(value)
            });
        }
        saved.get(key) == Some(requested)
    })
}

/// Snapshot of a bulk recovery decision, checked again under the Task lock.
pub(crate) struct BulkResumeGuard {
    pub updated_at: chrono::DateTime<chrono::Utc>,
    pub native_job: Option<Uuid>,
    pub subtitle_job: Option<(Uuid, Value)>,
    pub raw_key: Option<String>,
}

// Conservative fingerprint: normalize whitespace, but do not merge unrelated
// failures with different codes or messages. Hashes avoid duplicating secrets.
const ERROR_PAUSE_WINDOW: i64 = 300;
const ERROR_PAUSE_THRESHOLD: usize = 3;
const ERROR_PAUSE_SAMPLE_LIMIT: usize = 256;

fn repeated_error_state(
    current: &Value,
    task: Uuid,
    stage: &str,
    error: &str,
    now: i64,
) -> Option<Value> {
    use sha2::{Digest, Sha256};
    if current["paused"] == true {
        return None;
    }
    let normalized = error.split_whitespace().collect::<Vec<_>>().join(" ");
    if normalized.is_empty() {
        return None;
    }
    let fingerprint = hex::encode(Sha256::digest(normalized.as_bytes()));
    let task = task.to_string();
    let mut samples = current["samples"].as_array().cloned().unwrap_or_default();
    samples.retain(|sample| {
        sample["at"]
            .as_i64()
            .is_some_and(|at| at >= now - ERROR_PAUSE_WINDOW && at <= now)
            && !(sample["stage"] == stage
                && sample["fingerprint"] == fingerprint
                && sample["task"] == task)
    });
    samples.push(json!({"stage":stage,"fingerprint":fingerprint,"task":task,"at":now}));
    let count = samples
        .iter()
        .filter(|sample| sample["stage"] == stage && sample["fingerprint"] == fingerprint)
        .count();
    if count >= ERROR_PAUSE_THRESHOLD {
        return Some(
            json!({"paused":true,"source":"repeated_error","stage":stage,"count":count,
            "window_seconds":ERROR_PAUSE_WINDOW,"triggered_at":now}),
        );
    }
    if samples.len() > ERROR_PAUSE_SAMPLE_LIMIT {
        samples.drain(..samples.len() - ERROR_PAUSE_SAMPLE_LIMIT);
    }
    Some(json!({"paused":false,"samples":samples}))
}

#[cfg(test)]
mod repeated_error_tests {
    use super::*;

    #[test]
    fn distinct_tasks_same_stage_and_error_trip_only_inside_window() {
        let a = Uuid::new_v4();
        let b = Uuid::new_v4();
        let c = Uuid::new_v4();
        let start = json!({"paused":false});
        let one = repeated_error_state(&start, a, "download", "network timeout", 1000).unwrap();
        let duplicate =
            repeated_error_state(&one, a, "download", "network  timeout", 1010).unwrap();
        assert_eq!(duplicate["samples"].as_array().unwrap().len(), 1);
        let different_stage =
            repeated_error_state(&duplicate, b, "render", "network timeout", 1020).unwrap();
        let different_error =
            repeated_error_state(&different_stage, b, "download", "access denied", 1021).unwrap();
        let two =
            repeated_error_state(&different_error, b, "download", "network timeout", 1022).unwrap();
        assert_eq!(two["paused"], false);
        let trip = repeated_error_state(&two, c, "download", "network timeout", 1030).unwrap();
        assert_eq!(trip["paused"], true);
        assert_eq!(trip["count"], 3);
        assert_eq!(trip["source"], "repeated_error");
        assert!(trip.get("samples").is_none());
        assert!(repeated_error_state(&trip, c, "download", "network timeout", 1040).is_none());
        let expired = repeated_error_state(&two, c, "download", "network timeout", 1400).unwrap();
        assert_eq!(expired["paused"], false);
        assert_eq!(expired["samples"].as_array().unwrap().len(), 1);
        let resumed = repeated_error_state(&start, c, "download", "network timeout", 1040).unwrap();
        assert_eq!(resumed["paused"], false);
    }

    #[test]
    fn sample_history_is_bounded_and_manual_pause_is_untouched() {
        let mut state = json!({"paused":false});
        for i in 0..300 {
            state = repeated_error_state(
                &state,
                Uuid::new_v4(),
                "download",
                &format!("error {i}"),
                1000,
            )
            .unwrap();
        }
        assert_eq!(
            state["samples"].as_array().unwrap().len(),
            ERROR_PAUSE_SAMPLE_LIMIT
        );
        assert_eq!(state["paused"], false);
        assert!(
            repeated_error_state(
                &json!({"paused":true}),
                Uuid::new_v4(),
                "download",
                "network timeout",
                1000
            )
            .is_none()
        );
    }
}

#[derive(Clone)]
pub struct Scheduler {
    db: Database,
    lease: Duration,
}
impl Scheduler {
    pub fn new(db: Database, lease: Duration) -> Self {
        Self { db, lease }
    }
    pub async fn reconcile_translation_traces(&self) -> AppResult<u64> {
        crate::media::translation_trace::reap(&self.db).await
    }
    /// Global execution gate is stored in PostgreSQL, not process memory.
    pub async fn queue_paused(db: &Database) -> AppResult<bool> {
        Ok(sqlx::query_scalar("SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)")
            .fetch_one(&db.pool).await?)
    }
    /// Return only operator-visible pause metadata, not the internal samples.
    pub async fn queue_pause_info(db: &Database) -> AppResult<Value> {
        Ok(sqlx::query_scalar("SELECT COALESCE((SELECT value_json-'samples' FROM app_settings WHERE key='workflow.global_pause'),jsonb_build_object('paused',false))")
            .fetch_one(&db.pool).await?)
    }

    // Caller holds the same admission fence as claim and manual pause/resume.
    // Persist samples and the pause decision atomically with the accepted failure.
    async fn record_queue_failure(
        tx: &mut Transaction<'_, Postgres>,
        task: Uuid,
        stage: &str,
        error: &str,
    ) -> AppResult<bool> {
        let current: Value = sqlx::query_scalar("SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='workflow.global_pause'),jsonb_build_object('paused',false))")
            .fetch_one(&mut **tx).await?;
        let now: i64 = sqlx::query_scalar("SELECT extract(epoch FROM clock_timestamp())::bigint")
            .fetch_one(&mut **tx)
            .await?;
        let Some(next) = repeated_error_state(&current, task, stage, error, now) else {
            return Ok(false);
        };
        let triggered = next["paused"] == true;
        sqlx::query("INSERT INTO app_settings(key,value_json,version) VALUES('workflow.global_pause',$1,1)
            ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()")
            .bind(&next).execute(&mut **tx).await?;
        if triggered {
            tracing::warn!(
                stage,
                count = 3,
                "global queue automatically paused after repeated errors"
            );
        }
        Ok(triggered)
    }

    /// Other durable consumers share the main scheduler's admission fence.
    pub async fn queue_paused_tx(tx: &mut Transaction<'_, Postgres>) -> AppResult<bool> {
        sqlx::query("SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))")
            .execute(&mut **tx)
            .await?;
        Ok(sqlx::query_scalar("SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)")
            .fetch_one(&mut **tx).await?)
    }
    pub async fn set_queue_paused(&self, paused: bool) -> AppResult<()> {
        let mut tx = self.db.pool.begin().await?;
        sqlx::query("SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))")
            .execute(&mut *tx)
            .await?;
        sqlx::query("INSERT INTO app_settings(key,value_json,version) VALUES('workflow.global_pause',jsonb_build_object('paused',$1::boolean),1)
            ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()
            WHERE app_settings.value_json IS DISTINCT FROM EXCLUDED.value_json")
            .bind(paused).execute(&mut *tx).await?;
        tx.commit().await?;
        Ok(())
    }

    /// Release only the exact lease stopped by a cooperative global pause.
    /// Preserve the workflow, job identity, artifacts, progress and retry budget.
    pub async fn suspend_claim(&self, item: &WorkItem) -> AppResult<()> {
        self.defer_claim(item, None).await
    }

    // Only explicitly recognized, replay-safe infrastructure failures reach this path.
    pub async fn defer_claim(
        &self,
        item: &WorkItem,
        infrastructure: Option<&str>,
    ) -> AppResult<()> {
        if !matches!(
            item.stage,
            Stage::Download | Stage::Subtitle | Stage::Render | Stage::Dubbing
        ) {
            return Err(AppError::Conflict(
                "stage cannot be interrupted by global pause".into(),
            ));
        }
        let mut tx = self.db.pool.begin().await?;
        if infrastructure.is_some() {
            Self::queue_paused_tx(&mut tx).await?;
        }
        sqlx::query("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
            .bind(item.task_id)
            .fetch_one(&mut *tx)
            .await?;
        sqlx::query("SELECT id FROM pipeline_runs WHERE id=$1 FOR UPDATE")
            .bind(item.workflow_id)
            .fetch_one(&mut *tx)
            .await?;
        let changed=sqlx::query("UPDATE operation_inbox j SET status='pending',lease_token=NULL,lease_owner=NULL,lease_until=NULL,
            attempt_count=GREATEST(0,attempt_count-1),available_at=now()+CASE WHEN $7::text IS NULL THEN interval '0 seconds' ELSE interval '60 seconds' END,
            last_error=COALESCE($7,j.last_error),updated_at=now()
            FROM pipeline_runs w,tasks t WHERE j.id=$1 AND j.lease_token=$2 AND j.status='running' AND j.lease_until>now()
            AND j.runtime_engine='rust-v2' AND j.workflow_id=$3 AND j.generation=$4 AND j.task_id=$5 AND j.stage=$6
            AND w.id=j.workflow_id AND w.generation=j.generation AND w.state='running'
            AND (w.current_stage=j.stage OR (j.stage='dubbing' AND (w.request_json->'parallel_youdub'='true'::jsonb OR w.request_json->'parallel_echo'='true'::jsonb)))
            AND w.engine='rust-v2' AND t.id=j.task_id AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status")
            .bind(item.id).bind(item.lease_token).bind(item.workflow_id).bind(item.generation).bind(item.task_id).bind(item.stage.as_str()).bind(infrastructure)
            .execute(&mut *tx).await?.rows_affected();
        if changed != 1 {
            return Err(AppError::Conflict("pause lease no longer owned".into()));
        }
        if item.stage == Stage::Subtitle {
            sqlx::query("UPDATE subtitle_jobs SET status='queued',lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now()
                WHERE id=$1 AND operation_key=$2 AND status::text='running'")
                .bind(item.id).bind(&item.operation_key).execute(&mut *tx).await?;
        }
        Self::event(
            &mut tx,
            item.workflow_id,
            Some(item.id),
            if infrastructure.is_some() {
                "job.infrastructure_deferred"
            } else {
                "job.global_paused"
            },
            json!({"stage":item.stage,"reason":infrastructure}),
        )
        .await?;
        // A temporarily unavailable GPU is an admission wait, not a business
        // failure; retrying it must not trip the global error circuit breaker.
        if let Some(reason) = infrastructure.filter(|reason| *reason != "GPU not ready") {
            Self::record_queue_failure(&mut tx, item.task_id, item.stage.as_str(), reason).await?;
        }
        tx.commit().await?;
        Ok(())
    }
    /// Reopen only an exact failed local media operation, preserving its
    /// checkpoint identity and the publication ledger. Never retry submission.
    pub async fn recover_failed_media(
        &self,
        id: Uuid,
        registry: &crate::storage::AssetRegistry,
    ) -> AppResult<()> {
        let mut tx = self.db.pool.begin().await?;
        let (task, flow): (Uuid, Uuid) =
            sqlx::query_as("SELECT task_id,workflow_id FROM vr2_jobs WHERE id=$1")
                .bind(id)
                .fetch_one(&mut *tx)
                .await?;
        sqlx::query("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
            .bind(task)
            .fetch_one(&mut *tx)
            .await?;
        sqlx::query("SELECT id FROM pipeline_runs WHERE id=$1 FOR UPDATE")
            .bind(flow)
            .fetch_one(&mut *tx)
            .await?;
        let row=sqlx::query("SELECT j.stage,j.attempts,j.last_error,w.configuration,t.status::text AS task_status FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id
          WHERE j.id=$1 AND j.state='failed' AND j.lease_token IS NULL AND j.lease_until IS NULL AND j.attempts>=j.max_attempts AND w.state='failed' AND w.generation=j.generation AND w.current_stage=j.stage
          AND t.runtime_owner='rust' AND t.stopped_status IS NULL AND t.source_license::text<>'unknown'
          AND NOT EXISTS(SELECT 1 FROM vr2_workflows newer WHERE newer.task_id=t.id AND newer.generation>w.generation)
          AND NOT EXISTS(SELECT 1 FROM vr2_jobs other WHERE other.task_id=t.id AND other.state IN ('pending','running','awaiting','unknown'))
          AND NOT EXISTS(SELECT 1 FROM publish_batches b WHERE b.task_id=t.id AND b.state::text<>'succeeded')
          FOR UPDATE OF j").bind(id).fetch_optional(&mut *tx).await?.ok_or_else(||AppError::Conflict("failed operation is not safely recoverable".into()))?;
        let stage: String = row.try_get("stage")?;
        let error: String = row.try_get("last_error")?;
        let configuration: Value = row.try_get("configuration")?;
        let status: String = row.try_get("task_status")?;
        let eligible=match stage.as_str(){
            "subtitle"=>status=="failed" && (error=="stage attempt budget exhausted after worker lease expiry" || error=="stage is not available: translation is not a JSON object")
                && !sqlx::query_scalar::<_,bool>("SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1) OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1)").bind(task).fetch_one(&mut *tx).await?,
            "dubbing"=>status=="published" && (error.starts_with("conflict: nvidia-smi GPU memory query") || error.starts_with("conflict: GPU free VRAM is only "))
                && configuration["post_publish_auto_append"]==true
                && sqlx::query_scalar::<_,bool>("SELECT EXISTS(SELECT 1 FROM vr2_jobs p WHERE p.workflow_id=$1 AND p.stage='publish' AND p.state='succeeded' AND p.id::text=$2) AND (SELECT count(*) FROM publish_jobs WHERE task_id=$3 AND state::text='published' AND bvid IS NOT NULL AND NOT upload_active)=1 AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$3 AND (state::text<>'published' OR upload_active)) AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$3)")
                  .bind(flow).bind(configuration["post_publish_p2"].as_str()).bind(task).fetch_one(&mut *tx).await?,
            _=>false
        };
        if !eligible {
            return Err(AppError::Conflict(
                "failure or publication evidence does not permit checkpoint recovery".into(),
            ));
        }
        let keys=sqlx::query_scalar::<_,String>("SELECT DISTINCT ON (kind) storage_key FROM assets WHERE task_id=$1 AND (kind::text='video_raw' OR ($2='dubbing' AND kind::text='subtitle_srt')) ORDER BY kind,created_at DESC,id DESC").bind(task).bind(&stage).fetch_all(&mut *tx).await?;
        if keys.len() != if stage == "dubbing" { 2 } else { 1 } {
            return Err(AppError::Conflict("required source assets missing".into()));
        }
        for key in keys {
            let path = registry.resolve_existing(&key).await?;
            if !tokio::fs::metadata(path)
                .await
                .is_ok_and(|m| m.is_file() && m.len() > 0)
            {
                return Err(AppError::Conflict("required source file absent".into()));
            }
        }
        let attempts: i32 = row.try_get("attempts")?;
        sqlx::query("UPDATE vr2_jobs SET state='pending',attempts=0,last_error=NULL,finished_at=NULL,available_at=now(),updated_at=now() WHERE id=$1 AND state='failed'").bind(id).execute(&mut *tx).await?;
        sqlx::query("UPDATE vr2_workflows SET state='running',last_error=NULL,updated_at=now() WHERE id=$1 AND state='failed'").bind(flow).execute(&mut *tx).await?;
        if stage == "subtitle" {
            sqlx::query("UPDATE subtitle_jobs SET status='queued',error_message=NULL,lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now() WHERE id=$1 AND status::text='failed'").bind(id).execute(&mut *tx).await?;
            sqlx::query("UPDATE tasks SET status='downloaded'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1 AND status='failed'::task_status").bind(task).execute(&mut *tx).await?;
        }
        Self::event(
            &mut tx,
            flow,
            Some(id),
            "job.operator_recovered",
            json!({"stage":stage,"previous_attempts":attempts,"previous_error":error}),
        )
        .await?;
        tx.commit().await?;
        Ok(())
    }

    /// On the same physical host, a persisted claim from a different boot
    /// proves the local executor is gone. Refund that interrupted attempt
    /// before exhausted-lease reconciliation; never apply to publish.
    pub async fn recover_after_reboot(&self) -> AppResult<u64> {
        let Ok(boot) = std::fs::read_to_string("/proc/sys/kernel/random/boot_id") else {
            return Ok(0);
        };
        let Ok(host) = std::fs::read_to_string("/etc/hostname") else {
            return Ok(0);
        };
        let rows=sqlx::query_as::<_,(Uuid,Uuid,Uuid,Uuid)>("SELECT j.id,j.task_id,j.workflow_id,j.lease_token FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
          WHERE j.state='running' AND j.lease_token IS NOT NULL AND j.stage IN ('download','subtitle','render','dubbing') AND w.state='running' AND w.generation=j.generation
          AND EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id AND e.kind='job.claimed' AND e.details->>'lease_token'=j.lease_token::text AND e.details->>'host'=$1 AND e.details->>'boot_id'<>$2)")
          .bind(host.trim()).bind(boot.trim()).fetch_all(&self.db.pool).await?;
        let mut count = 0;
        for (id, task, flow, token) in rows {
            let mut tx = self.db.pool.begin().await?;
            sqlx::query("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
                .bind(task)
                .fetch_one(&mut *tx)
                .await?;
            sqlx::query("SELECT id FROM pipeline_runs WHERE id=$1 FOR UPDATE")
                .bind(flow)
                .fetch_one(&mut *tx)
                .await?;
            let stage = sqlx::query_scalar::<_, String>("SELECT j.stage FROM vr2_jobs j
              JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id JOIN tasks t ON t.id=j.task_id
              WHERE j.id=$1 AND j.lease_token=$2 AND j.task_id=$3 AND j.workflow_id=$4 AND j.state='running'
              AND j.stage IN ('download','subtitle','render','dubbing') AND w.state='running' AND w.generation=j.generation
              AND t.runtime_owner='rust' AND t.status<>'canceled' AND t.stopped_status IS NULL FOR UPDATE OF j")
              .bind(id).bind(token).bind(task).bind(flow).fetch_optional(&mut *tx).await?;
            if let Some(stage) = stage {
                if stage == "subtitle" {
                    // The mirror stores the token, not the operation's owner label.
                    let mirror = sqlx::query_scalar::<_, String>("SELECT CASE
                        WHEN s.task_id=j.task_id AND s.operation_key=j.operation_key AND s.status='running'
                        AND s.lease_owner=j.lease_token::text THEN 'reset'
                        WHEN s.task_id=j.task_id AND s.operation_key=j.operation_key AND s.status='queued'
                        AND s.lease_owner IS NULL AND s.lease_until IS NULL THEN 'idle' ELSE 'hold' END
                        FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id WHERE j.id=$1 FOR UPDATE OF s")
                        .bind(id).fetch_optional(&mut *tx).await?;
                    if mirror.as_deref() == Some("hold") {
                        sqlx::query("INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)
                            SELECT gen_random_uuid(),$1,$2,'job.reboot_held',jsonb_build_object('stage','subtitle',
                            'reason','subtitle mirror ownership conflict','lease_token',$3::uuid::text)
                            WHERE NOT EXISTS(SELECT FROM workflow_events WHERE workflow_id=$1 AND job_id=$2
                            AND kind='job.reboot_held' AND details->>'lease_token'=$3::uuid::text)")
                            .bind(flow).bind(id).bind(token).execute(&mut *tx).await?;
                        tx.commit().await?;
                        continue;
                    }
                    if mirror.as_deref() == Some("reset") {
                        sqlx::query("UPDATE subtitle_jobs SET status='queued',lease_owner=NULL,lease_until=NULL,
                            heartbeat_at=NULL,updated_at=now() WHERE id=$1 AND status='running'
                            AND task_id=$2 AND lease_owner=$3::uuid::text RETURNING id")
                            .bind(id).bind(task).bind(token).fetch_one(&mut *tx).await?;
                    }
                }
                sqlx::query("UPDATE operation_inbox SET status='pending',attempt_count=GREATEST(0,attempt_count-1),
                    lease_token=NULL,lease_owner=NULL,lease_until=NULL,available_at=now(),updated_at=now()
                    WHERE id=$1 AND lease_token=$2 AND status='running' RETURNING id")
                    .bind(id).bind(token).fetch_one(&mut *tx).await?;
                Self::event(
                    &mut tx,
                    flow,
                    Some(id),
                    "job.reboot_recovered",
                    json!({"stage":stage,"reason":"previous host boot ended"}),
                )
                .await?;
                count += 1;
            }
            tx.commit().await?;
        }
        Ok(count)
    }

    fn lease_seconds(&self) -> i64 {
        self.lease.as_secs().clamp(30, 3600) as i64
    }
    /// One transaction owns the source deduplication, Task, Workflow and first stage.
    /// The existing v1 ingested_videos unique index prevents duplicates across generations.
    pub async fn create_auto_youtube(
        &self,
        source_url: &str,
        source_license: &str,
        priority: i32,
        configuration: Value,
    ) -> AppResult<(TaskInfo, Option<WorkflowInfo>, bool)> {
        self.create_youtube_source_task(source_url, source_license, priority, configuration, true)
            .await
    }
    /// Persist optional source proof together with original Task and workflow.
    pub async fn create_auto_youtube_with_proof(
        &self,
        source_url: &str,
        source_license: &str,
        priority: i32,
        configuration: Value,
        source_proof_url: Option<&str>,
    ) -> AppResult<(TaskInfo, Option<WorkflowInfo>, bool)> {
        self.create_youtube_source_task_inner(
            source_url,
            source_license,
            priority,
            configuration,
            true,
            source_proof_url,
            None,
        )
        .await
        .map(|(task, flow, duplicate, _)| (task, flow, duplicate))
    }
    pub async fn create_youtube_source_task(
        &self,
        source_url: &str,
        source_license: &str,
        priority: i32,
        configuration: Value,
        auto_process: bool,
    ) -> AppResult<(TaskInfo, Option<WorkflowInfo>, bool)> {
        self.create_youtube_source_task_inner(
            source_url,
            source_license,
            priority,
            configuration,
            auto_process,
            None,
            None,
        )
        .await
        .map(|(task, flow, duplicate, _)| (task, flow, duplicate))
    }
    /// Original subscription intake: keep source proof and publication date,
    /// and fence task creation against the source's current scan lease.
    pub async fn create_scanned_youtube_task(
        &self,
        source_url: &str,
        license: &str,
        auto_process: bool,
        proof: Option<&str>,
        published_at: Option<chrono::DateTime<chrono::Utc>>,
        source_id: Uuid,
        lease_token: &str,
    ) -> AppResult<(TaskInfo, Option<WorkflowInfo>, bool, Option<String>)> {
        self.create_youtube_source_task_inner(
            source_url,
            license,
            0,
            if auto_process {
                json!({"legacy_auto_runtime_profile":true})
            } else {
                json!({})
            },
            auto_process,
            proof,
            Some((source_id, lease_token, published_at)),
        )
        .await
    }
    async fn create_youtube_source_task_inner(
        &self,
        source_url: &str,
        source_license: &str,
        priority: i32,
        configuration: Value,
        auto_process: bool,
        source_proof_url: Option<&str>,
        scan: Option<(Uuid, &str, Option<chrono::DateTime<chrono::Utc>>)>,
    ) -> AppResult<(TaskInfo, Option<WorkflowInfo>, bool, Option<String>)> {
        let video_id = crate::ingest::youtube_video_id(source_url)?;
        let license = match source_license {
            "own" | "authorized" | "cc" | "unknown" => source_license,
            _ => return Err(AppError::Invalid("unsupported source license".into())),
        };
        let mut tx = self.db.pool.begin().await?;
        // Serializes concurrent source intake with v2 peers; v1 coordination is
        // additionally guaranteed by ingested_videos(platform,source_id) UNIQUE.
        sqlx::query("SELECT pg_advisory_xact_lock(hashtextextended($1::text, 0))")
            .bind(format!("youtube:{video_id}"))
            .execute(&mut *tx)
            .await?;
        if let Some((source, token, _)) = scan.as_ref() {
            // The enabled flag gates periodic claims, not a scan that already
            // owns a lease (including manual scans of disabled sources).
            let owned:Option<Uuid>=sqlx::query_scalar("SELECT id FROM youtube_sources WHERE id=$1 AND scan_lock_owner=$2 AND scan_lock_until>clock_timestamp() FOR UPDATE")
                .bind(source).bind(token).fetch_optional(&mut *tx).await?;
            if owned.is_none() {
                return Err(AppError::Conflict("YouTube source scan lease lost".into()));
            }
        }
        if let Some(task_id) = sqlx::query_scalar::<_, Uuid>(
            "SELECT task_id FROM ingested_videos WHERE platform='youtube' AND source_id=$1",
        )
        .bind(&video_id)
        .fetch_optional(&mut *tx)
        .await?
        {
            tx.commit().await?;
            return Ok((self.db.task(task_id).await?, None, true, None));
        }
        let task_id = Uuid::new_v4();
        let workflow_id = Uuid::new_v4();
        let run_id = Uuid::new_v4().simple().to_string();
        let home_scan = auto_process
            && configuration.get("origin").and_then(Value::as_str) == Some("youtube_home_scan");
        let origin = if home_scan {
            "youtube_home_scan"
        } else if auto_process {
            "auto_youtube"
        } else {
            "source_scan"
        };
        let created_by = if home_scan || (scan.is_some() && auto_process) {
            Some(format!("{origin};auto_publish=;run_id={run_id}"))
        } else if scan.is_some() {
            None
        } else {
            Some(origin.to_string())
        };
        let stored_origin = if scan.is_some() && !auto_process {
            None
        } else {
            Some(origin)
        };
        let stored_run = if scan.is_some() && !auto_process {
            None
        } else {
            Some(run_id)
        };
        let status = if scan.is_some() {
            "ingested"
        } else {
            "created"
        };
        let canonical_url = format!("https://www.youtube.com/watch?v={video_id}");
        // Original Task columns are distinct: origin_kind has a 32-char
        // enum-like value; created_by can contain the original metadata.
        // Both must be committed atomically with the durable workflow.
        sqlx::query(
            "INSERT INTO tasks(id,source_type,source_url,source_license,status,priority,origin_kind,origin_run_id,restart_generation,created_by,source_proof_url,retry_count) VALUES($1,'youtube'::source_type,$2,$3::source_license,$9::task_status,$4,$6,$5,0,$7,$8,0)"
        ).bind(task_id).bind(canonical_url).bind(license).bind(priority.clamp(-100,100))
            .bind(stored_run).bind(stored_origin).bind(created_by).bind(source_proof_url).bind(status)
            .execute(&mut *tx).await?;
        let source_scan = scan.is_some();
        let inserted=sqlx::query(
            "INSERT INTO ingested_videos(id,platform,source_id,task_id,published_at) VALUES($1,'youtube',$2,$3,$4) ON CONFLICT(platform,source_id) DO NOTHING"
        ).bind(Uuid::new_v4()).bind(&video_id).bind(task_id).bind(scan.and_then(|(_,_,date)|date)).execute(&mut *tx).await?;
        if inserted.rows_affected() != 1 {
            // Concurrent v1 intake won. The new Task must not be committed.
            tx.rollback().await?;
            let winner: Uuid = sqlx::query_scalar(
                "SELECT task_id FROM ingested_videos WHERE platform='youtube' AND source_id=$1",
            )
            .bind(&video_id)
            .fetch_one(&self.db.pool)
            .await?;
            return Ok((self.db.task(winner).await?, None, true, None));
        }
        sqlx::query("UPDATE tasks SET runtime_owner='rust',runtime_origin=$2 WHERE id=$1")
            .bind(task_id)
            .bind(if auto_process {
                "youtube_auto"
            } else {
                "youtube_manual"
            })
            .execute(&mut *tx)
            .await?;
        let mut start_error = None;
        if auto_process {
            // Python retains an ingested task if only pipeline enqueue fails,
            // then continues scanning subsequent entries. Keep the task and
            // dedupe rows in the outer transaction; rollback only the enqueue.
            if source_scan {
                sqlx::query("SAVEPOINT scan_enqueue")
                    .execute(&mut *tx)
                    .await?;
            }
            let enqueue=async{
                sqlx::query(
                    "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES($1,$2,1,'running','download',$3)"
                ).bind(workflow_id).bind(task_id).bind(configuration).execute(&mut *tx).await?;
                Self::insert_job(&mut tx, workflow_id, task_id, 1, Stage::Download).await?;
                Self::event(&mut tx,workflow_id,None,"workflow.started",json!({"generation":1,"video_id":video_id})).await?;
                Ok::<(),AppError>(())
            }.await;
            if let Err(error) = enqueue {
                if !source_scan {
                    return Err(error);
                }
                sqlx::query("ROLLBACK TO SAVEPOINT scan_enqueue")
                    .execute(&mut *tx)
                    .await?;
                start_error = Some(
                    format!("{video_id}: start pipeline failed: {error}")
                        .chars()
                        .take(1000)
                        .collect(),
                );
            }
            if source_scan {
                sqlx::query("RELEASE SAVEPOINT scan_enqueue")
                    .execute(&mut *tx)
                    .await?;
            }
        }
        tx.commit().await?;
        Ok((
            self.db.task(task_id).await?,
            if auto_process && start_error.is_none() {
                Some(self.workflow(workflow_id).await?)
            } else {
                None
            },
            false,
            start_error,
        ))
    }
    pub async fn start(&self, task_id: Uuid, configuration: Value) -> AppResult<WorkflowInfo> {
        let mut tx = self.db.pool.begin().await?;
        let task = sqlx::query(
            "SELECT upper(t.status::text) AS status FROM tasks t
             JOIN tasks m ON m.id=t.id AND m.runtime_owner='rust'
             WHERE t.id=$1 FOR UPDATE OF t",
        )
        .bind(task_id)
        .fetch_optional(&mut *tx)
        .await?
        .ok_or_else(|| AppError::NotFound("V2-managed task not found".into()))?;
        let status: String = task.try_get("status")?;
        if status == "CANCELED" || status == "PUBLISHED" || status == "PUBLISHING" {
            return Err(AppError::Conflict(format!(
                "task status {status} forbids a new workflow"
            )));
        }
        let historical_publish:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM operation_inbox i WHERE i.task_id=$1 AND i.runtime_engine='rust-task-cutover' AND i.status='completed') AND EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1)")
            .bind(task_id).fetch_one(&mut *tx).await?;
        if historical_publish
            || crate::maintenance_publish_timeout_v1::publication_fence(&mut tx, task_id).await?
        {
            return Err(AppError::Conflict(
                "historical publication exists; use explicit reconciled publication controls"
                    .into(),
            ));
        }
        if let Some(row) = sqlx::query(
            "SELECT id, state FROM vr2_workflows WHERE task_id=$1 AND state IN ('running','paused','unknown') ORDER BY generation DESC LIMIT 1 FOR UPDATE"
        ).bind(task_id).fetch_optional(&mut *tx).await? {
            let id: Uuid = row.try_get("id")?;
            let state: String = row.try_get("state")?;
            if state == "unknown" {
                return Err(AppError::Conflict("previous pipeline contains an uncertain publish; reconcile it before restarting".into()));
            }
            tx.commit().await?;
            return self.workflow(id).await;
        }
        let generation: i32 = sqlx::query_scalar::<_, i32>(
            "SELECT COALESCE(MAX(generation),0)+1 FROM vr2_workflows WHERE task_id=$1",
        )
        .bind(task_id)
        .fetch_one(&mut *tx)
        .await?;
        let workflow_id = Uuid::new_v4();
        if configuration["legacy_auto_runtime_profile"].as_bool() == Some(true) {
            // Explicit V1 auto-start: keep the old origin contract. Never
            // silently switch an already-running or paused generation.
            if !crate::task_ownership::blockers(&mut tx, task_id)
                .await?
                .is_empty()
            {
                return Err(AppError::Conflict(
                    "historical or active work must be settled before automatic restart".into(),
                ));
            }
            let run_id = Uuid::new_v4().simple().to_string();
            let changed = sqlx::query(
                "UPDATE tasks SET runtime_origin='youtube_auto',origin_kind='youtube_task_restart',
                origin_run_id=$2,created_by=$3 WHERE id=$1 AND source_type::text='youtube'
                AND source_url IS NOT NULL AND stopped_status IS NULL",
            )
            .bind(task_id)
            .bind(&run_id)
            .bind(format!(
                "youtube_task_restart;auto_publish=;run_id={run_id}"
            ))
            .execute(&mut *tx)
            .await?
            .rows_affected();
            if changed != 1 {
                return Err(AppError::Conflict(
                    "automatic restart needs an unstopped YouTube source".into(),
                ));
            }
        }
        sqlx::query(
            "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES($1,$2,$3,'running','download',$4)"
        ).bind(workflow_id).bind(task_id).bind(generation).bind(configuration)
            .execute(&mut *tx).await?;
        Self::insert_job(&mut tx, workflow_id, task_id, generation, Stage::Download).await?;
        // A new download generation must not expose the previous failure as its current state.
        sqlx::query("UPDATE tasks SET status='created'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1 AND status='failed'::task_status")
            .bind(task_id).execute(&mut *tx).await?;
        Self::event(
            &mut tx,
            workflow_id,
            None,
            "workflow.started",
            json!({"generation": generation}),
        )
        .await?;
        tx.commit().await?;
        self.workflow(workflow_id).await
    }
    /// Restore a proven missing native source without resetting its history.
    /// The old download receipt remains immutable; the new generation ends at
    /// download, never inheriting publication or dubbing intent.
    pub(crate) async fn recover_missing_download(
        &self,
        store: &crate::storage::AssetRegistry,
        task_id: Uuid,
    ) -> AppResult<bool> {
        let mut tx = self.db.pool.begin().await?;
        let task = sqlx::query(
            "SELECT source_url,source_license::text AS license,status::text AS status,
                (to_jsonb(t)->>'lock_owner' IS NOT NULL OR to_jsonb(t)->>'lock_until' IS NOT NULL) AS locked
             FROM tasks t WHERE id=$1 AND runtime_owner='rust' AND source_type::text='youtube' FOR UPDATE",
        ).bind(task_id).fetch_optional(&mut *tx).await?;
        let Some(task) = task else { return Ok(false) };
        let status: String = task.try_get("status")?;
        let url: Option<String> = task.try_get("source_url")?;
        if matches!(status.as_str(), "published" | "publishing" | "canceled")
            || task.try_get::<bool, _>("locked")?
            || task.try_get::<String, _>("license")? == "unknown"
        {
            return Ok(false);
        }
        let Some(video_id) = url
            .as_deref()
            .and_then(|s| crate::ingest::youtube_video_id(s).ok())
        else {
            return Ok(false);
        };
        let latest = sqlx::query(
            "SELECT id,state,configuration FROM vr2_workflows WHERE task_id=$1
             ORDER BY generation DESC LIMIT 1 FOR UPDATE",
        )
        .bind(task_id)
        .fetch_optional(&mut *tx)
        .await?;
        let Some(latest) = latest else {
            return Ok(false);
        };
        let flow_state: String = latest.try_get("state")?;
        let config: Value = latest.try_get("configuration")?;
        if flow_state == "running" && config.get("source_recovery").is_some() {
            let active: bool = sqlx::query_scalar(
                "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1 AND stage='download'
                 AND state IN ('pending','running'))",
            )
            .bind(latest.try_get::<Uuid, _>("id")?)
            .fetch_one(&mut *tx)
            .await?;
            return Ok(active);
        }
        if !matches!(flow_state.as_str(), "succeeded" | "failed" | "canceled")
            || !crate::task_ownership::blockers(&mut tx, task_id)
                .await?
                .is_empty()
            || crate::storage::publication_cleanup_blocked(&mut tx, task_id).await?
        {
            return Ok(false);
        }
        let blocked: bool = sqlx::query_scalar(
            "SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1)
              OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1)
              OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1 AND stage IN ('publish','sau_publish')
                AND NOT (state='succeeded' AND COALESCE(result->>'skipped','')<>''))
              OR EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='youtube-download:'||$1::text
                AND (status NOT IN ('completed','succeeded','failed','canceled') OR lease_owner IS NOT NULL OR lease_until IS NOT NULL))
              OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1)
              OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1)",
        ).bind(task_id).fetch_one(&mut *tx).await?;
        if blocked {
            return Ok(false);
        }
        let receipt = sqlx::query(
            "SELECT id,state,result FROM vr2_jobs WHERE task_id=$1 AND stage='download'
             ORDER BY generation DESC,created_at DESC,id DESC LIMIT 1",
        )
        .bind(task_id)
        .fetch_optional(&mut *tx)
        .await?;
        let Some(receipt) = receipt else {
            return Ok(false);
        };
        if receipt.try_get::<String, _>("state")? != "succeeded" {
            return Ok(false);
        }
        let result: Option<Value> = receipt.try_get("result")?;
        let raw = sqlx::query_as::<_, crate::domain::AssetInfo>(
            "SELECT id,task_id,kind::text AS kind,storage_key,sha256,size_bytes,duration_ms,created_at
             FROM assets WHERE task_id=$1 AND kind::text='video_raw'
             ORDER BY created_at DESC,id DESC LIMIT 1 FOR UPDATE",
        ).bind(task_id).fetch_optional(&mut *tx).await?;
        let Some(raw) = raw else { return Ok(false) };
        let Some(proof) = crate::ingest::SourceRecovery::from_asset(&raw, video_id) else {
            return Ok(false);
        };
        if result
            .as_ref()
            .and_then(|r| r.get("storage_key"))
            .and_then(Value::as_str)
            != Some(proof.storage_key.as_str())
            || result
                .as_ref()
                .and_then(|r| r.get("sha256"))
                .and_then(Value::as_str)
                .is_some_and(|sha| !sha.eq_ignore_ascii_case(&proof.sha256))
            || result
                .as_ref()
                .and_then(|r| r.get("size_bytes"))
                .and_then(Value::as_i64)
                .is_some_and(|size| size != proof.size_bytes)
        {
            return Ok(false);
        }
        let path = store.resolve_existing(&proof.storage_key).await?;
        match tokio::fs::symlink_metadata(path).await {
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
            Err(e) => return Err(e.into()),
            Ok(_) => return Ok(false),
        }
        // Existing GC claims must finish before recovery. A live registered
        // object is pinned by the new workflow reference before committing.
        let object: Option<String> =
            sqlx::query_scalar("SELECT state FROM storage_objects WHERE storage_key=$1 FOR UPDATE")
                .bind(&proof.storage_key)
                .fetch_optional(&mut *tx)
                .await?;
        let workdir: Option<String> =
            sqlx::query_scalar("SELECT state FROM storage_workdirs WHERE path_key=$1 FOR UPDATE")
                .bind(format!("v2/raw/{task_id}"))
                .fetch_optional(&mut *tx)
                .await?;
        if object.as_deref() == Some("deleting") || workdir.as_deref() == Some("deleting") {
            return Ok(false);
        }
        let generation: i32 = sqlx::query_scalar(
            "SELECT COALESCE(MAX(generation),0)+1 FROM vr2_workflows WHERE task_id=$1",
        )
        .bind(task_id)
        .fetch_one(&mut *tx)
        .await?;
        let flow = Uuid::new_v4();
        let configuration = json!({"source_recovery":proof,"auto_publish":false,
            "auto_publish_platforms":[],"auto_dub_p2":false});
        sqlx::query(
            "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
            VALUES($1,$2,$3,'running','download',$4)",
        )
        .bind(flow)
        .bind(task_id)
        .bind(generation)
        .bind(&configuration)
        .execute(&mut *tx)
        .await?;
        Self::insert_job(&mut tx, flow, task_id, generation, Stage::Download).await?;
        if object.as_deref() == Some("live") {
            sqlx::query(
                "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
                VALUES($1,'workflow',$2,'video_raw') ON CONFLICT DO NOTHING",
            )
            .bind(&raw.storage_key)
            .bind(flow)
            .execute(&mut *tx)
            .await?;
        }
        sqlx::query("UPDATE tasks SET status='created'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1")
            .bind(task_id).execute(&mut *tx).await?;
        Self::event(&mut tx,flow,None,"workflow.source_recovery_started",
            json!({"previous_download_job":receipt.try_get::<Uuid,_>("id")?,"asset_id":raw.id,"generation":generation})).await?;
        tx.commit().await?;
        Ok(true)
    }

    /// Restart a V2-owned task at an exact stage without reissuing earlier work.
    ///
    /// Every restart creates a new workflow generation and independent operation
    /// keys, except while an identical stage is already running. A pending,
    /// uncertain, or successful external publication is NEVER automatically
    /// repeated, including after a process or machine restart.
    pub async fn restart_at(
        &self,
        task_id: Uuid,
        stage: Stage,
        overrides: Value,
    ) -> AppResult<WorkflowInfo> {
        self.restart_at_inner(task_id, stage, overrides, None, false)
            .await
    }

    /// Only the existing task dubbing actions can reopen media work after P1.
    pub(crate) async fn restart_dubbing(
        &self,
        task_id: Uuid,
        overrides: Value,
    ) -> AppResult<WorkflowInfo> {
        self.restart_at_inner(task_id, Stage::Dubbing, overrides, None, true)
            .await
    }

    pub(crate) async fn restart_recent(
        &self,
        task_id: Uuid,
        stage: Stage,
        overrides: Value,
        guard: BulkResumeGuard,
    ) -> AppResult<WorkflowInfo> {
        self.restart_at_inner(task_id, stage, overrides, Some(guard), false)
            .await
    }

    async fn restart_at_inner(
        &self,
        task_id: Uuid,
        stage: Stage,
        overrides: Value,
        bulk: Option<BulkResumeGuard>,
        allow_post_publish: bool,
    ) -> AppResult<WorkflowInfo> {
        if stage == Stage::Cleanup {
            return Err(AppError::Invalid(
                "cleanup is not a restartable user stage".into(),
            ));
        }
        let changes = overrides
            .as_object()
            .ok_or_else(|| AppError::Invalid("workflow overrides must be a JSON object".into()))?;
        if serde_json::to_vec(&overrides)
            .map_err(|_| AppError::Invalid("invalid overrides".into()))?
            .len()
            > 64 * 1024
        {
            return Err(AppError::Invalid("workflow overrides exceed 64KB".into()));
        }
        let mut tx = self.db.pool.begin().await?;
        let status: Option<String> = sqlx::query_scalar(
            "SELECT upper(t.status::text) FROM tasks t
             JOIN tasks m ON m.id=t.id AND m.runtime_owner='rust'
             WHERE t.id=$1 FOR UPDATE OF t",
        )
        .bind(task_id)
        .fetch_optional(&mut *tx)
        .await?;
        let status = status.ok_or_else(|| AppError::NotFound("V2-owned task not found".into()))?;
        if let Some(guard) = bulk {
            // Never turn a stale bulk list into a restart of a newer task.
            // Nonblocking ledger locks also fence old direct writers.
            if status != "FAILED" {
                return Err(AppError::Conflict("task is no longer failed".into()));
            }
            sqlx::query("LOCK TABLE pipeline_runs,operation_inbox,assets,subtitles,subtitle_jobs,render_jobs,render_executions,dubbing_jobs,publish_jobs,publish_batches,outbox_events IN SHARE ROW EXCLUSIVE MODE NOWAIT")
                .execute(&mut *tx).await.map_err(|e|if e.as_database_error().and_then(|e|e.code()).as_deref()==Some("55P03"){
                    AppError::Conflict("another worker is changing a recovery ledger".into())
                }else{e.into()})?;
            let eligible:bool=sqlx::query_scalar("SELECT updated_at=$2 AND source_license::text<>'unknown'
                AND stopped_status IS NULL AND to_jsonb(t)->>'lock_owner' IS NULL AND to_jsonb(t)->>'lock_until' IS NULL
                AND active_publish_batch_id IS NULL FROM tasks t WHERE id=$1")
                .bind(task_id).bind(guard.updated_at).fetch_one(&mut *tx).await?;
            let latest: Option<Uuid> = sqlx::query_scalar(
                "SELECT id FROM vr2_jobs WHERE task_id=$1 ORDER BY created_at DESC,id DESC LIMIT 1",
            )
            .bind(task_id)
            .fetch_optional(&mut *tx)
            .await?;
            let native_failed = if let Some(job) = latest {
                sqlx::query_scalar::<_,bool>("SELECT state='failed' AND stage=$2 AND lease_token IS NULL AND lease_until IS NULL FROM vr2_jobs WHERE id=$1")
                    .bind(job).bind(stage.as_str()).fetch_one(&mut *tx).await?
            } else {
                true
            };
            if !eligible
                || !native_failed
                || latest != guard.native_job
                || !crate::task_ownership::blockers(&mut tx, task_id)
                    .await?
                    .is_empty()
                || crate::storage::publication_cleanup_blocked(&mut tx, task_id).await?
            {
                return Err(AppError::Conflict(
                    "task or recovery ledger changed or is unsettled".into(),
                ));
            }
            if latest.is_none() {
                let old:Option<(Uuid,Value)>=sqlx::query_as("SELECT id,request_json FROM subtitle_jobs WHERE task_id=$1 ORDER BY created_at DESC,id DESC LIMIT 1")
                    .bind(task_id).fetch_optional(&mut *tx).await?;
                let raw:Option<String>=sqlx::query_scalar("SELECT storage_key FROM assets WHERE task_id=$1 AND kind::text='video_raw' ORDER BY created_at DESC,id DESC LIMIT 1")
                    .bind(task_id).fetch_optional(&mut *tx).await?;
                let history:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1) OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1) OR EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1 AND engine='rust-v2')")
                    .bind(task_id).fetch_one(&mut *tx).await?;
                if old != guard.subtitle_job || raw != guard.raw_key || history {
                    return Err(AppError::Conflict(
                        "historical recovery evidence changed or publication history exists".into(),
                    ));
                }
            }
        }
        if stage == Stage::Dubbing
            && let Some(key) = changes
                .get("manual_dub_operation_key")
                .and_then(Value::as_str)
        {
            // The parent task row lock serializes concurrent operator calls.
            // Repeating an operation key returns the original receipt even if
            // that workflow has since failed; retry requires a new generation.
            if let Some(existing) = sqlx::query(
                "SELECT id,configuration->'manual_dub_request' AS request
                 FROM vr2_workflows WHERE task_id=$1
                 AND configuration->>'manual_dub_operation_key'=$2
                 ORDER BY generation ASC LIMIT 1",
            )
            .bind(task_id)
            .bind(key)
            .fetch_optional(&mut *tx)
            .await?
            {
                let originally: Option<Value> = existing.try_get("request")?;
                if originally.as_ref() != changes.get("manual_dub_request") {
                    return Err(AppError::Conflict(
                        "YouDub operation key has been used for a different subtitle or raw video"
                            .into(),
                    ));
                }
                let flow_id: Uuid = existing.try_get("id")?;
                tx.commit().await?;
                return self.workflow(flow_id).await;
            }
        }
        // A confirmed single-part native Bilibili archive is the only
        // publication fence exception, and only for an isolated dubbing stage.
        let post_publish: Option<Uuid> = if allow_post_publish
            && stage == Stage::Dubbing
            && status == "PUBLISHED"
        {
            let rows=sqlx::query_as::<_,(Uuid,Value)>("SELECT j.id,j.result FROM vr2_jobs j JOIN publish_jobs p ON p.id=j.id AND p.task_id=j.task_id WHERE j.task_id=$1 AND j.stage='publish' AND j.state='succeeded' AND p.platform::text='bilibili' AND p.state::text='published' AND j.result->>'native_bilibili'='true' AND j.result->>'confirmed'='true' AND j.result->>'parts'='1' AND p.bvid=j.result->>'bvid' AND p.aid::text=j.result->>'aid'").bind(task_id).fetch_all(&mut *tx).await?;
            if rows.len() != 1 || crate::bili_p2::receipt_aid(&rows[0].1).is_err() {
                return Err(AppError::Conflict(
                    "post-publication dubbing requires one confirmed native Bilibili P1".into(),
                ));
            }
            let pub_id = rows[0].0;
            let blocked:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1 AND state<>'failed') OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1 AND state::text IN ('draft','submitting','unknown')) OR EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1 AND stage='publish' AND state IN ('pending','running','awaiting','unknown')) OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1 AND state NOT IN ('submitted','published','failed')) OR EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$1 AND state IN ('running','paused','unknown'))").bind(task_id).fetch_one(&mut *tx).await?;
            if blocked {
                return Err(AppError::Conflict(
                    "another active or uncertain publication/workflow owns this task".into(),
                ));
            }
            Some(pub_id)
        } else {
            None
        };
        if matches!(status.as_str(), "CANCELED" | "PUBLISHED" | "PUBLISHING")
            && post_publish.is_none()
        {
            return Err(AppError::Conflict(format!(
                "task status {status} forbids stage restart"
            )));
        }
        let unsafe_publish: bool = sqlx::query_scalar(
            "SELECT EXISTS(SELECT 1 FROM vr2_jobs
             WHERE task_id=$1 AND (
               (stage='publish' AND (
                  state IN ('pending','running','awaiting','unknown')
                  OR (state='succeeded' AND COALESCE(result->>'skipped','')='')
               ))
               OR (stage='sau_publish' AND state IN
                 ('queued','dispatching','accepted','submitted','published','unknown'))
             ))",
        )
        .bind(task_id)
        .fetch_one(&mut *tx)
        .await?;
        let historical_publish:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM operation_inbox i WHERE i.task_id=$1 AND i.runtime_engine='rust-task-cutover' AND i.status='completed') AND EXISTS(SELECT 1 FROM publish_jobs j WHERE j.task_id=$1)")
            .bind(task_id).fetch_one(&mut *tx).await?;
        if post_publish.is_none()
            && (unsafe_publish
                || historical_publish
                || crate::maintenance_publish_timeout_v1::publication_fence(&mut tx, task_id)
                    .await?)
        {
            return Err(AppError::Conflict(
                "a queued, successful or uncertain publication blocks restart; verify external outcome first".into()
            ));
        }
        let latest = sqlx::query(
            "SELECT id,state,current_stage,configuration
             FROM vr2_workflows WHERE task_id=$1
             ORDER BY generation DESC LIMIT 1 FOR UPDATE",
        )
        .bind(task_id)
        .fetch_optional(&mut *tx)
        .await?;
        let mut configuration = json!({});
        if let Some(ref previous) = latest {
            let prev_state: String = previous.try_get("state")?;
            let prev_stage: String = previous.try_get("current_stage")?;
            let prev_id: Uuid = previous.try_get("id")?;
            if prev_state == "unknown" {
                return Err(AppError::Conflict(
                    "uncertain external workflow must be reconciled first".into(),
                ));
            }
            if prev_state == "running" && prev_stage == stage.as_str() {
                let current: Value = previous.try_get("configuration")?;
                if !requested_settings_match(&current, changes) {
                    return Err(AppError::Conflict(
                        "same stage already running with different settings; cannot mutate an active generation".into()
                    ));
                }
                tx.commit().await?;
                return self.workflow(prev_id).await;
            }
            if matches!(prev_state.as_str(), "running" | "paused") {
                return Err(AppError::Conflict(
                    "another workflow is active or paused; stop or resume it before restarting"
                        .into(),
                ));
            }
            configuration = previous.try_get("configuration")?;
        }
        // A source-only recovery is an independent generation. Ordinary
        // manual stage restarts must not inherit its download-only policy.
        if let Some(base) = configuration.as_object_mut() {
            base.remove("source_recovery");
            base.remove("manual_download_only");
            base.remove("manual_download_enqueued");
        }
        if changes.contains_key("source_recovery") {
            return Err(AppError::Invalid(
                "source recovery is an internal operation".into(),
            ));
        }
        // A new manual stage cannot inherit a past explicit posting intent.
        if matches!(stage, Stage::Subtitle | Stage::Publish)
            && !changes.contains_key("after_render_publish")
        {
            if let Some(base) = configuration.as_object_mut() {
                base.remove("after_render_publish");
                base.remove("after_render_input");
            }
        }
        if stage == Stage::Subtitle && !changes.contains_key("subtitle_resume_plan") {
            if let Some(base) = configuration.as_object_mut() {
                base.remove("subtitle_resume_plan");
            }
        }
        // A fresh standalone subtitle request is a new execution policy,
        // not a merge with stale manual parameters or prior selective plan.
        if stage == Stage::Subtitle
            && changes.contains_key("standalone_subtitle_runtime_profile")
            && !changes.contains_key("selective_retranslate")
        {
            if let Some(base) = configuration.as_object_mut() {
                for key in [
                    "legacy_auto_runtime_profile",
                    "subtitle",
                    "render",
                    "selective_retranslate",
                    "subtitle_resume_plan",
                    "auto_publish",
                    "auto_publish_platforms",
                    "auto_dub_p2",
                    "dubbing",
                    "publish",
                    "auto_publish_dubbing_job_id",
                ] {
                    base.remove(key);
                }
            }
        }
        if let (Some(base), Some(overrides)) = (configuration.as_object_mut(), Some(changes)) {
            for (key, value) in overrides {
                if (key == "subtitle" || key == "render")
                    && let (Some(src), Some(dst)) = (
                        value.as_object(),
                        base.get_mut(key).and_then(Value::as_object_mut),
                    )
                {
                    for (field, content) in src {
                        dst.insert(field.clone(), content.clone());
                    }
                    continue;
                }
                base.insert(key.clone(), value.clone());
            }
        }
        // Reserved internal flags cannot be injected through generic restart overrides.
        if let Some(base) = configuration.as_object_mut() {
            let auto_retry = allow_post_publish
                && changes
                    .get("manual_dub_operation_key")
                    .is_some_and(Value::is_null)
                && base.get("post_publish_auto_append") == Some(&json!(true));
            base.remove("p1_first");
            base.remove("parallel_echo");
            base.remove("parallel_youdub");
            base.remove("post_publish_p2");
            base.remove("post_publish_auto_append");
            if let Some(pub_id) = post_publish {
                base.clear();
                base.extend(changes.clone());
                base.remove("p1_first");
                base.remove("parallel_echo");
                base.remove("parallel_youdub");
                if crate::media::dubbing::echo_selected() {
                    base.insert("parallel_echo".into(), json!(true));
                }
                base.insert("post_publish_p2".into(), json!(pub_id));
                base.insert("post_publish_auto_append".into(), json!(auto_retry));
                base.insert("auto_publish".into(), json!(false));
                base.insert("auto_publish_platforms".into(), json!([]));
                base.insert("dubbing".into(), json!({"enabled":true}));
            }
        }
        // Preconditions are checked in the same transaction as workflow creation.
        // Source files are separately validated by the stage worker before use.
        let asset_needed = match stage {
            Stage::Download => None,
            Stage::Subtitle | Stage::Render | Stage::Dubbing => Some("video_raw"),
            Stage::Publish => Some("video_final"),
            Stage::Cleanup => unreachable!(),
        };
        if let Some(kind) = asset_needed {
            let has_asset: bool = sqlx::query_scalar(
                "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1
                  AND kind::text=$2)",
            )
            .bind(task_id)
            .bind(kind)
            .fetch_one(&mut *tx)
            .await?;
            if !has_asset
                && !(stage == Stage::Publish
                    && sqlx::query_scalar::<_, bool>(
                        "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1
                 AND kind='video_raw'::asset_kind)",
                    )
                    .bind(task_id)
                    .fetch_one(&mut *tx)
                    .await?)
            {
                return Err(AppError::Conflict(format!(
                    "stage {} requires an existing V2 {kind} asset",
                    stage.as_str()
                )));
            }
        }
        if matches!(stage, Stage::Render | Stage::Dubbing) {
            let has_subtitle: bool = sqlx::query_scalar(
                "SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1
                 AND kind='subtitle_srt'::asset_kind)",
            )
            .bind(task_id)
            .fetch_one(&mut *tx)
            .await?;
            if !has_subtitle {
                return Err(AppError::Conflict(
                    "requested stage needs a translated SRT".into(),
                ));
            }
        }
        if stage == Stage::Publish {
            let has_meta: bool = sqlx::query_scalar(
                "SELECT EXISTS(SELECT 1 FROM vr2_publish_meta WHERE task_id=$1)",
            )
            .bind(task_id)
            .fetch_one(&mut *tx)
            .await?;
            let inline = configuration.pointer("/publish/bilibili").is_some();
            if !has_meta && !inline {
                return Err(AppError::Conflict(
                    "manual publication requires validated Bilibili metadata".into(),
                ));
            }
        }
        let generation: i32 = sqlx::query_scalar(
            "SELECT COALESCE(MAX(generation),0)+1 FROM vr2_workflows WHERE task_id=$1",
        )
        .bind(task_id)
        .fetch_one(&mut *tx)
        .await?;
        let workflow_id = Uuid::new_v4();
        sqlx::query(
            "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
             VALUES($1,$2,$3,'running',$4,$5)",
        )
        .bind(workflow_id)
        .bind(task_id)
        .bind(generation)
        .bind(stage.as_str())
        .bind(&configuration)
        .execute(&mut *tx)
        .await?;
        Self::insert_job(&mut tx, workflow_id, task_id, generation, stage).await?;
        // Clear only internal error status, never platform history or artifacts.
        let task_status = match stage {
            Stage::Download => "CREATED",
            Stage::Subtitle => "DOWNLOADED",
            Stage::Render => "SUBTITLE_READY",
            Stage::Dubbing | Stage::Publish => "RENDERED",
            Stage::Cleanup => unreachable!(),
        };
        sqlx::query(
            "UPDATE tasks SET status=lower($1)::task_status,error_code=NULL,error_message=NULL,
             updated_at=now() WHERE id=$2",
        )
        .bind(if post_publish.is_some() {
            "PUBLISHED"
        } else {
            task_status
        })
        .bind(task_id)
        .execute(&mut *tx)
        .await?;
        Self::event(
            &mut tx,
            workflow_id,
            None,
            "workflow.restarted_from_stage",
            json!({"generation":generation,"stage":stage.as_str()}),
        )
        .await?;
        tx.commit().await?;
        self.workflow(workflow_id).await
    }

    /// Called only under the ownership-cutover transaction, after validating
    /// all historical side effects and media. Never creates a publish job.
    pub(crate) async fn adopt_resume(
        tx: &mut Transaction<'_, Postgres>,
        task: Uuid,
        stage: Stage,
    ) -> AppResult<Uuid> {
        let status = match stage {
            Stage::Download => "created",
            Stage::Subtitle => "downloaded",
            Stage::Render => "subtitle_ready",
            _ => return Err(AppError::Invalid("unsafe adoption resume stage".into())),
        };
        let generation: i32 = sqlx::query_scalar(
            "SELECT COALESCE(MAX(generation),0)+1 FROM vr2_workflows WHERE task_id=$1",
        )
        .bind(task)
        .fetch_one(&mut **tx)
        .await?;
        let id = Uuid::new_v4();
        sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES($1,$2,$3,'running',$4,$5)")
            .bind(id).bind(task).bind(generation).bind(stage.as_str())
            .bind(json!({"auto_publish":false,"auto_publish_platforms":[],"auto_dub_p2":false,"historical_adoption":true}))
            .execute(&mut **tx).await?;
        Self::insert_job(tx, id, task, generation, stage).await?;
        sqlx::query("UPDATE tasks SET status=$2::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1")
            .bind(task).bind(status).execute(&mut **tx).await?;
        Self::event(
            tx,
            id,
            None,
            "workflow.historical_adopted",
            json!({"stage":stage.as_str(),"generation":generation,"automatic_publish":false}),
        )
        .await?;
        Ok(id)
    }
    async fn insert_job(
        tx: &mut Transaction<'_, Postgres>,
        workflow_id: Uuid,
        task_id: Uuid,
        generation: i32,
        stage: Stage,
    ) -> AppResult<()> {
        let operation_key = format!("vr2:{workflow_id}:{}:{generation}", stage.as_str());
        // Never advance a cursor on a conflicting key or a suppressed insert.
        let inserted = sqlx::query(
            "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine) VALUES($1,$2,$3,$4,$5,$6,'{}'::jsonb,$7,'rust-v2') ON CONFLICT(operation_key) DO NOTHING"
        ).bind(Uuid::new_v4()).bind(workflow_id).bind(task_id)
            .bind(stage.as_str()).bind(generation).bind(operation_key)
            .bind(if stage == Stage::Publish {1i32} else if stage == Stage::Download {
                let manual: bool = sqlx::query_scalar("SELECT COALESCE(configuration->'manual_download_only'='true'::jsonb,false) AND NOT COALESCE(configuration->'manual_download_enqueued'='true'::jsonb,false) FROM vr2_workflows WHERE id=$1")
                    .bind(workflow_id).fetch_one(&mut **tx).await?;
                if manual { 1i32 } else { 4i32 }
            } else {5i32})
            .execute(&mut **tx).await?;
        if inserted.rows_affected() != 1 {
            return Err(AppError::Conflict(
                "successor operation not inserted".into(),
            ));
        }
        Ok(())
    }
    pub(crate) async fn event(
        tx: &mut Transaction<'_, Postgres>,
        workflow_id: Uuid,
        job_id: Option<Uuid>,
        kind: &str,
        details: Value,
    ) -> AppResult<()> {
        sqlx::query(
            "INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES($1,$2,$3,$4,$5)",
        )
        .bind(Uuid::new_v4())
        .bind(workflow_id)
        .bind(job_id)
        .bind(kind)
        .bind(details)
        .execute(&mut **tx)
        .await?;
        Ok(())
    }
    pub async fn workflow(&self, id: Uuid) -> AppResult<WorkflowInfo> {
        sqlx::query_as(
            "SELECT id,task_id,generation,state,current_stage,configuration,last_error,created_at,updated_at FROM vr2_workflows WHERE id=$1"
        ).bind(id).fetch_optional(&self.db.pool).await?
            .ok_or_else(|| AppError::NotFound(format!("workflow {id}")))
    }
    pub async fn jobs(&self, id: Uuid) -> AppResult<Vec<Value>> {
        let rows = sqlx::query(
            "SELECT id,stage,state,attempts,max_attempts,operation_key,external_ticket,lease_until,available_at,last_error,result,created_at,updated_at FROM vr2_jobs WHERE workflow_id=$1 ORDER BY created_at,id"
        ).bind(id).fetch_all(&self.db.pool).await?;
        Ok(rows
            .into_iter()
            .map(|r| {
                json!({
                    "id":r.get::<Uuid,_>("id"),"stage":r.get::<String,_>("stage"),
                    "state":r.get::<String,_>("state"),"attempts":r.get::<i32,_>("attempts"),
                    "max_attempts":r.get::<i32,_>("max_attempts"),
                    "operation_key":r.get::<String,_>("operation_key"),
                    "external_ticket":r.get::<Option<String>,_>("external_ticket"),
                    "lease_until":r.get::<Option<chrono::DateTime<chrono::Utc>>,_>("lease_until"),
                    "available_at":r.get::<chrono::DateTime<chrono::Utc>,_>("available_at"),
                    "last_error":r.get::<Option<String>,_>("last_error"),
                    "result":r.get::<Option<Value>,_>("result"),
                    "created_at":r.get::<chrono::DateTime<chrono::Utc>,_>("created_at"),
                    "updated_at":r.get::<chrono::DateTime<chrono::Utc>,_>("updated_at")
                })
            })
            .collect())
    }
    /// Quarantine a bounded set of expired irreversible publishes. Acquire
    /// locks in the same order as normal transitions and Python's original
    /// publisher reconciliation: Task -> Workflow -> Job -> PublishBatch.
    /// The earlier bulk UPDATE locked Jobs before Tasks, which could deadlock
    /// concurrent Python Task -> Batch settlement during a rolling migration.
    pub async fn quarantine_expired_publish(&self) -> AppResult<u64> {
        let candidates = sqlx::query(
            "SELECT id,task_id,workflow_id FROM vr2_jobs
            WHERE stage='publish' AND ((state='running' AND lease_until<now())
                OR (state='awaiting' AND COALESCE(external_ticket,'') NOT LIKE 'native-batch:%' AND updated_at<now()-interval '48 hours'))
            ORDER BY updated_at,id LIMIT 100",
        )
        .fetch_all(&self.db.pool)
        .await?;
        let mut count = 0;
        for candidate in candidates {
            let task_id: Uuid = candidate.try_get("task_id")?;
            let workflow_id: Uuid = candidate.try_get("workflow_id")?;
            let job_id: Uuid = candidate.try_get("id")?;
            let mut tx = self.db.pool.begin().await?;
            sqlx::query("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
                .bind(task_id)
                .fetch_one(&mut *tx)
                .await?;
            sqlx::query("SELECT id FROM vr2_workflows WHERE id=$1 FOR UPDATE")
                .bind(workflow_id)
                .fetch_one(&mut *tx)
                .await?;
            let fenced=sqlx::query("UPDATE vr2_jobs SET state='unknown',lease_token=NULL,
                lease_until=NULL,last_error='publish ownership expired; external outcome must be verified',
                updated_at=now() WHERE id=$1 AND stage='publish'
                AND ((state='running' AND lease_until<now())
                    OR (state='awaiting' AND COALESCE(external_ticket,'') NOT LIKE 'native-batch:%' AND updated_at<now()-interval '48 hours'))
                RETURNING id")
                .bind(job_id).fetch_optional(&mut *tx).await?;
            if fenced.is_none() {
                tx.commit().await?;
                continue;
            }
            crate::bilibili_publish_v1::mark_uncertain(
                &mut tx,
                workflow_id,
                "native publish lease expired; confirm external Bilibili archive manually",
            )
            .await?;
            sqlx::query(
                "UPDATE vr2_workflows SET state='unknown',
                last_error='publish outcome unconfirmed',updated_at=now()
                WHERE id=$1 AND state='running'",
            )
            .bind(workflow_id)
            .execute(&mut *tx)
            .await?;
            Self::event(
                &mut tx,
                workflow_id,
                Some(job_id),
                "publish.unknown",
                json!({"reason":"lease_expired"}),
            )
            .await?;
            tx.commit().await?;
            count += 1;
        }
        Ok(count)
    }
    /// Re-read the mirror in a new statement AFTER Task -> Workflow -> Job
    /// locks. A heartbeat finishing during lock acquisition must be visible.
    /// Keep the original token until its mirror has been checked and reset.
    async fn reclaim_media_leases(&self, mode: &str) -> AppResult<u64> {
        const MIRROR_OWNED: &str = "COALESCE(s.task_id=j.task_id AND s.operation_key=j.operation_key AND
            ((s.status='queued' AND s.lease_owner IS NULL AND s.lease_until IS NULL) OR
             (s.status='running' AND s.lease_owner=j.lease_token::text AND s.lease_until<=clock_timestamp())),false)";
        const SCOPE: &str = " FROM operation_inbox j
            JOIN pipeline_runs w ON w.id=j.workflow_id AND w.task_id=j.task_id
            JOIN tasks t ON t.id=j.task_id
            WHERE j.runtime_engine='rust-v2' AND j.status='running'
            AND j.lease_until<=clock_timestamp() AND w.generation=j.generation AND t.runtime_owner='rust'
            AND t.status<>'canceled' AND t.stopped_status IS NULL
            AND (($1='paused' AND w.state='paused' AND j.stage IN ('download','subtitle','render','dubbing')
              AND (w.current_stage=j.stage OR (j.stage='dubbing' AND
                (w.request_json->'parallel_youdub'='true'::jsonb OR w.request_json->'parallel_echo'='true'::jsonb)))
              AND NOT EXISTS(SELECT FROM render_executions e WHERE e.job_id=j.id
                AND e.state IN ('running','uploading') AND e.lease_until>clock_timestamp()))
            OR ($1='subtitle' AND j.stage='subtitle' AND j.attempt_count<j.max_attempts
              AND w.state='running' AND w.current_stage=j.stage))";
        let candidates = sqlx::query(&format!("SELECT j.id,j.task_id,j.workflow_id{SCOPE}
            ORDER BY EXISTS(SELECT FROM subtitle_jobs s WHERE s.id=j.id AND NOT {MIRROR_OWNED}),j.lease_until,j.id LIMIT 100"))
            .bind(mode).fetch_all(&self.db.pool).await?;
        let mut count = 0;
        for candidate in candidates {
            let id: Uuid = candidate.try_get("id")?;
            let task: Uuid = candidate.try_get("task_id")?;
            let flow: Uuid = candidate.try_get("workflow_id")?;
            let mut tx = self.db.pool.begin().await?;
            sqlx::query("SET LOCAL lock_timeout='1s'").execute(&mut *tx).await?;
            sqlx::query("SET LOCAL statement_timeout='3s'").execute(&mut *tx).await?;
            let parent: Option<Uuid> = sqlx::query_scalar("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
                .bind(task).fetch_optional(&mut *tx).await?;
            if parent.is_none() { continue; }
            let parent: Option<Uuid> = sqlx::query_scalar("SELECT id FROM pipeline_runs WHERE id=$1 AND task_id=$2 FOR UPDATE")
                .bind(flow).bind(task).fetch_optional(&mut *tx).await?;
            if parent.is_none() { continue; }
            let stage: Option<String> = sqlx::query_scalar(&format!("SELECT j.stage{SCOPE}
                AND j.id=$2 AND j.task_id=$3 AND j.workflow_id=$4 FOR UPDATE OF j SKIP LOCKED"))
                .bind(mode).bind(id).bind(task).bind(flow).fetch_optional(&mut *tx).await?;
            let Some(stage) = stage else { continue; };
            if stage == "subtitle" {
                let mirror: Option<bool> = sqlx::query_scalar(&format!("SELECT {MIRROR_OWNED}
                    FROM subtitle_jobs s JOIN operation_inbox j ON j.id=s.id WHERE j.id=$1 FOR UPDATE OF s"))
                    .bind(id).fetch_optional(&mut *tx).await?;
                if mirror == Some(false) {
                    tracing::warn!(job_id=%id, action=mode, "subtitle maintenance held: mirror ownership or active lease conflict");
                    sqlx::query("INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)
                        SELECT gen_random_uuid(),j.workflow_id,j.id,'job.maintenance_held',
                        jsonb_build_object('stage','subtitle','reason','subtitle mirror ownership or active lease conflict',
                          'action',$1::text,'lease_token',j.lease_token::text) FROM operation_inbox j WHERE j.id=$2
                        AND NOT EXISTS(SELECT FROM workflow_events e WHERE e.job_id=j.id
                          AND (e.kind='job.reboot_held' OR (e.kind='job.maintenance_held' AND e.details->>'action'=$1))
                          AND e.details->>'lease_token' IS NOT DISTINCT FROM j.lease_token::text)")
                        .bind(mode).bind(id).execute(&mut *tx).await?;
                    tx.commit().await?;
                    continue;
                }
                sqlx::query("UPDATE subtitle_jobs s SET status='queued',lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now()
                    FROM operation_inbox j WHERE j.id=$1 AND s.id=j.id AND s.task_id=j.task_id
                    AND s.operation_key=j.operation_key AND s.status='running' AND s.lease_owner=j.lease_token::text
                    AND s.lease_until<=clock_timestamp()")
                    .bind(id).execute(&mut *tx).await?;
            }
            if mode == "paused" {
                sqlx::query("INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)
                    SELECT gen_random_uuid(),workflow_id,id,'job.paused_lease_reclaimed',
                    jsonb_build_object('previous_lease_until',lease_until,'attempts_preserved',attempt_count)
                    FROM operation_inbox WHERE id=$1").bind(id).execute(&mut *tx).await?;
            }
            sqlx::query("UPDATE operation_inbox SET status='pending',lease_token=NULL,lease_until=NULL,
                lease_owner=CASE WHEN $1='paused' THEN NULL ELSE lease_owner END,
                heartbeat_at=CASE WHEN $1='paused' THEN NULL ELSE heartbeat_at END,available_at=now(),updated_at=now()
                WHERE id=$2").bind(mode).bind(id).execute(&mut *tx).await?;
            tx.commit().await?;
            count += 1;
        }
        Ok(count)
    }
    pub async fn requeue_expired_subtitles(&self) -> AppResult<u64> {
        self.reclaim_media_leases("subtitle").await
    }
    pub async fn reclaim_paused_media_leases(&self) -> AppResult<u64> {
        self.reclaim_media_leases("paused").await
    }
    /// A crashed worker consumes its claimed attempt, just like a normal
    /// stage failure. Terminalize only the current reversible stage after
    /// the last lease expired; paused/canceled/older generations are untouched.
    pub async fn reconcile_exhausted_jobs(&self) -> AppResult<u64> {
        // Same restricted admission as the C subtitle lane, including BEFORE
        // LIMIT. An unrelated mirror must not consume the page or be retired.
        const SUBTITLE_PARENT: &str = "w.task_id=j.task_id AND w.current_stage=j.stage
            AND t.stopped_status IS NULL AND t.status NOT IN ('failed','canceled','published','publishing')
            AND j.external_ticket IS NULL
            AND NOT EXISTS(SELECT FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation)";
        let mirror_scope = |lock: &str| format!("(NOT EXISTS(SELECT FROM subtitle_jobs s WHERE s.id=j.id) OR EXISTS(
            SELECT FROM subtitle_jobs s WHERE s.id=j.id AND s.task_id=j.task_id AND s.operation_key=j.operation_key
            AND ((s.status='queued' AND s.lease_owner IS NULL AND s.lease_until IS NULL) OR
            (s.status='running' AND s.lease_owner=j.lease_token::text AND s.lease_until<=clock_timestamp())){lock}))");
        let conflicts = sqlx::query_scalar::<_, Uuid>(&format!("SELECT j.id FROM vr2_jobs j
            JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id
            WHERE j.stage='subtitle' AND w.state='running' AND w.generation=j.generation AND t.runtime_owner='rust'
            AND j.attempts>=j.max_attempts
            AND (j.state='pending' OR (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))
            AND {SUBTITLE_PARENT} AND NOT {} ORDER BY j.updated_at,j.id LIMIT 100", mirror_scope("")))
            .fetch_all(&self.db.pool).await?;
        for id in conflicts {
            tracing::warn!(job_id=%id, "subtitle exhaustion held: mirror ownership or active lease conflict");
        }
        let candidates=sqlx::query(&format!("SELECT j.id,j.task_id,j.workflow_id FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id
            WHERE t.runtime_owner='rust' AND t.status<>'canceled'::task_status
              AND w.state='running' AND (w.current_stage=j.stage OR (j.stage='dubbing' AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb))) AND w.generation=j.generation
              AND j.stage<>'publish' AND j.attempts>=j.max_attempts
              AND (j.state='pending' OR (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))
              AND (j.stage<>'subtitle' OR ({SUBTITLE_PARENT} AND {}))
            ORDER BY j.updated_at,j.id LIMIT 100", mirror_scope(""))).fetch_all(&self.db.pool).await?;
        let mut changed = 0;
        for candidate in candidates {
            let id: Uuid = candidate.try_get("id")?;
            let task: Uuid = candidate.try_get("task_id")?;
            let flow: Uuid = candidate.try_get("workflow_id")?;
            let mut tx = self.db.pool.begin().await?;
            sqlx::query("SET LOCAL lock_timeout='1s'").execute(&mut *tx).await?;
            sqlx::query("SET LOCAL statement_timeout='3s'").execute(&mut *tx).await?;
            let active:Option<Uuid>=sqlx::query_scalar("SELECT id FROM tasks WHERE id=$1 AND runtime_owner='rust' AND status<>'canceled'::task_status FOR UPDATE").bind(task).fetch_optional(&mut *tx).await?;
            if active.is_none() {
                continue;
            }
            let active:Option<Uuid>=sqlx::query_scalar("SELECT id FROM vr2_workflows WHERE id=$1 AND task_id=$2 AND state='running' FOR UPDATE").bind(flow).bind(task).fetch_optional(&mut *tx).await?;
            if active.is_none() {
                continue;
            }
            let stage: Option<String> = sqlx::query_scalar("SELECT stage FROM vr2_jobs
                WHERE id=$1 AND task_id=$2 AND workflow_id=$3 FOR UPDATE SKIP LOCKED")
                .bind(id).bind(task).bind(flow).fetch_optional(&mut *tx).await?;
            let Some(locked_stage) = stage else { continue; };
            if locked_stage == "subtitle" {
                let eligible: Option<Uuid> = sqlx::query_scalar(&format!("SELECT j.id FROM vr2_jobs j
                    JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id
                    WHERE j.id=$1 AND j.task_id=$2 AND j.workflow_id=$3
                    AND {SUBTITLE_PARENT} AND {}", mirror_scope(" FOR UPDATE OF s SKIP LOCKED")))
                    .bind(id).bind(task).bind(flow).fetch_optional(&mut *tx).await?;
                if eligible.is_none() {
                    tracing::warn!(job_id=%id, "subtitle exhaustion held: mirror ownership or active lease conflict");
                    continue;
                }
            }
            let row=sqlx::query("UPDATE vr2_jobs j SET state='failed',last_error='stage attempt budget exhausted after worker lease expiry',lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now()
                WHERE j.id=$1 AND j.task_id=$2 AND j.workflow_id=$3 AND j.stage<>'publish' AND j.attempts>=j.max_attempts
                 AND (j.state='pending' OR (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp())))
                 AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=j.workflow_id AND w.state='running' AND (w.current_stage=j.stage OR (j.stage='dubbing' AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb))) AND w.generation=j.generation)
                RETURNING j.stage,j.attempts").bind(id).bind(task).bind(flow).fetch_optional(&mut *tx).await?;
            let Some(row) = row else {
                continue;
            };
            let stage: String = row.try_get("stage")?;
            let attempts: i32 = row.try_get("attempts")?;
            let error = "stage attempt budget exhausted after worker lease expiry";
            if stage == "subtitle" {
                sqlx::query("UPDATE subtitle_jobs s SET status='failed',error_message=$2,lease_owner=NULL,lease_until=NULL,updated_at=now() FROM vr2_jobs j WHERE j.id=$1 AND s.id=j.id AND s.task_id=j.task_id AND s.operation_key=j.operation_key").bind(id).bind(error).execute(&mut *tx).await?;
            }
            let independent:bool=sqlx::query_scalar("SELECT $2='dubbing' AND COALESCE((configuration->'parallel_echo'='true'::jsonb OR configuration->'parallel_youdub'='true'::jsonb),false) AND current_stage<>'dubbing' FROM vr2_workflows WHERE id=$1").bind(flow).bind(&stage).fetch_one(&mut *tx).await?;
            if !independent {
                sqlx::query("UPDATE vr2_workflows SET state='failed',last_error=$2,updated_at=now() WHERE id=$1").bind(flow).bind(error).execute(&mut *tx).await?;
                sqlx::query("UPDATE tasks SET status='failed'::task_status,error_code='V2_WORKFLOW_FAILED',error_message=$2,updated_at=now() WHERE id=$1 AND status NOT IN ('published'::task_status,'canceled'::task_status)").bind(task).bind(error).execute(&mut *tx).await?;
            }
            Self::event(&mut tx,flow,Some(id),"job.failed_attempt",json!({"stage":stage,"attempts":attempts,"state":"failed","reason":"lease_attempt_budget_exhausted"})).await?;
            tx.commit().await?;
            changed += 1;
        }
        Ok(changed)
    }
    /// Claims are atomically fenced by a new UUID and a renewed PostgreSQL lease.
    /// The claim query can be safely used by multiple processes.
    pub async fn claim(&self) -> AppResult<Option<WorkItem>> {
        self.claim_scoped(None).await
    }
    /// Optional exact task/workflow scope for a controlled media-only trial.
    pub async fn claim_scoped(&self, scope: Option<(Uuid, Uuid)>) -> AppResult<Option<WorkItem>> {
        let echo = crate::media::dubbing::echo_selected();
        let starting = if echo {
            crate::settings::effective(&self.db, crate::youdub_control_v1::ECHO_GATE).await?
        } else {
            Value::Null
        };
        let ready = starting["state"] == "starting" && crate::media::dubbing::echo_healthy().await;
        let mut tx = self.db.pool.begin().await?;
        // Serialize admission, but do not make every idle worker wait behind
        // the winner. Contending pollers skip this cycle and retry after the
        // configured worker_poll interval; the transaction holding the fence
        // still enforces the global queue limits.
        let admission_lock: bool = sqlx::query_scalar(
            "SELECT pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",
        )
        .fetch_one(&mut *tx)
        .await?;
        if !admission_lock {
            tx.rollback().await?;
            return Ok(None);
        }
        let paused:bool=sqlx::query_scalar("SELECT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)")
            .fetch_one(&mut *tx).await?;
        if paused {
            tx.commit().await?;
            return Ok(None);
        }
        if echo && ready {
            sqlx::query("UPDATE app_settings SET value_json=jsonb_build_object('state','running'),updated_at=now() WHERE key=$1 AND value_json=$2")
                .bind(crate::youdub_control_v1::ECHO_GATE).bind(starting).execute(&mut *tx).await?;
        }
        let echo_paused: bool = if echo {
            sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM app_settings WHERE key=$1 AND value_json->>'state' IN('paused','starting'))")
                .bind(crate::youdub_control_v1::ECHO_GATE).fetch_one(&mut *tx).await?
        } else {
            false
        };
        let raw_limit: Option<Value> = sqlx::query_scalar(
            "SELECT value_json FROM app_settings WHERE key='workflow.youtube_download_concurrency'",
        )
        .fetch_optional(&mut *tx)
        .await?;
        let max_downloads =
            crate::subtitle_queue_v1::read_concurrency(&raw_limit.unwrap_or(Value::Null));
        let stage_limit = |key: &str, default: i64| {
            std::env::var(key)
                .ok()
                .and_then(|v| v.parse::<i64>().ok())
                .unwrap_or(default)
                .clamp(1, 32)
        };
        let subtitle_limit = stage_limit("VIDEOROLL_V2_SUBTITLE_SLOTS", 3);
        let render_limit = crate::media::hardware_admission::render_capacity();
        let publish_limit = stage_limit("VIDEOROLL_V2_PUBLISH_SLOTS", 1);
        // Pipeline concurrency is distinct from the single native GPU lock.
        let dubbing_limit = stage_limit("VIDEOROLL_V2_DUBBING_SLOTS", 1).min(2);
        // One additional admitted workflow can use the independent CPU lane
        // while the original two GPU-bound workflows make progress. Only a
        // fenced TTS completion receipt releases the GPU admission budget.
        let cpu_extra = crate::media::dubbing::cpu_extra_slots();
        // Keep one slot available for short media when two dubbing slots
        // exist. Unknown durations are conservatively classified as long.
        // Manual task priority and the existing bounded age penalty remain.
        let long_ms = std::env::var("VIDEOROLL_V2_DUBBING_LONG_MINUTES")
            .ok()
            .and_then(|s| s.parse::<i64>().ok())
            .unwrap_or(30)
            .clamp(5, 240)
            * 60000;
        // Render admission is work-conserving. Priority and bounded cost aging
        // below favor short jobs without permanently reserving an idle slot.
        let row = sqlx::query(
            r#"WITH next AS (
                SELECT j.id,j.state AS prior_state,j.lease_until AS prior_lease_until FROM vr2_jobs j
                JOIN vr2_workflows w ON w.id=j.workflow_id
                JOIN tasks t ON t.id=j.task_id
                LEFT JOIN LATERAL (
                    SELECT a.duration_ms FROM assets a
                    WHERE a.task_id=j.task_id AND a.kind='video_raw'::asset_kind
                    ORDER BY a.created_at DESC,a.id DESC LIMIT 1
                ) media ON true
                WHERE w.state='running' AND t.runtime_owner='rust' AND t.status <> 'canceled'::task_status
                  AND ($4::uuid IS NULL OR (j.task_id=$4 AND j.workflow_id=$5))
                  AND (w.current_stage=j.stage OR (j.stage='dubbing' AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb))) AND w.generation=j.generation AND j.attempts<j.max_attempts
                  AND (j.stage<>'dubbing' OR j.result->'local_render_ready'='true'::jsonb OR NOT COALESCE(
                    CASE WHEN jsonb_typeof(w.configuration#>'{dubbing,enabled}')='boolean' THEN (w.configuration#>>'{dubbing,enabled}')::boolean END,
                    CASE WHEN jsonb_typeof(w.configuration->'auto_dub_p2')='boolean' THEN (w.configuration->>'auto_dub_p2')::boolean END,
                    (SELECT value_json->'auto_dub_p2'='true'::jsonb FROM app_settings WHERE key='subtitle.auto_profile'),false)
                    OR EXISTS(SELECT 1 FROM vr2_jobs sj WHERE sj.workflow_id=w.id AND sj.stage='subtitle' AND sj.state='succeeded' AND sj.result->'no_speech'='true'::jsonb)
                    OR (
                      (SELECT count(*) FROM vr2_jobs dj JOIN vr2_workflows dw ON dw.id=dj.workflow_id WHERE dj.stage='dubbing' AND dj.state='running' AND dj.lease_until>now() AND dw.state='running' AND dj.id<>j.id AND dw.generation=dj.generation AND NOT COALESCE(dj.result->'local_render_ready'='true'::jsonb,false))<($10::bigint+$12::bigint)
                      AND (SELECT count(*) FROM vr2_jobs dj JOIN vr2_workflows dw ON dw.id=dj.workflow_id WHERE dj.stage='dubbing' AND dj.state='running' AND dj.lease_until>now() AND dw.state='running' AND dj.id<>j.id AND dw.generation=dj.generation
                        AND NOT COALESCE(dj.result->'local_render_ready'='true'::jsonb,false)
                        AND NOT ($12::bigint>0 AND COALESCE(dj.result->'dubbing_cpu_ready'='true'::jsonb,false)))<$10::bigint
                    ))
                  AND (j.stage<>'dubbing' OR j.result->'local_render_ready'='true'::jsonb OR $10::bigint<2
                    OR (media.duration_ms>0 AND media.duration_ms<=$11::bigint)
                    OR NOT EXISTS (
                        SELECT 1 FROM vr2_jobs lj JOIN vr2_workflows lw ON lw.id=lj.workflow_id
                        JOIN tasks lt ON lt.id=lj.task_id
                        LEFT JOIN LATERAL (
                            SELECT a.duration_ms FROM assets a WHERE a.task_id=lj.task_id
                              AND a.kind='video_raw'::asset_kind
                            ORDER BY a.created_at DESC,a.id DESC LIMIT 1
                        ) lm ON true
                        WHERE lj.id<>j.id AND lj.stage='dubbing' AND lj.state='running'
                          AND lj.lease_until>clock_timestamp() AND lw.state='running'
                          AND lw.generation=lj.generation AND lt.runtime_owner='rust'
                          AND lt.status<>'canceled'::task_status
                          AND NOT COALESCE(lj.result->'local_render_ready'='true'::jsonb,false)
                          AND NOT ($12::bigint>0 AND COALESCE(lj.result->'dubbing_cpu_ready'='true'::jsonb,false))
                          AND (lm.duration_ms IS NULL OR lm.duration_ms<=0 OR lm.duration_ms>$11::bigint)
                    ))
                  AND (NOT $6::bool OR j.stage<>'dubbing' OR NOT COALESCE(
                    CASE WHEN jsonb_typeof(w.configuration#>'{dubbing,enabled}')='boolean' THEN (w.configuration#>>'{dubbing,enabled}')::boolean END,
                    CASE WHEN jsonb_typeof(w.configuration->'auto_dub_p2')='boolean' THEN (w.configuration->>'auto_dub_p2')::boolean END,
                    (SELECT value_json->'auto_dub_p2'='true'::jsonb FROM app_settings WHERE key='subtitle.auto_profile'),false)
                    OR EXISTS(SELECT 1 FROM vr2_jobs sj WHERE sj.workflow_id=w.id AND sj.stage='subtitle' AND sj.state='succeeded' AND sj.result->'no_speech'='true'::jsonb))
                  AND (
                     (j.state='pending' AND j.available_at<=now())
                     OR (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=clock_timestamp()) AND j.stage <> 'publish')
                  )
                  AND (
                    j.stage <> 'download' OR (
                      (SELECT count(*) FROM vr2_jobs dj
                        JOIN vr2_workflows dw ON dw.id=dj.workflow_id
                        JOIN tasks dt ON dt.id=dj.task_id
                        WHERE dt.runtime_owner='rust' AND dt.status<>'canceled'::task_status
                          AND dw.current_stage=dj.stage AND dw.generation=dj.generation
                          AND dj.stage='download' AND dj.state='running'
                          AND dj.lease_until>now() AND dw.state='running')
                      +
                      (SELECT count(*) FROM operation_inbox op
                        WHERE op.operation_key LIKE 'youtube-download:%'
                          AND op.status='processing' AND op.lease_until>now())
                    ) < $3
                  )
                  -- P2 may synthesize alongside P1, but a ready mux must
                  -- wait for the same generation's P1 receipt without burning retries.
                  AND (j.stage<>'dubbing' OR NOT COALESCE(j.result->'local_render_ready'='true'::jsonb,false)
                    OR NOT EXISTS(SELECT 1 FROM vr2_jobs p1 WHERE p1.workflow_id=j.workflow_id
                        AND p1.generation=j.generation AND p1.stage='render' AND p1.state<>'succeeded'))
                  -- Ready local P2 mux continuations retain bounded IO admission;
                  -- no native dubbing slot or video encoder is held.
                  AND (NOT (j.stage='render' OR (j.stage='dubbing' AND COALESCE(j.result->'local_render_ready'='true'::jsonb,false))) OR
                    (SELECT count(*) FROM vr2_jobs x JOIN vr2_workflows f ON f.id=x.workflow_id
                      WHERE x.id<>j.id AND x.state='running' AND x.lease_until>clock_timestamp()
                      AND f.state='running' AND f.generation=x.generation
                      AND (x.stage='render' OR (x.stage='dubbing' AND x.result->'local_render_ready'='true'::jsonb)))<$8::bigint)
                   -- No hard short-job reservation: admitted encodes are not
                   -- preempted; the bounded ordering below governs the next claim.
                  -- Bound disk backlog of ready audio artifacts without
                  -- forcing a renderer to occupy a native dubbing slot.
                  AND (j.stage<>'dubbing' OR j.result->'local_render_ready'='true'::jsonb OR
                    (SELECT count(*) FROM vr2_jobs x JOIN vr2_workflows f ON f.id=x.workflow_id
                     WHERE x.stage='dubbing' AND x.id<>j.id AND x.state IN ('pending','running')
                      AND f.state='running' AND f.generation=x.generation AND x.result->'local_render_ready'='true'::jsonb)<GREATEST(4,$8::bigint*2))
                  AND (j.stage NOT IN ('subtitle','render','publish') OR
                    (SELECT count(*) FROM vr2_jobs x
                     JOIN vr2_workflows f ON f.id=x.workflow_id
                     JOIN tasks owner ON owner.id=x.task_id
                     WHERE x.stage=j.stage AND x.id<>j.id
                     AND x.state='running' AND x.lease_until>clock_timestamp()
                     AND f.state='running' AND f.generation=x.generation
                     AND f.current_stage=x.stage AND owner.runtime_owner='rust'
                     AND owner.status<>'canceled'::task_status)
                    < CASE j.stage WHEN 'subtitle' THEN $7::bigint WHEN 'render' THEN $8::bigint ELSE $9::bigint END)
                -- A bounded duration penalty favors shorter pending dubbing jobs;
                -- it cannot indefinitely defer long jobs or preempt a live run.
                ORDER BY t.priority DESC,
                  j.available_at + CASE WHEN j.stage='render' OR (j.stage='dubbing' AND j.result->'local_render_ready'='true'::jsonb) THEN
                    LEAST(interval '20 minutes',GREATEST(interval '0 seconds',
                      COALESCE(CASE WHEN jsonb_typeof(j.result->'estimated_render_seconds')='number' THEN (j.result->>'estimated_render_seconds')::double precision END,
                         COALESCE(NULLIF(media.duration_ms,0),$11::bigint)::double precision/2500.0)
                      * interval '1 second'))
                    WHEN j.stage='download' THEN
                    -- A size estimate is normally available only after probing or a
                    -- previous attempt. Unknown sizes receive a modest penalty;
                    -- aging limits the maximum advantage of a small download.
                    LEAST(interval '5 minutes', GREATEST(interval '0 seconds',
                      COALESCE(NULLIF(t.download_stage_total_bytes,0),268435456)::double precision / 4194304.0 * interval '1 second'))
                    WHEN j.stage='dubbing' THEN
                    LEAST(interval '30 minutes', GREATEST(interval '0 seconds',
                      COALESCE(NULLIF(media.duration_ms,0),$11::bigint)::double precision
                      * interval '1 millisecond'))
                    ELSE interval '0 seconds' END,
                  j.created_at,j.id
                FOR UPDATE OF j SKIP LOCKED LIMIT 1
            ) UPDATE vr2_jobs j SET state='running',lease_token=$1,
                lease_until=clock_timestamp()+($2 * interval '1 second'),
                attempts=attempts+1,started_at=COALESCE(started_at,now()),
                result=CASE WHEN j.stage='dubbing' AND j.result->'local_render_ready'='true'::jsonb THEN COALESCE(j.result,'{}'::jsonb)-'render_progress'
                            WHEN j.stage='dubbing' THEN COALESCE(j.result,'{}'::jsonb)-'dubbing_progress'-'dubbing_cpu_ready'-'render_progress'
                            WHEN j.stage='render' THEN COALESCE(j.result,'{}'::jsonb)-'render_progress' ELSE j.result END,
                updated_at=now() FROM next WHERE j.id=next.id
                RETURNING j.id,j.workflow_id,j.task_id,j.stage,j.generation,j.operation_key,
                          j.lease_token,j.attempts,j.max_attempts,j.payload,next.prior_state,next.prior_lease_until"#,
        )
        .bind(Uuid::new_v4())
        .bind(self.lease_seconds())
        .bind(max_downloads)
        .bind(scope.map(|s| s.0))
        .bind(scope.map(|s| s.1))
        .bind(echo_paused)
        .bind(subtitle_limit)
        .bind(render_limit)
        .bind(publish_limit)
        .bind(dubbing_limit)
        .bind(long_ms)
        .bind(cpu_extra)
        .fetch_optional(&mut *tx)
        .await?;
        if let Some(r) = row.as_ref() {
            Self::event(&mut tx,r.try_get("workflow_id")?,Some(r.try_get("id")?),"job.claimed",
                json!({"stage":r.try_get::<String,_>("stage")?,"attempts":r.try_get::<i32,_>("attempts")?,
                    "previous_state":r.try_get::<String,_>("prior_state")?,
                    "previous_lease_until":r.try_get::<Option<chrono::DateTime<chrono::Utc>>,_>("prior_lease_until")?,
                    "lease_token":r.try_get::<Uuid,_>("lease_token")?,
                    "boot_id":std::fs::read_to_string("/proc/sys/kernel/random/boot_id").ok().map(|v|v.trim().to_owned()),
                    "host":std::fs::read_to_string("/etc/hostname").ok().map(|v|v.trim().to_owned())})).await?;
        }
        tx.commit().await?;
        let Some(row) = row else { return Ok(None) };
        let name: String = row.try_get("stage")?;
        let stage = Stage::from_name(&name)
            .ok_or_else(|| AppError::Invalid(format!("unrecognized stage: {name}")))?;
        Ok(Some(WorkItem {
            id: row.try_get("id")?,
            workflow_id: row.try_get("workflow_id")?,
            task_id: row.try_get("task_id")?,
            stage,
            generation: row.try_get("generation")?,
            operation_key: row.try_get("operation_key")?,
            lease_token: row.try_get("lease_token")?,
            attempts: row.try_get("attempts")?,
            max_attempts: row.try_get("max_attempts")?,
            payload: row.try_get("payload")?,
        }))
    }
    pub async fn heartbeat(&self, item: &WorkItem) -> AppResult<bool> {
        let result = sqlx::query(
             "UPDATE vr2_jobs SET lease_until=clock_timestamp()+($1 * interval '1 second'),updated_at=now() WHERE id=$2 AND lease_token=$3 AND state='running' AND lease_until>clock_timestamp() AND EXISTS(SELECT 1 FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id WHERE w.id=vr2_jobs.workflow_id AND w.state='running' AND (w.current_stage=vr2_jobs.stage OR (vr2_jobs.stage='dubbing' AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb))) AND w.generation=vr2_jobs.generation AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status)"
        ).bind(self.lease_seconds()).bind(item.id).bind(item.lease_token)
            .execute(&self.db.pool).await?;
        let held = result.rows_affected() == 1;
        if held && item.stage == Stage::Subtitle {
            sqlx::query("UPDATE subtitle_jobs s SET lease_until=j.lease_until,heartbeat_at=now()
                FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
                WHERE s.id=j.id AND s.operation_key=j.operation_key AND s.lease_owner=$3::text
                AND j.id=$1 AND j.lease_token=$2 AND j.state='running' AND w.state='running' AND s.status::text='running'")
                .bind(item.id).bind(item.lease_token).bind(item.lease_token.to_string())
                .execute(&self.db.pool).await?;
        }
        Ok(held)
    }
    async fn transition(
        &self,
        item: &WorkItem,
        outcome: StageOutcome,
        allow_awaiting: bool,
    ) -> AppResult<()> {
        // Strict lock order: parent task -> workflow -> child job.
        let mut tx = self.db.pool.begin().await?;
        let task_state: Option<String> =
            sqlx::query_scalar("SELECT upper(status::text) FROM tasks WHERE id=$1 FOR UPDATE")
                .bind(item.task_id)
                .fetch_optional(&mut *tx)
                .await?;
        let Some(task_state) = task_state else {
            return Err(AppError::NotFound("task disappeared".into()));
        };
        let workflow_state: Option<String> =
            sqlx::query_scalar("SELECT state FROM vr2_workflows WHERE id=$1 FOR UPDATE")
                .bind(item.workflow_id)
                .fetch_optional(&mut *tx)
                .await?;
        let Some(workflow_state) = workflow_state else {
            return Err(AppError::NotFound("workflow disappeared".into()));
        };
        let job = sqlx::query(
            "SELECT state,lease_token,external_ticket,COALESCE(lease_until>clock_timestamp(),false) AS lease_active FROM vr2_jobs WHERE id=$1 FOR UPDATE",
        )
        .bind(item.id)
        .fetch_optional(&mut *tx)
        .await?
        .ok_or_else(|| AppError::NotFound("job disappeared".into()))?;
        let job_state: String = job.try_get("state")?;
        let lease_token: Option<Uuid> = job.try_get("lease_token")?;
        if let StageOutcome::Awaiting { ticket } = &outcome {
            if ticket.starts_with("native-batch:")
                && job
                    .try_get::<Option<String>, _>("external_ticket")?
                    .as_deref()
                    == Some(ticket.as_str())
                && matches!(job_state.as_str(), "awaiting" | "unknown" | "succeeded")
            {
                tx.commit().await?;
                return Ok(());
            }
        }
        if job_state == "succeeded" {
            tx.commit().await?;
            return Ok(());
        }
        if job_state != "running"
            || lease_token != Some(item.lease_token)
            || !job.try_get::<bool, _>("lease_active")?
        {
            return Err(AppError::Conflict(
                "stale or superseded job completion".into(),
            ));
        }
        if workflow_state != "running" || task_state == "CANCELED" {
            return Err(AppError::Conflict(
                "parent workflow stopped; side-effect completion requires reconciliation".into(),
            ));
        }
        match outcome {
            StageOutcome::Awaiting { ticket } => {
                if !allow_awaiting || ticket.is_empty() || ticket.len() > 1024 {
                    return Err(AppError::Invalid("invalid external ticket".into()));
                }
                sqlx::query("UPDATE vr2_jobs SET state='awaiting',external_ticket=$1,lease_token=NULL,lease_until=NULL,updated_at=now() WHERE id=$2")
                    .bind(&ticket).bind(item.id).execute(&mut *tx).await?;
                Self::event(
                    &mut tx,
                    item.workflow_id,
                    Some(item.id),
                    "job.awaiting",
                    json!({"ticket":ticket}),
                )
                .await?;
            }
            StageOutcome::LocalRenderReady { estimated_seconds } => {
                if item.stage != Stage::Dubbing || !allow_awaiting {
                    return Err(AppError::Conflict(
                        "local render handoff requires an owned dubbing job".into(),
                    ));
                }
                let changed=sqlx::query("UPDATE operation_inbox j SET status='pending',lease_token=NULL,lease_owner=NULL,lease_until=NULL,
                    attempt_count=GREATEST(0,attempt_count-1),available_at=now(),
                    result_json=COALESCE(j.result_json,'{}'::jsonb)||jsonb_build_object('local_render_ready',true,'estimated_render_seconds',$2::bigint,'local_render_ready_at',now()),
                    updated_at=now() FROM pipeline_runs w,tasks t
                    WHERE j.id=$1 AND j.status='running' AND j.lease_token=$3 AND j.lease_until>clock_timestamp()
                    AND j.runtime_engine='rust-v2' AND j.stage='dubbing' AND j.workflow_id=$4 AND j.task_id=$5 AND j.generation=$6
                    AND NOT COALESCE(j.result_json->'local_render_ready'='true'::jsonb,false)
                    AND w.id=j.workflow_id AND w.task_id=j.task_id AND w.generation=j.generation AND w.engine='rust-v2' AND w.state='running'
                    AND (w.current_stage='dubbing' OR w.request_json->'parallel_youdub'='true'::jsonb)
                    AND t.id=j.task_id AND t.runtime_owner='rust' AND t.status<>'canceled'::task_status")
                    .bind(item.id).bind(estimated_seconds.clamp(1,86400) as i64).bind(item.lease_token)
                    .bind(item.workflow_id).bind(item.task_id).bind(item.generation)
                    .execute(&mut *tx).await?.rows_affected();
                if changed != 1 {
                    return Err(AppError::Conflict("local render handoff lost lease".into()));
                }
                Self::event(
                    &mut tx,
                    item.workflow_id,
                    Some(item.id),
                    "job.local_render_ready",
                    json!({"estimated_seconds":estimated_seconds}),
                )
                .await?;
            }
            completed @ (StageOutcome::Completed { .. } | StageOutcome::Skipped { .. }) => {
                Self::settle_locked(&mut tx, item, completed.result_payload()).await?;
            }
        }
        tx.commit().await?;
        Ok(())
    }
    async fn settle_locked(
        tx: &mut Transaction<'_, Postgres>,
        item: &WorkItem,
        result: Value,
    ) -> AppResult<()> {
        let p2_pending = if item.stage == Stage::Dubbing {
            sqlx::query_scalar::<_,bool>("SELECT EXISTS(SELECT 1 FROM render_executions WHERE job_id=$1 AND runtime_engine='rust-v2' AND mode='dub_burn_in')").bind(item.id).fetch_one(&mut **tx).await?
        } else {
            false
        };
        if p2_pending
            || (item.stage == Stage::Dubbing
                && result["mode"] == crate::media::dubbing_handoff::MODE)
        {
            if result["mode"] != crate::media::dubbing_handoff::MODE
                || result["remote_completed"] != true
            {
                return Err(AppError::Conflict(
                    "P2 requires exact completed renderer receipt".into(),
                ));
            }
            let execution = result["remote_execution_id"]
                .as_str()
                .and_then(|s| Uuid::parse_str(s).ok())
                .ok_or_else(|| AppError::Conflict("P2 execution identity missing".into()))?;
            let row=sqlx::query("SELECT render_spec,output_json,uploaded_asset_id FROM render_executions WHERE id=$1 AND job_id=$2 AND task_id=$3 AND workflow_id=$4 AND runtime_engine='rust-v2' AND state='completed' AND mode='dub_burn_in' FOR UPDATE").bind(execution).bind(item.id).bind(item.task_id).bind(item.workflow_id).fetch_optional(&mut **tx).await?.ok_or_else(||AppError::Conflict("P2 render receipt missing".into()))?;
            let stored: Value = row.try_get("output_json")?;
            let spec: Value = row.try_get("render_spec")?;
            let asset: Uuid = row.try_get("uploaded_asset_id")?;
            let key = result["storage_key"]
                .as_str()
                .ok_or_else(|| AppError::Conflict("P2 output key missing".into()))?;
            let expected = crate::remote_render::output_key(item.task_id, execution);
            let owned:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM assets WHERE id=$1 AND task_id=$2 AND kind::text='video_dubbed' AND storage_key=$3)").bind(asset).bind(item.task_id).bind(key).fetch_one(&mut **tx).await?;
            if stored != result || key != expected || !owned || result["asset_id"] != json!(asset) {
                return Err(AppError::Conflict("P2 output receipt differs".into()));
            }
            let request = &spec["request"];
            let input = request["input_key"]
                .as_str()
                .ok_or_else(|| AppError::Conflict("P2 input missing".into()))?;
            let subtitle = request["dubbing_source_srt_key"]
                .as_str()
                .ok_or_else(|| AppError::Conflict("P2 source subtitles missing".into()))?;
            let native = request["dubbing_model_job_id"]
                .as_str()
                .and_then(|s| Uuid::parse_str(s).ok())
                .ok_or_else(|| AppError::Conflict("P2 model job missing".into()))?;
            let written=sqlx::query("UPDATE operation_inbox SET dubbing_source_video_key=$2,dubbing_source_srt_key=$3,dubbing_output_video_key=$4,dubbing_model_job_id=$5,dubbing_model_status='succeeded',dubbing_run_created_at=now() WHERE id=$1 AND stage='dubbing' AND status='awaiting' AND dubbing_model_status IS NULL").bind(item.id).bind(input).bind(subtitle).bind(key).bind(native).execute(&mut **tx).await?.rows_affected();
            if written != 1 {
                return Err(AppError::Conflict("P2 completion ownership lost".into()));
            }
        }
        if item.stage == Stage::Publish && result.get("skipped").is_none() {
            if !crate::publish::has_confirmed_result(&result) {
                return Err(AppError::Invalid(
                    "publish completion requires a verified receipt".into(),
                ));
            }
            let standalone = crate::bilibili_publish_v1::mark_confirmed(tx, item, &result).await?;
            // Enqueue and hold the SRT before cleanup can run. A savepoint
            // isolates optional subtitle failure from confirmed publication.
            if result["native_bilibili"] == true
                && !matches!(
                    std::env::var("VIDEOROLL_V2_BILIBILI_SUBTITLES")
                        .ok()
                        .as_deref(),
                    Some("false" | "0")
                )
            {
                sqlx::query("SAVEPOINT bili_subtitle_optional")
                    .execute(&mut **tx)
                    .await?;
                match crate::bili_subtitles::enqueue_locked(tx, item, &result).await {
                    Ok(_) => {}
                    Err(error) => {
                        sqlx::query("ROLLBACK TO SAVEPOINT bili_subtitle_optional")
                            .execute(&mut **tx)
                            .await?;
                        tracing::warn!(job_id=%item.id,%error,"optional subtitle enqueue deferred; publication remains confirmed");
                    }
                }
                sqlx::query("RELEASE SAVEPOINT bili_subtitle_optional")
                    .execute(&mut **tx)
                    .await?;
            }
            if standalone {
                sqlx::query("UPDATE tasks SET status='published'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1 AND status <> 'canceled'::task_status")
                    .bind(item.task_id).execute(&mut **tx).await?;
            }
        }
        if item.stage == Stage::Subtitle {
            sqlx::query("UPDATE subtitle_jobs SET status='succeeded',progress=100,error_message=NULL,
                request_json=jsonb_set(request_json,'{artifacts}',COALESCE(request_json->'artifacts','{}'::jsonb)||$3::jsonb),
                lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now()
                WHERE id=$1 AND operation_key=$2")
                .bind(item.id).bind(&item.operation_key)
                .bind(if result["no_speech"]==true {json!({"no_speech_detected":true})}else{json!({})})
                .execute(&mut **tx).await?;
        }
        sqlx::query("UPDATE vr2_jobs SET state='succeeded',result=$1,last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now() WHERE id=$2")
            .bind(&result).bind(item.id).execute(&mut **tx).await?;
        Self::event(
            tx,
            item.workflow_id,
            Some(item.id),
            "job.succeeded",
            json!({"stage":item.stage,"result":result}),
        )
        .await?;
        let recovery: Option<Value> = if item.stage == Stage::Download {
            sqlx::query_scalar(
                "SELECT configuration->'source_recovery' FROM vr2_workflows WHERE id=$1",
            )
            .bind(item.workflow_id)
            .fetch_one(&mut **tx)
            .await?
        } else {
            None
        };
        if let Some(recovery) = recovery {
            let proof: crate::ingest::SourceRecovery = serde_json::from_value(recovery)
                .map_err(|_| AppError::Conflict("invalid source recovery proof".into()))?;
            if result["storage_key"] != json!(proof.storage_key)
                || result["sha256"] != json!(proof.sha256)
                || result["size_bytes"] != json!(proof.size_bytes)
            {
                return Err(AppError::Conflict(
                    "source recovery receipt differs from original asset".into(),
                ));
            }
            sqlx::query("UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1")
                .bind(item.workflow_id)
                .execute(&mut **tx)
                .await?;
            sqlx::query("UPDATE tasks SET status='downloaded'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1")
                .bind(item.task_id).execute(&mut **tx).await?;
            Self::event(
                tx,
                item.workflow_id,
                Some(item.id),
                "workflow.source_recovered",
                json!({"asset_id":proof.asset_id}),
            )
            .await?;
            return Ok(());
        }
        // The original manual download action completes at the source asset;
        // only the automatic pipeline advances to subtitle processing.
        if item.stage == Stage::Download {
            let manual: bool = sqlx::query_scalar("SELECT COALESCE(configuration->'manual_download_only'='true'::jsonb,false) FROM vr2_workflows WHERE id=$1")
                .bind(item.workflow_id).fetch_one(&mut **tx).await?;
            if manual {
                sqlx::query(
                    "UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1",
                )
                .bind(item.workflow_id)
                .execute(&mut **tx)
                .await?;
                Self::event(
                    tx,
                    item.workflow_id,
                    Some(item.id),
                    "workflow.succeeded",
                    json!({}),
                )
                .await?;
                return Ok(());
            }
        }
        let configuration: Value =
            sqlx::query_scalar("SELECT configuration FROM vr2_workflows WHERE id=$1")
                .bind(item.workflow_id)
                .fetch_one(&mut **tx)
                .await?;
        // A post-publication dubbing workflow must never create a new Publish stage.
        if item.stage == Stage::Dubbing && configuration["post_publish_p2"].is_string() {
            // The append reconciler consumes durable completed receipts.
            // An append admission error must never roll back media completion.
            if result.get("skipped").is_some() {
                sqlx::query("UPDATE vr2_workflows SET configuration=configuration-'post_publish_p2',updated_at=now() WHERE id=$1").bind(item.workflow_id).execute(&mut **tx).await?;
            }
            sqlx::query("UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1")
                .bind(item.workflow_id)
                .execute(&mut **tx)
                .await?;
            Self::event(
                tx,
                item.workflow_id,
                Some(item.id),
                "workflow.post_publish_dubbing_completed",
                json!({}),
            )
            .await?;
            return Ok(());
        }
        let mut next = item.stage.after();
        // One durable workflow, two independent stage leases. The primary
        // stage remains the subtitle/render/publish cursor, while Index-Echo
        // can claim its own operation immediately after download.
        let echo = crate::media::dubbing::echo_selected();
        // YouDub requires the P1 translation. Start it after Subtitle settles,
        // alongside P1 rendering; retain historical video-only Echo semantics.
        if ((item.stage == Stage::Download && echo)
            || (item.stage == Stage::Subtitle
                && !echo
                && configuration["parallel_echo"] != true
                && configuration["parallel_youdub"] != true))
            && configuration.get("after_render_publish").is_none()
            && configuration.get("bilibili_direct_v1").is_none()
            && configuration.get("auto_publish_dubbing_job_id").is_none()
        {
            let profile: Value = sqlx::query_scalar(
                "SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'",
            )
            .fetch_optional(&mut **tx)
            .await?
            .unwrap_or_else(|| json!({}));
            let (enabled, platforms) =
                crate::task_manual::auto_platform_selection(&profile, &configuration)?;
            if (!enabled || platforms.is_empty() || platforms == ["bilibili"])
                && crate::media::dubbing::dubbing_enabled(&profile, &configuration)?
            {
                let mut patch = json!({"dubbing":{"enabled":true},"auto_publish":enabled,"auto_publish_platforms":platforms});
                patch[if echo {
                    "parallel_echo"
                } else {
                    "parallel_youdub"
                }] = json!(true);
                sqlx::query("UPDATE vr2_workflows SET configuration=configuration||$2::jsonb,updated_at=now() WHERE id=$1").bind(item.workflow_id).bind(patch).execute(&mut **tx).await?;
                Self::insert_job(
                    tx,
                    item.workflow_id,
                    item.task_id,
                    item.generation,
                    Stage::Dubbing,
                )
                .await?;
                Self::event(
                    tx,
                    item.workflow_id,
                    Some(item.id),
                    "workflow.parallel_dubbing_scheduled",
                    json!({}),
                )
                .await?;
            }
        }
        if configuration["parallel_echo"] == true || configuration["parallel_youdub"] == true {
            if item.stage == Stage::Render {
                next = Some(Stage::Publish);
            }
            // Early P2 completion must not advance or finish the primary
            // cursor. P1 settlement owns the decision about the archive.
            if item.stage == Stage::Dubbing {
                let cursor: String =
                    sqlx::query_scalar("SELECT current_stage FROM vr2_workflows WHERE id=$1")
                        .bind(item.workflow_id)
                        .fetch_one(&mut **tx)
                        .await?;
                if cursor == "dubbing" {
                    sqlx::query(
                        "UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1",
                    )
                    .bind(item.workflow_id)
                    .execute(&mut **tx)
                    .await?;
                }
                Self::event(
                    tx,
                    item.workflow_id,
                    Some(item.id),
                    "workflow.parallel_dubbing_completed",
                    json!({}),
                )
                .await?;
                return Ok(());
            }
            if item.stage == Stage::Publish {
                let dub: (Uuid, String, Option<Value>) = sqlx::query_as(
                    "SELECT id,state,result FROM vr2_jobs WHERE workflow_id=$1 AND stage='dubbing'
                    AND task_id=$2 AND generation=$3 AND operation_key=$4 FOR UPDATE",
                )
                .bind(item.workflow_id)
                .bind(item.task_id)
                .bind(item.generation)
                .bind(format!(
                    "vr2:{}:dubbing:{}",
                    item.workflow_id, item.generation
                ))
                .fetch_one(&mut **tx)
                .await?;
                let pending = matches!(dub.1.as_str(), "pending" | "running" | "awaiting");
                let ready = dub.1 == "succeeded"
                    && dub.2.as_ref().is_some_and(|r| r.get("skipped").is_none());
                if crate::bili_p2::receipt_aid(&result).is_ok() {
                    // P1 was uploaded alone. Preserve the media until P2
                    // succeeds, or until an operator explicitly cancels.
                    sqlx::query("UPDATE vr2_workflows SET configuration=configuration||$2::jsonb,updated_at=now() WHERE id=$1").bind(item.workflow_id).bind(json!({"post_publish_p2":item.id,"post_publish_auto_append":true})).execute(&mut **tx).await?;
                    sqlx::query("UPDATE tasks SET status='published'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1 AND status<>'canceled'::task_status").bind(item.task_id).execute(&mut **tx).await?;
                    if pending {
                        next = Some(Stage::Dubbing);
                    } else if !ready && dub.1 == "succeeded" {
                        sqlx::query("UPDATE vr2_workflows SET configuration=configuration-'post_publish_p2' WHERE id=$1").bind(item.workflow_id).execute(&mut **tx).await?;
                        next = Some(Stage::Cleanup);
                    } else {
                        next = None;
                    }
                } else if result["parts"] == 2 && crate::publish::has_confirmed_result(&result) {
                    next = Some(Stage::Cleanup);
                } else if pending {
                    // No verified native archive; keep P2 isolated without
                    // scheduling a second publication.
                    next = Some(Stage::Dubbing);
                }
            }
        }
        if let Some(next) = next {
            // Only parallel Publish -> Dubbing reuses an existing operation.
            // Its exact, still-pending branch is locked above.
            if !(item.stage == Stage::Publish && next == Stage::Dubbing) {
                Self::insert_job(tx, item.workflow_id, item.task_id, item.generation, next).await?;
            }
            sqlx::query("UPDATE vr2_workflows SET current_stage=$1,updated_at=now() WHERE id=$2")
                .bind(next.as_str())
                .bind(item.workflow_id)
                .execute(&mut **tx)
                .await?;
        } else {
            sqlx::query("UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1")
                .bind(item.workflow_id)
                .execute(&mut **tx)
                .await?;
            Self::event(
                tx,
                item.workflow_id,
                Some(item.id),
                "workflow.succeeded",
                json!({}),
            )
            .await?;
        }
        Ok(())
    }
    pub async fn complete(&self, item: &WorkItem, outcome: StageOutcome) -> AppResult<()> {
        self.transition(item, outcome, true).await
    }
    /// The task, workflow and operation are locked. An idempotent read does
    /// not use this check: its cursor has already advanced. Return whether
    /// this is an independent P2 that may not advance or fail P1.
    async fn current_render_parent(
        tx: &mut Transaction<'_, Postgres>,
        job: Uuid,
        task: Uuid,
        flow: Uuid,
        stage: &str,
        generation: i32,
    ) -> AppResult<bool> {
        sqlx::query_scalar(&format!("SELECT w.current_stage<>j.stage FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id AND w.engine='rust-v2'
            JOIN tasks t ON t.id=w.task_id AND t.id=j.task_id
            WHERE j.id=$1 AND j.task_id=$2 AND j.workflow_id=$3 AND j.stage=$4 AND j.generation=$5
            AND j.runtime_engine='rust-v2' {}", crate::render_events::CURRENT_PARENT_SQL))
            .bind(job).bind(task).bind(flow).bind(stage).bind(generation)
            .fetch_optional(&mut **tx).await?
            .ok_or_else(|| AppError::Conflict("stale render operation".into()))
    }

    /// An acknowledged external operation is never assumed to have completed.
    /// A matching callback ticket and idempotent duplicate callback are required.
    pub async fn complete_external(
        &self,
        job_id: Uuid,
        ticket: &str,
        result: Value,
    ) -> AppResult<()> {
        if ticket.starts_with("native-batch:") {
            return Err(AppError::Conflict(
                "native batch settles only from original target receipts".into(),
            ));
        }
        if ticket.len() > 1024 || ticket.is_empty() {
            return Err(AppError::Invalid("external ticket required".into()));
        }
        let mut tx = self.db.pool.begin().await?;
        let peek = sqlx::query(
            "SELECT workflow_id,task_id,stage,generation,operation_key FROM vr2_jobs WHERE id=$1",
        )
        .bind(job_id)
        .fetch_optional(&mut *tx)
        .await?
        .ok_or_else(|| AppError::NotFound("job not found".into()))?;
        let task_id: Uuid = peek.try_get("task_id")?;
        let workflow_id: Uuid = peek.try_get("workflow_id")?;
        let stage = Stage::from_name(peek.try_get::<String, _>("stage")?.as_str())
            .ok_or_else(|| AppError::Invalid("bad stage".into()))?;
        let task_state: String =
            sqlx::query_scalar("SELECT upper(status::text) FROM tasks WHERE id=$1 FOR UPDATE")
                .bind(task_id)
                .fetch_one(&mut *tx)
                .await?;
        let flow_state: String =
            sqlx::query_scalar("SELECT state FROM vr2_workflows WHERE id=$1 FOR UPDATE")
                .bind(workflow_id)
                .fetch_one(&mut *tx)
                .await?;
        let job =
            sqlx::query("SELECT state,external_ticket,result FROM vr2_jobs WHERE id=$1 FOR UPDATE")
                .bind(job_id)
                .fetch_one(&mut *tx)
                .await?;
        let old_ticket: Option<String> = job.try_get("external_ticket")?;
        if old_ticket.as_deref() != Some(ticket) {
            return Err(AppError::Conflict("external ticket mismatch".into()));
        }
        let state: String = job.try_get("state")?;
        if state == "succeeded" {
            let prev: Option<Value> = job.try_get("result")?;
            if prev.as_ref() != Some(&result) {
                return Err(AppError::Conflict(
                    "different result was previously committed".into(),
                ));
            }
            tx.commit().await?;
            return Ok(());
        }
        if state != "awaiting" || flow_state != "running" || task_state == "CANCELED" {
            return Err(AppError::Conflict(
                "workflow not awaiting this external operation".into(),
            ));
        }
        let item = WorkItem {
            id: job_id,
            workflow_id,
            task_id,
            stage,
            generation: peek.try_get("generation")?,
            operation_key: peek.try_get("operation_key")?,
            lease_token: Uuid::nil(),
            attempts: 0,
            max_attempts: 0,
            payload: Value::Null,
        };
        if matches!(stage, Stage::Render | Stage::Dubbing) {
            Self::current_render_parent(
                &mut tx,
                job_id,
                task_id,
                workflow_id,
                stage.as_str(),
                item.generation,
            )
            .await?;
        }
        if stage == Stage::Render && result["remote_completed"] == true && task_state != "RENDERED" {
            let promoted = sqlx::query("UPDATE tasks SET status='rendered',updated_at=now() WHERE id=$1
                AND status IN ('created','ingested','downloaded','audio_extracted','asr_done','translated','subtitle_ready')")
                .bind(task_id).execute(&mut *tx).await?;
            if promoted.rows_affected() != 1 {
                return Err(AppError::Conflict("unexpected render task state".into()));
            }
        }
        Self::settle_locked(&mut tx, &item, result).await?;
        tx.commit().await?;
        Ok(())
    }
    /// External rendering failures preserve the original durable operation ID
    /// and are idempotently resolved only while the exact ticket is awaiting.
    pub async fn fail_external(&self, job_id: Uuid, ticket: &str, error: &str) -> AppResult<()> {
        if ticket.is_empty() || ticket.len() > 1024 {
            return Err(AppError::Invalid("external render ticket missing".into()));
        }
        let mut tx = self.db.pool.begin().await?;
        Self::queue_paused_tx(&mut tx).await?;
        let peek =
            sqlx::query("SELECT task_id,workflow_id,stage,generation FROM vr2_jobs WHERE id=$1")
                .bind(job_id)
                .fetch_optional(&mut *tx)
                .await?
                .ok_or_else(|| AppError::NotFound("external stage job missing".into()))?;
        let task_id: Uuid = peek.try_get("task_id")?;
        let workflow_id: Uuid = peek.try_get("workflow_id")?;
        if !matches!(
            peek.try_get::<String, _>("stage")?.as_str(),
            "render" | "dubbing"
        ) {
            return Err(AppError::Invalid(
                "only external renderer failure accepted".into(),
            ));
        }
        sqlx::query("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
            .bind(task_id)
            .fetch_one(&mut *tx)
            .await?;
        let flow: String =
            sqlx::query_scalar("SELECT state FROM vr2_workflows WHERE id=$1 FOR UPDATE")
                .bind(workflow_id)
                .fetch_one(&mut *tx)
                .await?;
        let row = sqlx::query(
            "SELECT state,external_ticket,last_error FROM vr2_jobs WHERE id=$1 FOR UPDATE",
        )
        .bind(job_id)
        .fetch_one(&mut *tx)
        .await?;
        if peek.try_get::<String, _>("stage")? == "dubbing" {
            let valid:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM render_executions WHERE job_id=$1 AND id::text=$2 AND runtime_engine='rust-v2' AND mode='dub_burn_in' AND state='failed')").bind(job_id).bind(ticket).fetch_one(&mut *tx).await?;
            if !valid {
                return Err(AppError::Conflict("P2 failure receipt missing".into()));
            }
        }
        let state: String = row.try_get("state")?;
        let old_ticket: Option<String> = row.try_get("external_ticket")?;
        let message = error.chars().take(1000).collect::<String>();
        if old_ticket.as_deref() == Some(ticket)
            && state == "failed"
            && flow == "failed"
            && row.try_get::<Option<String>, _>("last_error")?.as_deref() == Some(message.as_str())
        {
            tx.commit().await?;
            return Ok(());
        }
        if old_ticket.as_deref() != Some(ticket) || state != "awaiting" || flow != "running" {
            return Err(AppError::Conflict(
                "external render no longer awaiting this ticket".into(),
            ));
        }
        let independent = Self::current_render_parent(
            &mut tx,
            job_id,
            task_id,
            workflow_id,
            &peek.try_get::<String, _>("stage")?,
            peek.try_get("generation")?,
        )
        .await?;
        sqlx::query("UPDATE vr2_jobs SET state='failed',last_error=$1,finished_at=now(),updated_at=now() WHERE id=$2")
            .bind(&message).bind(job_id).execute(&mut *tx).await?;
        if !independent {
            sqlx::query(
                "UPDATE vr2_workflows SET state='failed',last_error=$1,updated_at=now() WHERE id=$2",
            )
            .bind(&message)
            .bind(workflow_id)
            .execute(&mut *tx)
            .await?;
            sqlx::query("UPDATE tasks SET status='failed'::task_status,error_code='V2_REMOTE_RENDER_FAILED',error_message=$1,updated_at=now() WHERE id=$2 AND status NOT IN ('canceled'::task_status,'published'::task_status)")
                .bind(&message).bind(task_id).execute(&mut *tx).await?;
            Self::record_queue_failure(
                &mut tx,
                task_id,
                &peek.try_get::<String, _>("stage")?,
                error,
            )
            .await?;
        }
        Self::event(
            &mut tx,
            workflow_id,
            Some(job_id),
            "render.remote_failed",
            json!({"error":message}),
        )
        .await?;
        tx.commit().await?;
        Ok(())
    }
    pub async fn fail(&self, item: &WorkItem, error: &str) -> AppResult<()> {
        let mut tx = self.db.pool.begin().await?;
        // Acquire before task/workflow locks, matching claim's lock order.
        Self::queue_paused_tx(&mut tx).await?;
        let task:Option<Uuid>=sqlx::query_scalar("SELECT id FROM tasks WHERE id=$1 AND runtime_owner='rust' AND status<>'canceled'::task_status FOR UPDATE").bind(item.task_id).fetch_optional(&mut *tx).await?;
        if task.is_none() {
            return Err(AppError::Conflict("stale stage failure ignored".into()));
        }
        let flow:Option<Uuid>=sqlx::query_scalar("SELECT id FROM vr2_workflows WHERE id=$1 AND task_id=$2 AND state='running' AND generation=$3 AND (current_stage=$4 OR ($4='dubbing' AND (configuration->'parallel_echo'='true'::jsonb OR configuration->'parallel_youdub'='true'::jsonb))) FOR UPDATE")
            .bind(item.workflow_id).bind(item.task_id).bind(item.generation).bind(item.stage.as_str()).fetch_optional(&mut *tx).await?;
        if flow.is_none() {
            return Err(AppError::Conflict("stale stage failure ignored".into()));
        }
        let row=sqlx::query("SELECT state,lease_token,attempts,max_attempts,COALESCE(lease_until>clock_timestamp(),false) AS lease_active FROM vr2_jobs WHERE id=$1 AND task_id=$2 AND workflow_id=$3 AND generation=$4 AND stage=$5 FOR UPDATE")
            .bind(item.id).bind(item.task_id).bind(item.workflow_id).bind(item.generation).bind(item.stage.as_str()).fetch_optional(&mut *tx).await?.ok_or_else(||AppError::Conflict("stale stage failure ignored".into()))?;
        let state: String = row.try_get("state")?;
        let owner: Option<Uuid> = row.try_get("lease_token")?;
        if state != "running"
            || owner != Some(item.lease_token)
            || !row.try_get::<bool, _>("lease_active")?
        {
            return Err(AppError::Conflict("stale stage failure ignored".into()));
        }
        let attempts: i32 = row.try_get("attempts")?;
        let max: i32 = row.try_get("max_attempts")?;
        let unknown = item.stage.has_irreversible_external_effect();
        let triggered =
            Self::record_queue_failure(&mut tx, item.task_id, item.stage.as_str(), error).await?;
        // The triggering local media job can safely resume from its checkpoint;
        // never reopen an irreversible publication or unknown receipt.
        let preserve_attempt = triggered
            && !unknown
            && matches!(
                item.stage,
                Stage::Download | Stage::Subtitle | Stage::Render | Stage::Dubbing
            );
        let failed = (attempts >= max && !preserve_attempt) || unknown;
        let target = if unknown {
            "unknown"
        } else if failed {
            "failed"
        } else {
            "pending"
        };
        // Retry delay is bounded; stage execution itself is lease-protected.
        let retry_seconds = std::cmp::min(900, 15 * 2i64.pow(attempts.clamp(0, 5) as u32));
        sqlx::query("UPDATE vr2_jobs SET state=$1,last_error=$2,lease_token=NULL,lease_until=NULL,available_at=now()+($3*interval '1 second'),updated_at=now(),finished_at=CASE WHEN $4 THEN now() ELSE NULL END,attempts=CASE WHEN $6 THEN GREATEST(0,attempts-1) ELSE attempts END WHERE id=$5")
            .bind(target).bind(error.chars().take(2000).collect::<String>())
            .bind(if preserve_attempt {0} else {retry_seconds}).bind(failed).bind(item.id).bind(preserve_attempt).execute(&mut *tx).await?;
        if item.stage == Stage::Subtitle {
            let statement = if failed {
                "UPDATE subtitle_jobs SET status='failed',error_message=$3,lease_owner=NULL,lease_until=NULL,updated_at=now() WHERE id=$1 AND operation_key=$2"
            } else {
                "UPDATE subtitle_jobs SET status='queued',error_message=$3,lease_owner=NULL,lease_until=NULL,updated_at=now() WHERE id=$1 AND operation_key=$2"
            };
            sqlx::query(statement)
                .bind(item.id)
                .bind(&item.operation_key)
                .bind(error.chars().take(2000).collect::<String>())
                .execute(&mut *tx)
                .await?;
        }
        let independent:bool=sqlx::query_scalar("SELECT $2='dubbing' AND COALESCE((configuration->'parallel_echo'='true'::jsonb OR configuration->'parallel_youdub'='true'::jsonb),false) AND current_stage<>'dubbing' FROM vr2_workflows WHERE id=$1").bind(item.workflow_id).bind(item.stage.as_str()).fetch_one(&mut *tx).await?;
        if failed && !independent {
            if item.stage == Stage::Publish {
                crate::bilibili_publish_v1::mark_uncertain(
                    &mut tx,
                    item.workflow_id,
                    "native publisher outcome unknown; verify Bilibili before retry",
                )
                .await?;
            }
            sqlx::query("UPDATE vr2_workflows SET state=$1,last_error=$2,updated_at=now() WHERE id=$3 AND state='running'")
                .bind(target).bind(error.chars().take(2000).collect::<String>())
                .bind(item.workflow_id).execute(&mut *tx).await?;
            if !unknown {
                sqlx::query("UPDATE tasks SET status='failed'::task_status,error_code='V2_WORKFLOW_FAILED',error_message=$1,updated_at=now() WHERE id=$2 AND status NOT IN ('published'::task_status,'canceled'::task_status)")
                    .bind(error.chars().take(1000).collect::<String>())
                    .bind(item.task_id).execute(&mut *tx).await?;
            }
        }
        Self::event(&mut tx,item.workflow_id,Some(item.id), if unknown {"job.unknown"} else {"job.failed_attempt"},
            json!({"stage":item.stage,"attempts":attempts,"state":target,"auto_paused":triggered,"error":error.chars().take(800).collect::<String>()})).await?;
        tx.commit().await?;
        Ok(())
    }
    // Parent task and workflow are already locked. Lock the original awaiting
    // render job before its execution, matching the upload lock order. A
    // paused execution retains its evidence/fence and reserves a live slot;
    // only the resumed workflow may requeue it after the worker drains.
    async fn stop_remote_render(
        tx: &mut Transaction<'_, Postgres>,
        workflow: Uuid,
        terminal: bool,
    ) -> AppResult<()> {
        sqlx::query("SELECT id FROM operation_inbox WHERE workflow_id=$1 AND runtime_engine='rust-v2' AND stage IN ('render','dubbing') AND status='awaiting' ORDER BY id FOR UPDATE")
            .bind(workflow).fetch_all(&mut **tx).await?;
        sqlx::query("UPDATE render_executions e SET state=$2,lease_until=CASE WHEN e.lease_until>now() THEN e.lease_until ELSE NULL END,
          error_message=$3,finished_at=CASE WHEN $2='canceled' THEN now() ELSE NULL END,updated_at=now()
          FROM operation_inbox j,pipeline_runs w,tasks t
          WHERE e.runtime_engine='rust-v2' AND e.workflow_id=$1 AND e.state IN ('queued','running','uploading','paused')
          AND j.id=e.job_id AND j.runtime_engine='rust-v2' AND j.stage IN ('render','dubbing') AND j.status='awaiting'
          AND j.task_id=e.task_id AND j.workflow_id=e.workflow_id AND j.external_ticket=e.id::text
          AND w.id=e.workflow_id AND w.engine='rust-v2' AND w.task_id=e.task_id
          AND t.id=e.task_id AND t.runtime_owner='rust'")
          .bind(workflow).bind(if terminal {"canceled"} else {"paused"})
          .bind(if terminal {"workflow canceled"} else {"workflow paused"}).execute(&mut **tx).await?;
        Ok(())
    }
    pub async fn pause(&self, workflow_id: Uuid) -> AppResult<WorkflowInfo> {
        let mut tx = self.db.pool.begin().await?;
        let peek = sqlx::query("SELECT task_id FROM vr2_workflows WHERE id=$1")
            .bind(workflow_id)
            .fetch_optional(&mut *tx)
            .await?
            .ok_or_else(|| AppError::NotFound("workflow not found".into()))?;
        let task_id: Uuid = peek.try_get("task_id")?;
        sqlx::query("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
            .bind(task_id)
            .fetch_one(&mut *tx)
            .await?;
        let batch_parent:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1 AND external_ticket LIKE 'native-batch:%' AND state IN ('awaiting','unknown'))").bind(workflow_id).fetch_one(&mut *tx).await?;
        if batch_parent {
            return Err(AppError::Conflict(
                "native batch publication already admitted; verify individual target receipts"
                    .into(),
            ));
        }
        let state: String =
            sqlx::query_scalar("SELECT state FROM vr2_workflows WHERE id=$1 FOR UPDATE")
                .bind(workflow_id)
                .fetch_one(&mut *tx)
                .await?;
        if !matches!(state.as_str(), "running" | "paused") {
            return Err(AppError::Conflict(format!(
                "cannot pause workflow in state {state}"
            )));
        }
        Self::stop_remote_render(&mut tx, workflow_id, false).await?;
        sqlx::query("UPDATE subtitle_jobs s SET status='queued',lease_owner=NULL,lease_until=NULL,updated_at=now() FROM vr2_jobs j WHERE j.workflow_id=$1 AND j.stage='subtitle' AND s.id=j.id AND s.operation_key=j.operation_key AND s.status::text='running'").bind(workflow_id).execute(&mut *tx).await?;
        sqlx::query("UPDATE vr2_workflows SET state='paused',updated_at=now() WHERE id=$1")
            .bind(workflow_id)
            .execute(&mut *tx)
            .await?;
        Self::event(&mut tx, workflow_id, None, "workflow.paused", json!({})).await?;
        tx.commit().await?;
        self.workflow(workflow_id).await
    }
    /// Original UI's per-task stop control, implemented as a reversible
    /// durable pause. The running stage retains its fenced lease and will be
    /// eligible for resumption when that lease expires. Never pause external
    /// publisher results that may already have caused irreversible effects.
    pub async fn stop_task_compat(&self, task_id: Uuid) -> AppResult<()> {
        let mut tx = self.db.pool.begin().await?;
        Self::lock_control_task(&mut tx, task_id).await?;
        Self::lock_control_ledgers(&mut tx).await?;
        Self::stop_task_locked(&mut tx, task_id, false).await?;
        tx.commit().await?;
        Ok(())
    }

    const STOPPABLE: &str = "t.status::text IN ('created','ingested','downloaded','audio_extracted','asr_done','translated','subtitle_ready','rendered','ready_for_review','approved')";
    // Python's bulk stop includes failed tasks with live subtitle/render
    // jobs. Also cover the equivalent reversible native operation.
    const FAILED_LIVE:&str = "t.status::text='failed' AND (
        EXISTS(SELECT 1 FROM subtitle_jobs j WHERE j.task_id=t.id AND j.status::text IN ('queued','running'))
        OR EXISTS(SELECT 1 FROM render_jobs j WHERE j.task_id=t.id AND j.status::text IN ('queued','running'))
        OR EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
          WHERE j.task_id=t.id AND w.task_id=t.id AND w.state IN ('running','paused')
          AND w.current_stage=j.stage AND w.generation=j.generation
          AND j.stage IN ('download','subtitle','render','dubbing') AND j.state IN ('pending','running','awaiting')))";

    async fn lock_control_task(tx: &mut Transaction<'_, Postgres>, task: Uuid) -> AppResult<()> {
        sqlx::query_scalar::<_, Uuid>("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
            .bind(task)
            .fetch_optional(&mut **tx)
            .await?
            .ok_or_else(|| AppError::NotFound("task not found".into()))?;
        Ok(())
    }
    async fn lock_control_ledgers(tx: &mut Transaction<'_, Postgres>) -> AppResult<()> {
        sqlx::query("LOCK TABLE pipeline_runs,operation_inbox,subtitle_jobs,render_jobs,render_executions,dubbing_jobs,publish_jobs,publish_batches,outbox_events IN SHARE ROW EXCLUSIVE MODE NOWAIT")
            .execute(&mut **tx).await.map_err(|e|if e.as_database_error().and_then(|e|e.code()).as_deref()==Some("55P03"){
                AppError::Conflict("another worker is updating task control ledgers; retry".into())
            }else{e.into()})?;
        Ok(())
    }

    /// All eligible changes commit together. A business precondition failure
    /// leaves that task unchanged; database errors roll back the whole batch.
    pub(crate) async fn bulk_task_control(&self, stop: bool) -> AppResult<(usize, usize)> {
        let mut tx = self.db.pool.begin().await?;
        let predicate = if stop {
            format!("({} OR ({}))", Self::STOPPABLE, Self::FAILED_LIVE)
        } else {
            "t.status::text='canceled' AND t.stopped_status IS NOT NULL".into()
        };
        let sql = format!(
            "SELECT t.id FROM tasks t WHERE {predicate} ORDER BY t.id LIMIT 1001 FOR UPDATE OF t"
        );
        let ids: Vec<Uuid> = sqlx::query_scalar(&sql).fetch_all(&mut *tx).await?;
        if ids.len() > 1000 {
            return Err(AppError::Conflict(
                "more than 1000 V2 tasks selected; split the operation".into(),
            ));
        }
        if !ids.is_empty() {
            Self::lock_control_ledgers(&mut tx).await?;
        }
        let mut changed = 0;
        for id in &ids {
            let result = if stop {
                Self::stop_task_locked(&mut tx, *id, true).await
            } else {
                Self::resume_task_locked(&mut tx, *id).await
            };
            match result {
                Ok(true) => changed += 1,
                Ok(false) => {}
                Err(AppError::Conflict(reason)) => {
                    tracing::debug!(task_id=%id,%reason,"bulk task control deferred")
                }
                Err(e) => return Err(e),
            }
        }
        tx.commit().await?;
        Ok((ids.len(), changed))
    }

    async fn task_control_fence(tx: &mut Transaction<'_, Postgres>, task: Uuid) -> AppResult<()> {
        let blocked:bool=sqlx::query_scalar("SELECT
          EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1 AND stage IN ('publish','sau_publish') AND state IN ('pending','queued','running','awaiting','dispatching','accepted','unknown'))
          OR EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=$1 AND (state::text IN ('draft','submitting','unknown') OR lease_owner IS NOT NULL OR lease_until IS NOT NULL OR upload_active
            OR (state::text='submitted' AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL AND NULLIF(bvid,'') IS NULL AND NULLIF(aid,'') IS NULL)))
          OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=$1 AND state NOT IN ('succeeded','failed','partial_failed'))
          OR EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=$1 AND state<>'published')
          OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=$1 AND state NOT IN ('submitted','published','failed'))
          OR EXISTS(SELECT 1 FROM pipeline_runs WHERE task_id=$1 AND state='unknown')")
            .bind(task).fetch_one(&mut **tx).await?;
        if blocked {
            return Err(AppError::Conflict(
                "unsettled publication or external workflow prevents task control".into(),
            ));
        }
        Ok(())
    }
    // Only the unique current native workflow may be paused or resumed.
    // Terminal history is not an active workflow and must remain untouched.
    async fn control_flow(
        tx: &mut Transaction<'_, Postgres>,
        task: Uuid,
    ) -> AppResult<Option<(Uuid, String, String)>> {
        let rows = sqlx::query(
            "SELECT id,state,current_stage,generation FROM vr2_workflows WHERE task_id=$1
            AND state IN ('running','paused','unknown') ORDER BY generation DESC FOR UPDATE",
        )
        .bind(task)
        .fetch_all(&mut **tx)
        .await?;
        if rows.len() > 1 {
            return Err(AppError::Conflict(
                "multiple active native workflows require reconciliation".into(),
            ));
        }
        let Some(row) = rows.first() else {
            return Ok(None);
        };
        let id: Uuid = row.try_get("id")?;
        let state: String = row.try_get("state")?;
        let stage: String = row.try_get("current_stage")?;
        let generation: i32 = row.try_get("generation")?;
        let current: bool = sqlx::query_scalar(
            "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1 AND task_id=$2
          AND stage=$3 AND generation=$4 AND state IN ('pending','running','awaiting'))
          AND NOT EXISTS(SELECT 1 FROM vr2_workflows WHERE task_id=$2 AND generation>$4)",
        )
        .bind(id)
        .bind(task)
        .bind(&stage)
        .bind(generation)
        .fetch_one(&mut **tx)
        .await?;
        if state == "unknown"
            || !current
            || !matches!(
                stage.as_str(),
                "download" | "subtitle" | "render" | "dubbing"
            )
        {
            return Err(AppError::Conflict(
                "native workflow lacks a current reversible job".into(),
            ));
        }
        Ok(Some((id, state, stage)))
    }

    // Task-level control does not transfer historical runtime ownership.
    async fn legacy_control_fence(
        tx: &mut Transaction<'_, Postgres>,
        task: Uuid,
        owner: &str,
    ) -> AppResult<()> {
        if owner == "rust" {
            return Ok(());
        }
        if owner != "python" {
            return Err(AppError::Conflict("unknown task runtime owner".into()));
        }
        let blockers = crate::task_ownership::blockers(tx, task).await?;
        if !blockers.is_empty() {
            return Err(AppError::Conflict(format!(
                "historical task requires reconciliation before control: {}",
                blockers.join(", ")
            )));
        }
        Ok(())
    }
    // Mirror the original stop contract: record cancellation intent for
    // reversible Hatchet runs, without asserting remote cancellation or
    // starting a legacy dispatcher. Resume remains fenced until reconciled.
    async fn stop_historical_runs(
        tx: &mut Transaction<'_, Postgres>,
        task: Uuid,
        owner: &str,
    ) -> AppResult<()> {
        if owner == "rust" {
            return Ok(());
        }
        if owner != "python" {
            return Err(AppError::Conflict("unknown task runtime owner".into()));
        }
        let blockers = crate::task_ownership::blockers(tx, task).await?;
        if blockers.iter().any(|b| b != "active_workflow") {
            return Err(AppError::Conflict(format!(
                "historical task requires reconciliation before control: {}",
                blockers.join(", ")
            )));
        }
        let runs=sqlx::query("SELECT id,engine,state,external_run_id FROM pipeline_runs WHERE task_id=$1 AND state NOT IN ('succeeded','failed','canceled','completed','superseded') FOR UPDATE")
            .bind(task).fetch_all(&mut **tx).await?;
        for run in &runs {
            let engine: String = run.try_get("engine")?;
            let state: String = run.try_get("state")?;
            if engine != "hatchet"
                || !matches!(
                    state.as_str(),
                    "queued"
                        | "submitting"
                        | "submitted"
                        | "running"
                        | "waiting"
                        | "launch_failed"
                        | "cancel_requested"
                )
            {
                return Err(AppError::Conflict(
                    "historical workflow needs explicit reconciliation before stop".into(),
                ));
            }
        }
        for run in runs {
            let id: Uuid = run.try_get("id")?;
            let external: Option<String> = run.try_get("external_run_id")?;
            if let Some(external) = external.filter(|s| !s.is_empty()) {
                let key = format!("workflow-cancel:{id}");
                sqlx::query("INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status) SELECT $1,'workflow.cancel','pipeline_run',$2,'subtitle_service.cancel_workflow_run',$3,$4,'pending' WHERE NOT EXISTS(SELECT 1 FROM outbox_events WHERE operation_key=$4)")
                    .bind(Uuid::new_v4()).bind(id.to_string()).bind(json!({"args":[id.to_string(),external],"queue":"subtitle-control"})).bind(key).execute(&mut **tx).await?;
            }
            sqlx::query(
                "UPDATE pipeline_runs SET state='cancel_requested',updated_at=now() WHERE id=$1",
            )
            .bind(id)
            .execute(&mut **tx)
            .await?;
        }
        Ok(())
    }
    async fn stop_task_locked(
        tx: &mut Transaction<'_, Postgres>,
        task_id: Uuid,
        bulk: bool,
    ) -> AppResult<bool> {
        let (status,stopped,owner):(String,Option<String>,String)=sqlx::query_as("SELECT upper(status::text),upper(stopped_status::text),runtime_owner FROM tasks WHERE id=$1")
            .bind(task_id).fetch_one(&mut **tx).await?;
        if status == "CANCELED" && stopped.is_some() {
            return Ok(false);
        }
        let predicate = if bulk {
            format!("({} OR ({}))", Self::STOPPABLE, Self::FAILED_LIVE)
        } else {
            Self::STOPPABLE.into()
        };
        let allowed: bool =
            sqlx::query_scalar(&format!("SELECT {predicate} FROM tasks t WHERE t.id=$1"))
                .bind(task_id)
                .fetch_one(&mut **tx)
                .await?;
        if !allowed || stopped.is_some() {
            return Err(AppError::Conflict(
                "V2 task cannot be stopped in its current state".into(),
            ));
        }
        Self::task_control_fence(tx, task_id).await?;
        Self::stop_historical_runs(tx, task_id, &owner).await?;
        if let Some((id, _, _)) = Self::control_flow(tx, task_id).await? {
            Self::stop_remote_render(tx, id, false).await?;
            sqlx::query("UPDATE subtitle_jobs s SET status='queued',lease_owner=NULL,lease_until=NULL,updated_at=now() FROM vr2_jobs j WHERE j.workflow_id=$1 AND j.stage='subtitle' AND s.id=j.id AND s.operation_key=j.operation_key AND s.status::text='running'").bind(id).execute(&mut **tx).await?;
            sqlx::query("UPDATE vr2_workflows SET state='paused',updated_at=now() WHERE id=$1")
                .bind(id)
                .execute(&mut **tx)
                .await?;
            Self::event(
                tx,
                id,
                None,
                "workflow.legacy_task_stopped",
                json!({"from_status":status}),
            )
            .await?;
        }
        sqlx::query("UPDATE tasks SET stopped_status=lower($1)::task_status,status='canceled'::task_status,updated_at=now() WHERE id=$2")
            .bind(status).bind(task_id).execute(&mut **tx).await?;
        Ok(true)
    }

    /// Restore a checkpoint, not an old terminal workflow.
    pub async fn resume_task_compat(&self, task_id: Uuid) -> AppResult<()> {
        let mut tx = self.db.pool.begin().await?;
        Self::lock_control_task(&mut tx, task_id).await?;
        Self::lock_control_ledgers(&mut tx).await?;
        Self::resume_task_locked(&mut tx, task_id).await?;
        tx.commit().await?;
        Ok(())
    }
    async fn resume_task_locked(
        tx: &mut Transaction<'_, Postgres>,
        task_id: Uuid,
    ) -> AppResult<bool> {
        let (status,stopped,owner):(String,Option<String>,String)=sqlx::query_as("SELECT upper(status::text),upper(stopped_status::text),runtime_owner FROM tasks WHERE id=$1")
            .bind(task_id).fetch_one(&mut **tx).await?;
        let Some(mut restored) = stopped.filter(|_| status == "CANCELED") else {
            return Err(AppError::Conflict(
                "V2 task was not stopped by task controls".into(),
            ));
        };
        Self::task_control_fence(tx, task_id).await?;
        Self::legacy_control_fence(tx, task_id, &owner).await?;
        if let Some((id, state, stage)) = Self::control_flow(tx, task_id).await? {
            if state != "paused" {
                return Err(AppError::Conflict("native workflow is not paused".into()));
            }
            // Remote render explicitly excludes FAILED. A verified current
            // paused operation must return to its actual stage checkpoint.
            if restored == "FAILED" {
                restored = match stage.as_str() {
                    "download" => "CREATED",
                    "subtitle" => "DOWNLOADED",
                    "render" => "SUBTITLE_READY",
                    "dubbing" => "RENDERED",
                    _ => {
                        return Err(AppError::Conflict(
                            "failed task has no reversible paused stage".into(),
                        ));
                    }
                }
                .into();
            }
            sqlx::query("UPDATE vr2_workflows SET state='running',updated_at=now() WHERE id=$1")
                .bind(id)
                .execute(&mut **tx)
                .await?;
            Self::event(
                tx,
                id,
                None,
                "workflow.legacy_task_resumed",
                json!({"restored_status":restored}),
            )
            .await?;
        } else {
            // Historical live rows cannot be relaunched safely without a
            // native owner. A quiescent terminal flow needs no revival.
            if !crate::task_ownership::blockers(tx, task_id)
                .await?
                .is_empty()
            {
                return Err(AppError::Conflict(
                    "stopped task has unsettled historical work; reconcile before resuming".into(),
                ));
            }
        }
        sqlx::query("UPDATE tasks SET status=lower($1)::task_status,stopped_status=NULL,updated_at=now() WHERE id=$2")
            .bind(restored).bind(task_id).execute(&mut **tx).await?;
        Ok(true)
    }
    /// Stop a workflow without pretending that an in-flight external publish was rejected.
    pub async fn cancel(&self, workflow_id: Uuid) -> AppResult<WorkflowInfo> {
        let mut tx = self.db.pool.begin().await?;
        let peek = sqlx::query("SELECT task_id FROM vr2_workflows WHERE id=$1")
            .bind(workflow_id)
            .fetch_optional(&mut *tx)
            .await?
            .ok_or_else(|| AppError::NotFound("workflow not found".into()))?;
        let task_id: Uuid = peek.try_get("task_id")?;
        sqlx::query("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
            .bind(task_id)
            .fetch_one(&mut *tx)
            .await?;
        let batch_parent:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE workflow_id=$1 AND external_ticket LIKE 'native-batch:%' AND state IN ('awaiting','unknown'))").bind(workflow_id).fetch_one(&mut *tx).await?;
        if batch_parent {
            return Err(AppError::Conflict(
                "native batch publication already admitted; verify individual target receipts"
                    .into(),
            ));
        }
        let state: String =
            sqlx::query_scalar("SELECT state FROM vr2_workflows WHERE id=$1 FOR UPDATE")
                .bind(workflow_id)
                .fetch_one(&mut *tx)
                .await?;
        if !matches!(state.as_str(), "running" | "paused") {
            return Err(AppError::Conflict(format!(
                "cannot cancel {state} workflow"
            )));
        }
        let risky:Option<Uuid>=sqlx::query_scalar(
            "SELECT id FROM vr2_jobs WHERE workflow_id=$1 AND stage='publish' AND state IN ('running','awaiting') FOR UPDATE"
        ).bind(workflow_id).fetch_optional(&mut *tx).await?;
        if let Some(job_id) = risky {
            sqlx::query("UPDATE vr2_jobs SET state='unknown',lease_token=NULL,lease_until=NULL,last_error='canceled during external publish: verify platform result',updated_at=now() WHERE id=$1")
                .bind(job_id).execute(&mut *tx).await?;
            crate::bilibili_publish_v1::mark_uncertain(
                &mut tx,
                workflow_id,
                "native publisher canceled while external result uncertain",
            )
            .await?;
            sqlx::query("UPDATE vr2_workflows SET state='unknown',last_error='external publish outcome uncertain',updated_at=now() WHERE id=$1")
                .bind(workflow_id).execute(&mut *tx).await?;
            Self::event(
                &mut tx,
                workflow_id,
                Some(job_id),
                "workflow.cancel_publish_unknown",
                json!({}),
            )
            .await?;
        } else {
            Self::stop_remote_render(&mut tx, workflow_id, true).await?;
            sqlx::query("UPDATE subtitle_jobs s SET status='failed',error_message='workflow canceled',lease_owner=NULL,lease_until=NULL,updated_at=now() FROM vr2_jobs j WHERE j.workflow_id=$1 AND j.stage='subtitle' AND s.id=j.id AND s.operation_key=j.operation_key AND s.status::text IN ('queued','running')").bind(workflow_id).execute(&mut *tx).await?;
            sqlx::query("UPDATE vr2_jobs SET state='canceled',lease_token=NULL,lease_until=NULL,updated_at=now() WHERE workflow_id=$1 AND state IN ('pending','running','awaiting')")
                .bind(workflow_id).execute(&mut *tx).await?;
            sqlx::query("UPDATE tasks SET status='canceled'::task_status,stopped_status=NULL,updated_at=now() WHERE id=$1 AND status<>'published'::task_status")
                .bind(task_id).execute(&mut *tx).await?;
            sqlx::query("UPDATE vr2_workflows SET state='canceled',updated_at=now() WHERE id=$1")
                .bind(workflow_id)
                .execute(&mut *tx)
                .await?;
            Self::event(&mut tx, workflow_id, None, "workflow.canceled", json!({})).await?;
        }
        tx.commit().await?;
        self.workflow(workflow_id).await
    }
    /// A human must verify the external archive outcome before resolving UNKNOWN.
    /// Recording evidence is part of the transaction and never silently resubmits.
    pub async fn resolve_unknown_publish(
        &self,
        job_id: Uuid,
        accepted: bool,
        external_id: Option<&str>,
        evidence: &str,
    ) -> AppResult<WorkflowInfo> {
        if evidence.trim().chars().count() < 12 || evidence.chars().count() > 4000 {
            return Err(AppError::Invalid(
                "verification evidence must contain 12–4000 characters".into(),
            ));
        }
        if accepted && !external_id.is_some_and(|v| (6..=200).contains(&v.len())) {
            return Err(AppError::Invalid(
                "confirmed publish requires a platform archive ID".into(),
            ));
        }
        let mut tx = self.db.pool.begin().await?;
        let peek = sqlx::query(
            "SELECT workflow_id,task_id,stage,generation,operation_key FROM vr2_jobs WHERE id=$1",
        )
        .bind(job_id)
        .fetch_optional(&mut *tx)
        .await?
        .ok_or_else(|| AppError::NotFound("publish job not found".into()))?;
        let workflow_id: Uuid = peek.try_get("workflow_id")?;
        let task_id: Uuid = peek.try_get("task_id")?;
        if peek.try_get::<String, _>("stage")? != "publish" {
            return Err(AppError::Invalid(
                "only an uncertain publish job can be reconciled".into(),
            ));
        }
        sqlx::query("SELECT id FROM tasks WHERE id=$1 FOR UPDATE")
            .bind(task_id)
            .fetch_one(&mut *tx)
            .await?;
        let flow: String =
            sqlx::query_scalar("SELECT state FROM vr2_workflows WHERE id=$1 FOR UPDATE")
                .bind(workflow_id)
                .fetch_one(&mut *tx)
                .await?;
        let job_state: String =
            sqlx::query_scalar("SELECT state FROM vr2_jobs WHERE id=$1 FOR UPDATE")
                .bind(job_id)
                .fetch_one(&mut *tx)
                .await?;
        let batch_parent:bool=sqlx::query_scalar("SELECT COALESCE(external_ticket LIKE 'native-batch:%',false) FROM vr2_jobs WHERE id=$1").bind(job_id).fetch_one(&mut *tx).await?;
        if batch_parent {
            return Err(AppError::Conflict(
                "resolve individual original publication receipts instead".into(),
            ));
        }
        if flow != "unknown" || job_state != "unknown" {
            return Err(AppError::Conflict("publish is not in UNKNOWN state".into()));
        }
        sqlx::query(
            "UPDATE vr2_workflows SET state='running',last_error=NULL,updated_at=now() WHERE id=$1",
        )
        .bind(workflow_id)
        .execute(&mut *tx)
        .await?;
        Self::event(
            &mut tx,
            workflow_id,
            Some(job_id),
            "publish.manually_reconciled",
            json!({"accepted":accepted,"external_id":external_id,"evidence":evidence}),
        )
        .await?;
        if accepted {
            let item = WorkItem {
                id: job_id,
                workflow_id,
                task_id,
                stage: Stage::Publish,
                generation: peek.try_get("generation")?,
                operation_key: peek.try_get("operation_key")?,
                lease_token: Uuid::nil(),
                attempts: 0,
                max_attempts: 0,
                payload: Value::Null,
            };
            Self::settle_locked(
                &mut tx,
                &item,
                json!({
                    "confirmed":true,"external_id":external_id,"verification":"manual"
                }),
            )
            .await?;
        } else {
            sqlx::query("UPDATE vr2_jobs SET state='pending',attempts=0,lease_token=NULL,lease_until=NULL,available_at=now(),last_error=NULL,updated_at=now() WHERE id=$1")
                .bind(job_id).execute(&mut *tx).await?;
            sqlx::query(
                "UPDATE vr2_workflows SET current_stage='publish',updated_at=now() WHERE id=$1",
            )
            .bind(workflow_id)
            .execute(&mut *tx)
            .await?;
        }
        tx.commit().await?;
        self.workflow(workflow_id).await
    }
    pub async fn resume(&self, workflow_id: Uuid) -> AppResult<WorkflowInfo> {
        let mut tx = self.db.pool.begin().await?;
        let peek = sqlx::query("SELECT task_id FROM vr2_workflows WHERE id=$1")
            .bind(workflow_id)
            .fetch_optional(&mut *tx)
            .await?
            .ok_or_else(|| AppError::NotFound("workflow not found".into()))?;
        let task_id: Uuid = peek.try_get("task_id")?;
        let task_status: String =
            sqlx::query_scalar("SELECT upper(status::text) FROM tasks WHERE id=$1 FOR UPDATE")
                .bind(task_id)
                .fetch_one(&mut *tx)
                .await?;
        if task_status == "CANCELED" {
            return Err(AppError::Conflict("task is stopped in legacy state".into()));
        }
        let updated=sqlx::query("UPDATE vr2_workflows SET state='running',updated_at=now() WHERE id=$1 AND state='paused'")
            .bind(workflow_id).execute(&mut *tx).await?;
        if updated.rows_affected() != 1 {
            return Err(AppError::Conflict("workflow is not paused".into()));
        }
        Self::event(&mut tx, workflow_id, None, "workflow.resumed", json!({})).await?;
        tx.commit().await?;
        self.workflow(workflow_id).await
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[tokio::test]
    async fn dubbing_long_short_admission_real_postgres() {
        let Ok(url) = std::env::var("VIDEOROLL_TEST_DUB_LANES_DB_URL") else {
            return;
        };
        let parsed = reqwest::Url::parse(&url).unwrap();
        assert_eq!(parsed.host_str(), Some("127.0.0.1"));
        assert_eq!(parsed.path(), "/videoroll_test");
        assert_eq!(
            std::env::var("VIDEOROLL_V2_DUBBING_SLOTS").as_deref(),
            Ok("2")
        );
        let db = Database::connect(&url).await.unwrap();
        sqlx::raw_sql(include_str!(
            "../tests/bootstrap_legacy_for_integration.sql"
        ))
        .execute(&db.pool)
        .await
        .unwrap();
        db.migrate().await.unwrap();
        let scheduler = Scheduler::new(db.clone(), Duration::from_secs(300));
        async fn fixture(db: &Database, duration: Option<i64>) -> (Uuid, Uuid) {
            let task = Uuid::new_v4();
            let flow = Uuid::new_v4();
            sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES($1,'local','own','published','rust',0,0)").bind(task).execute(&db.pool).await.unwrap();
            sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES($1,$2,1,'running','dubbing',$3)").bind(flow).bind(task).bind(json!({"auto_dub_p2":true})).execute(&db.pool).await.unwrap();
            if let Some(duration) = duration {
                let key = format!("v2/raw/{task}/source.mp4");
                let sha = "a".repeat(64);
                sqlx::query("INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES($1,$2,10,'live',now()+interval '2 days')").bind(&key).bind(&sha).execute(&db.pool).await.unwrap();
                sqlx::query("INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes,duration_ms) VALUES($1,$2,'video_raw'::asset_kind,$3,$4,10,$5)").bind(Uuid::new_v4()).bind(task).bind(&key).bind(&sha).bind(duration).execute(&db.pool).await.unwrap();
            }
            let mut tx = db.pool.begin().await.unwrap();
            Scheduler::insert_job(&mut tx, flow, task, 1, Stage::Dubbing)
                .await
                .unwrap();
            tx.commit().await.unwrap();
            (task, flow)
        }
        let long_a = fixture(&db, Some(60 * 60000)).await;
        let long_b = fixture(&db, Some(45 * 60000)).await;
        let unknown = fixture(&db, None).await;
        let short = fixture(&db, Some(10 * 60000)).await;
        let a = scheduler.claim_scoped(Some(long_a)).await.unwrap().unwrap();
        assert!(
            scheduler
                .claim_scoped(Some(long_b))
                .await
                .unwrap()
                .is_none()
        );
        assert!(
            scheduler
                .claim_scoped(Some(unknown))
                .await
                .unwrap()
                .is_none()
        );
        let b = scheduler.claim_scoped(Some(short)).await.unwrap().unwrap();
        assert_eq!(a.stage, Stage::Dubbing);
        assert_eq!(b.stage, Stage::Dubbing);
        assert!(
            scheduler
                .claim_scoped(Some(long_b))
                .await
                .unwrap()
                .is_none()
        );
        if crate::media::dubbing::parallel_phases_enabled() {
            // A verified CPU handoff frees a GPU admission, even for a long
            // video. The total cap still prevents a fourth live workflow.
            sqlx::query("UPDATE vr2_jobs SET result=COALESCE(result,'{}'::jsonb)||jsonb_build_object('dubbing_cpu_ready',true) WHERE id=$1 AND lease_token=$2")
                .bind(a.id).bind(a.lease_token).execute(&db.pool).await.unwrap();
            let c = scheduler.claim_scoped(Some(long_b)).await.unwrap().unwrap();
            assert_eq!(c.task_id, long_b.0);
            assert!(
                scheduler
                    .claim_scoped(Some(unknown))
                    .await
                    .unwrap()
                    .is_none()
            );
            let short_b = fixture(&db, Some(8 * 60000)).await;
            assert!(
                scheduler
                    .claim_scoped(Some(short_b))
                    .await
                    .unwrap()
                    .is_none()
            );
        } else {
            sqlx::query(
                "UPDATE vr2_jobs SET state='failed',lease_token=NULL,lease_until=NULL WHERE id=$1",
            )
            .bind(a.id)
            .execute(&db.pool)
            .await
            .unwrap();
            assert_eq!(
                scheduler
                    .claim_scoped(Some(long_b))
                    .await
                    .unwrap()
                    .unwrap()
                    .task_id,
                long_b.0
            );
        }
    }
    #[tokio::test]
    async fn unified_render_admission_real_postgres() {
        let Ok(url) = std::env::var("VIDEOROLL_TEST_RENDER_LANES_DB_URL") else {
            return;
        };
        let parsed = reqwest::Url::parse(&url).unwrap();
        assert_eq!(parsed.host_str(), Some("127.0.0.1"));
        assert_eq!(parsed.path(), "/videoroll_test");
        assert_eq!(
            std::env::var("VIDEOROLL_V2_RENDER_SLOTS").as_deref(),
            Ok("1")
        );
        assert_eq!(
            std::env::var("VIDEOROLL_V2_DUBBING_SLOTS").as_deref(),
            Ok("1")
        );
        let db = Database::connect(&url).await.unwrap();
        sqlx::raw_sql(include_str!(
            "../tests/bootstrap_legacy_for_integration.sql"
        ))
        .execute(&db.pool)
        .await
        .unwrap();
        db.migrate().await.unwrap();
        let scheduler = Scheduler::new(db.clone(), Duration::from_secs(300));
        async fn fixture(db: &Database, stage: Stage) -> (Uuid, Uuid) {
            let task = Uuid::new_v4();
            let flow = Uuid::new_v4();
            sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES($1,'local','own','published','rust',0,0)").bind(task).execute(&db.pool).await.unwrap();
            sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES($1,$2,1,'running',$3,$4)")
                .bind(flow).bind(task).bind(stage.as_str()).bind(json!({"auto_dub_p2":true})).execute(&db.pool).await.unwrap();
            let mut tx = db.pool.begin().await.unwrap();
            Scheduler::insert_job(&mut tx, flow, task, 1, stage)
                .await
                .unwrap();
            tx.commit().await.unwrap();
            (task, flow)
        }
        let p1 = fixture(&db, Stage::Render).await;
        let p1b = fixture(&db, Stage::Render).await;
        let p2 = fixture(&db, Stage::Dubbing).await;
        let p2b = fixture(&db, Stage::Dubbing).await;
        let first = scheduler.claim_scoped(Some(p1)).await.unwrap().unwrap();
        let d = scheduler.claim_scoped(Some(p2)).await.unwrap().unwrap();
        assert!(scheduler.claim_scoped(Some(p2b)).await.unwrap().is_none());
        scheduler
            .complete(
                &d,
                StageOutcome::LocalRenderReady {
                    estimated_seconds: 60,
                },
            )
            .await
            .unwrap();
        let (status,attempts,ready):(String,i32,bool)=sqlx::query_as("SELECT state,attempts,result->'local_render_ready'='true'::jsonb FROM vr2_jobs WHERE id=$1")
            .bind(d.id).fetch_one(&db.pool).await.unwrap();
        assert_eq!(
            (status, attempts, ready),
            ("pending".into(), d.attempts - 1, true)
        );
        // P1 occupies the shared renderer; P2 cannot claim a renderer,
        // but its old native dubbing capacity is immediately available.
        assert!(scheduler.claim_scoped(Some(p2)).await.unwrap().is_none());
        let native = scheduler.claim_scoped(Some(p2b)).await.unwrap().unwrap();
        assert_eq!(native.stage, Stage::Dubbing);
        sqlx::query(
            "UPDATE vr2_jobs SET state='failed',lease_token=NULL,lease_until=NULL WHERE id=$1",
        )
        .bind(first.id)
        .execute(&db.pool)
        .await
        .unwrap();
        // Simulate a parallel workflow's still-pending P1. Audio has
        // completed, but its mux must wait without consuming attempts.
        let mut tx = db.pool.begin().await.unwrap();
        Scheduler::insert_job(&mut tx, p2.1, p2.0, 1, Stage::Render)
            .await.unwrap();
        tx.commit().await.unwrap();
        assert!(scheduler.claim_scoped(Some(p2)).await.unwrap().is_none());
        let waiting_attempts: i32 = sqlx::query_scalar("SELECT attempts FROM vr2_jobs WHERE id=$1")
            .bind(d.id).fetch_one(&db.pool).await.unwrap();
        assert_eq!(waiting_attempts, d.attempts - 1);
        sqlx::query("UPDATE vr2_jobs SET state='succeeded',result=$2 WHERE workflow_id=$1 AND stage='render'")
            .bind(p2.1).bind(json!({"storage_key":"fixture/p1.mp4","sha256":"fixture"}))
            .execute(&db.pool).await.unwrap();
        let encode = scheduler.claim_scoped(Some(p2)).await.unwrap().unwrap();
        assert_eq!(encode.id, d.id);
        assert_ne!(encode.lease_token, d.lease_token);
        assert_eq!(encode.attempts, d.attempts);
        assert!(scheduler.claim_scoped(Some(p1b)).await.unwrap().is_none());
        scheduler.suspend_claim(&encode).await.unwrap();
        let ready: bool = sqlx::query_scalar(
            "SELECT result->'local_render_ready'='true'::jsonb FROM vr2_jobs WHERE id=$1",
        )
        .bind(encode.id)
        .fetch_one(&db.pool)
        .await
        .unwrap();
        assert!(ready, "pause must preserve the native completion marker");
        let retry = scheduler.claim_scoped(Some(p2)).await.unwrap().unwrap();
        assert_eq!(retry.id, d.id);
        assert_eq!(retry.attempts, d.attempts);
        assert!(
            scheduler
                .complete(
                    &d,
                    StageOutcome::LocalRenderReady {
                        estimated_seconds: 1
                    }
                )
                .await
                .is_err()
        );
        // A continuation cannot enter a second handoff, even with its live lease.
        assert!(
            scheduler
                .complete(
                    &retry,
                    StageOutcome::LocalRenderReady {
                        estimated_seconds: 1
                    }
                )
                .await
                .is_err()
        );
        assert!(scheduler.heartbeat(&retry).await.unwrap());
        println!(
            "PASS durable P2 handoff, same job identity, no retry cost, separate native slot, shared P1/P2 renderer, pause/resume and stale lease"
        );
    }
    // A real PostgreSQL fixture exercises both completion orders, the
    // independent worker leases, asset proof, and the append ledger.
    // No Bilibili network operation is made by this test.
    #[tokio::test]
    async fn parallel_echo_posting_real_postgres() {
        let Ok(url) = std::env::var("VIDEOROLL_TEST_PARALLEL_ECHO_DB_URL") else {
            return;
        };
        let parsed = reqwest::Url::parse(&url).unwrap();
        assert_eq!(parsed.host_str(), Some("127.0.0.1"));
        assert_eq!(parsed.path(), "/videoroll_test");
        let echo = crate::media::dubbing::echo_selected();
        let engine = if echo { "index-echo" } else { "youdub" };
        let db = Database::connect(&url).await.unwrap();
        sqlx::raw_sql(include_str!(
            "../tests/bootstrap_legacy_for_integration.sql"
        ))
        .execute(&db.pool)
        .await
        .unwrap();
        db.migrate().await.unwrap();
        let scheduler = Scheduler::new(db.clone(), Duration::from_secs(300));
        let config = crate::Config::from_env().unwrap();
        let store = crate::storage::AssetRegistry::new(db.clone(), config.storage_root.clone());
        sqlx::query("INSERT INTO app_settings(key,value_json,version) VALUES($1,$2,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
            .bind(crate::youdub_control_v1::ECHO_GATE).bind(json!({"state":"running"})).execute(&db.pool).await.unwrap();
        for scenario in [
            "early",
            "late",
            "during_upload",
            "failed",
            "quality_blocked",
        ] {
            if !echo && scenario == "quality_blocked" {
                continue;
            }
            let task = Uuid::new_v4();
            let flow = Uuid::new_v4();
            let meta = json!({"title":"fixture","typeid":17,"tags":["fixture"],"copyright":1});
            let raw = format!("v2/raw/{task}/source.mp4");
            let srt = format!("v2/subtitles/{task}/source.srt");
            let final_key = format!("v2/final/{task}/p1.mp4");
            let output = format!("v2/dubbing/{task}/p2.mp4");
            sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES($1,'local','own','downloaded','rust',0,0)").bind(task).execute(&db.pool).await.unwrap();
            sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES($1,$2,1,'running','download',$3)").bind(flow).bind(task).bind(json!({"auto_publish":true,"auto_publish_platforms":["bilibili"],"auto_dub_p2":true,"publish":{"bilibili":meta}})).execute(&db.pool).await.unwrap();
            let mut tx = db.pool.begin().await.unwrap();
            Scheduler::insert_job(&mut tx, flow, task, 1, Stage::Download)
                .await
                .unwrap();
            tx.commit().await.unwrap();
            let download = scheduler
                .claim_scoped(Some((task, flow)))
                .await
                .unwrap()
                .unwrap();
            scheduler
                .complete(
                    &download,
                    StageOutcome::Completed {
                        result: json!({"storage_key":raw}),
                    },
                )
                .await
                .unwrap();
            let subtitle_or_dub = scheduler
                .claim_scoped(Some((task, flow)))
                .await
                .unwrap()
                .unwrap();
            let (dub, subtitle) = if echo {
                let b = scheduler
                    .claim_scoped(Some((task, flow)))
                    .await
                    .unwrap()
                    .unwrap();
                let (dub, sub) = if subtitle_or_dub.stage == Stage::Dubbing {
                    (subtitle_or_dub, b)
                } else {
                    (b, subtitle_or_dub)
                };
                (Some(dub), sub)
            } else {
                assert!(
                    scheduler
                        .claim_scoped(Some((task, flow)))
                        .await
                        .unwrap()
                        .is_none()
                );
                (None, subtitle_or_dub)
            };
            assert_eq!(subtitle.stage, Stage::Subtitle);
            for (kind, key) in [
                ("video_raw", &raw),
                ("subtitle_srt", &srt),
                ("video_final", &final_key),
                ("video_dubbed", &output),
            ] {
                let sha = "a".repeat(64);
                sqlx::query("INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES($1,$2,10,'live',now()+interval '2 days')").bind(key).bind(&sha).execute(&db.pool).await.unwrap();
                sqlx::query("INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES($1,$2,$3::asset_kind,$4,$5,10)").bind(Uuid::new_v4()).bind(task).bind(kind).bind(key).bind(sha).execute(&db.pool).await.unwrap();
            }
            let reference = store.resolve_existing(&srt).await.unwrap();
            tokio::fs::create_dir_all(reference.parent().unwrap())
                .await
                .unwrap();
            tokio::fs::write(
                &reference,
                "1\n00:00:00,000 --> 00:00:03,000\n我们正在观测地球的天气变化\n",
            )
            .await
            .unwrap();
            let quality = if scenario == "quality_blocked" {
                json!([])
            } else {
                json!([{"start":0.,"end":3.,"src":"We are observing weather changes on Earth","text":"我们正在观测地球的天气变化"}])
            };
            scheduler
                .complete(&subtitle, StageOutcome::Completed { result: json!({}) })
                .await
                .unwrap();
            let (dub, render) = if let Some(dub) = dub {
                (
                    dub,
                    scheduler
                        .claim_scoped(Some((task, flow)))
                        .await
                        .unwrap()
                        .unwrap(),
                )
            } else {
                let a = scheduler
                    .claim_scoped(Some((task, flow)))
                    .await
                    .unwrap()
                    .unwrap();
                let b = scheduler
                    .claim_scoped(Some((task, flow)))
                    .await
                    .unwrap()
                    .unwrap();
                if a.stage == Stage::Dubbing {
                    (a, b)
                } else {
                    (b, a)
                }
            };
            assert_eq!(dub.stage, Stage::Dubbing);
            assert_eq!(render.stage, Stage::Render);
            assert!(scheduler.heartbeat(&dub).await.unwrap());
            if scenario != "failed" {
                sqlx::query("UPDATE operation_inbox SET dubbing_source_video_key=$2,dubbing_source_srt_key=$5,dubbing_output_video_key=$3,dubbing_model_job_id=$4,dubbing_model_status='succeeded',dubbing_run_created_at=now() WHERE id=$1").bind(dub.id).bind(&raw).bind(&output).bind(Uuid::new_v4()).bind(if echo{""}else{&srt}).execute(&db.pool).await.unwrap();
            }
            if matches!(scenario, "early" | "quality_blocked") {
                scheduler.complete(&dub,StageOutcome::Completed{result:json!({"engine":engine,"video_key":output,"quality_segments":quality})}).await.unwrap();
                assert_eq!(
                    scheduler.workflow(flow).await.unwrap().current_stage,
                    "render"
                );
            } else if scenario == "failed" {
                sqlx::query("UPDATE vr2_jobs SET max_attempts=attempts WHERE id=$1")
                    .bind(dub.id)
                    .execute(&db.pool)
                    .await
                    .unwrap();
                scheduler.fail(&dub, "fixture failure").await.unwrap();
                assert_eq!(scheduler.workflow(flow).await.unwrap().state, "running");
            }
            scheduler
                .complete(&render, StageOutcome::Completed { result: json!({}) })
                .await
                .unwrap();
            let publish = scheduler
                .claim_scoped(Some((task, flow)))
                .await
                .unwrap()
                .unwrap();
            assert_eq!(publish.stage, Stage::Publish);
            let (_, parts) = crate::bilibili::archive_spec(&db, &publish, &config, &store)
                .await
                .unwrap();
            assert_eq!(parts.len(), if scenario == "early" { 2 } else { 1 });
            if scenario == "during_upload" {
                scheduler.complete(&dub,StageOutcome::Completed{result:json!({"engine":engine,"video_key":output,"quality_segments":quality})}).await.unwrap();
                assert_eq!(
                    scheduler.workflow(flow).await.unwrap().current_stage,
                    "publish"
                );
            }
            let aid = match scenario {
                "early" => 101,
                "late" => 102,
                "during_upload" => 103,
                "quality_blocked" => 105,
                _ => 104,
            };
            let bv = format!("BVmockTest{aid}");
            sqlx::query("INSERT INTO publish_jobs(id,task_id,platform,state,meta_json) VALUES($1,$2,'bilibili','submitting',$3)").bind(publish.id).bind(task).bind(&meta).execute(&db.pool).await.unwrap();
            sqlx::query(
                "UPDATE vr2_workflows SET configuration=configuration||$2::jsonb WHERE id=$1",
            )
            .bind(flow)
            .bind(json!({"bilibili_auto_job_id":publish.id}))
            .execute(&db.pool)
            .await
            .unwrap();
            scheduler.complete(&publish,StageOutcome::Completed{result:json!({"native_bilibili":true,"confirmed":true,"parts":parts.len(),"aid":aid,"bvid":bv,"submitted_meta":meta})}).await.unwrap();
            assert_eq!(
                sqlx::query_scalar::<_, String>("SELECT status::text FROM tasks WHERE id=$1")
                    .bind(task)
                    .fetch_one(&db.pool)
                    .await
                    .unwrap(),
                "published"
            );
            if scenario == "late" {
                assert_eq!(
                    scheduler.workflow(flow).await.unwrap().current_stage,
                    "dubbing"
                );
                assert!(scheduler.heartbeat(&dub).await.unwrap());
                scheduler.complete(&dub,StageOutcome::Completed{result:json!({"engine":engine,"video_key":output,"quality_segments":quality})}).await.unwrap();
            }
            crate::bili_p2::reconcile_automatic_append(&db, &store)
                .await
                .unwrap();
            crate::bili_p2::reconcile_automatic_append(&db, &store)
                .await
                .unwrap();
            let count:i64=sqlx::query_scalar("SELECT count(*) FROM vr2_bilibili_p2_appends WHERE publish_job_id=$1 AND state='queued'").bind(publish.id).fetch_one(&db.pool).await.unwrap();
            assert_eq!(
                count,
                if matches!(scenario, "late" | "during_upload") {
                    1
                } else {
                    0
                }
            );
            assert_eq!(
                sqlx::query_scalar::<_, i64>(
                    "SELECT count(*) FROM vr2_jobs WHERE task_id=$1 AND stage='publish'"
                )
                .bind(task)
                .fetch_one(&db.pool)
                .await
                .unwrap(),
                1
            );
            if scenario == "quality_blocked" {
                assert_eq!(
                    sqlx::query_scalar::<_, String>(
                        "SELECT result#>>'{quality_review,status}' FROM vr2_jobs WHERE id=$1"
                    )
                    .bind(dub.id)
                    .fetch_one(&db.pool)
                    .await
                    .unwrap(),
                    "needs_review"
                );
            }
            if matches!(scenario, "failed" | "quality_blocked") {
                let mut tx = db.pool.begin().await.unwrap();
                assert!(
                    crate::storage::publication_cleanup_blocked(&mut tx, task)
                        .await
                        .unwrap()
                );
                tx.rollback().await.unwrap();
            }
            println!("parallel P1/P2 scenario {scenario}: passed");
        }
    }
    #[tokio::test]
    async fn disabled_source_scan_creates_tasks_only_under_valid_lease() {
        let Ok(url) = std::env::var("VIDEOROLL_TEST_SCAN_INTAKE_DB_URL") else {
            return;
        };
        let parsed = reqwest::Url::parse(&url).unwrap();
        assert_eq!(parsed.host_str(), Some("127.0.0.1"));
        assert_eq!(parsed.path(), "/videoroll_test");
        let db = Database::connect(&url).await.unwrap();
        sqlx::raw_sql(include_str!(
            "../tests/bootstrap_legacy_for_integration.sql"
        ))
        .execute(&db.pool)
        .await
        .unwrap();
        db.migrate().await.unwrap();
        let scheduler = Scheduler::new(db.clone(), Duration::from_secs(300));
        let source = Uuid::new_v4();
        sqlx::query("INSERT INTO youtube_sources(id,source_type,source_id,enabled) VALUES($1,'channel','UC12345678901234567890',false)").bind(source).execute(&db.pool).await.unwrap();
        let (token, _) = crate::sources::claim_scan(&db, source).await.unwrap();
        let url = "https://www.youtube.com/watch?v=0123456789A";
        let (task, flow, duplicate, error) = scheduler
            .create_scanned_youtube_task(url, "authorized", true, None, None, source, &token)
            .await
            .unwrap();
        assert!(!duplicate && error.is_none() && flow.is_some());
        let (same, flow, duplicate, error) = scheduler
            .create_scanned_youtube_task(url, "authorized", true, None, None, source, &token)
            .await
            .unwrap();
        assert_eq!(same.id, task.id);
        assert!(duplicate && flow.is_none() && error.is_none());
        let second = "https://www.youtube.com/watch?v=0123456789B";
        assert!(matches!(
            scheduler
                .create_scanned_youtube_task(
                    second,
                    "authorized",
                    false,
                    None,
                    None,
                    source,
                    "wrong-token"
                )
                .await,
            Err(AppError::Conflict(_))
        ));
        sqlx::query(
            "UPDATE youtube_sources SET scan_lock_until=now()-interval '1 second' WHERE id=$1",
        )
        .bind(source)
        .execute(&db.pool)
        .await
        .unwrap();
        assert!(matches!(
            scheduler
                .create_scanned_youtube_task(
                    second,
                    "authorized",
                    false,
                    None,
                    None,
                    source,
                    &token
                )
                .await,
            Err(AppError::Conflict(_))
        ));
        let (new_token, _) = crate::sources::claim_scan(&db, source).await.unwrap();
        let (_, flow, duplicate, error) = scheduler
            .create_scanned_youtube_task(
                second,
                "authorized",
                false,
                None,
                None,
                source,
                &new_token,
            )
            .await
            .unwrap();
        assert!(!duplicate && flow.is_none() && error.is_none());
        let enabled: bool = sqlx::query_scalar("SELECT enabled FROM youtube_sources WHERE id=$1")
            .bind(source)
            .fetch_one(&db.pool)
            .await
            .unwrap();
        assert!(!enabled);
        let count: i64 =
            sqlx::query_scalar("SELECT count(*) FROM ingested_videos WHERE platform='youtube'")
                .fetch_one(&db.pool)
                .await
                .unwrap();
        assert_eq!(count, 2);
    }
    #[tokio::test]
    async fn exhausted_lease_and_asset_real_postgres() {
        let Ok(url) = std::env::var("VIDEOROLL_TEST_EXHAUSTED_LEASE_DB_URL") else {
            return;
        };
        let parsed = reqwest::Url::parse(&url).unwrap();
        assert_eq!(parsed.host_str(), Some("127.0.0.1"));
        assert_eq!(parsed.path(), "/videoroll_test");
        let db = Database::connect(&url).await.unwrap();
        sqlx::raw_sql(include_str!(
            "../tests/bootstrap_legacy_for_integration.sql"
        ))
        .execute(&db.pool)
        .await
        .unwrap();
        db.migrate().await.unwrap();
        let scheduler = Scheduler::new(db.clone(), Duration::from_secs(300));
        async fn seed(
            db: &Database,
            stage: Stage,
            flow_state: &str,
            attempts: i32,
            max: i32,
            expired: bool,
        ) -> WorkItem {
            let (task, flow, id, lease) = (
                Uuid::new_v4(),
                Uuid::new_v4(),
                Uuid::new_v4(),
                Uuid::new_v4(),
            );
            let operation_key = format!("exhausted-lease:{id}");
            sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES($1,'local','own','downloaded','rust',0,0)").bind(task).execute(&db.pool).await.unwrap();
            sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES($1,$2,1,$3,$4)").bind(flow).bind(task).bind(flow_state).bind(stage.as_str()).execute(&db.pool).await.unwrap();
            sqlx::query("INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,attempts,max_attempts,lease_token,lease_until,payload) VALUES($1,$2,$3,$4,1,$5,'running',$6,$7,$8,now()+($9*interval '1 second'),'{}')").bind(id).bind(flow).bind(task).bind(stage.as_str()).bind(&operation_key).bind(attempts).bind(max).bind(lease).bind(if expired{-60i64}else{300}).execute(&db.pool).await.unwrap();
            WorkItem {
                id,
                workflow_id: flow,
                task_id: task,
                stage,
                generation: 1,
                operation_key,
                lease_token: lease,
                attempts,
                max_attempts: max,
                payload: json!({}),
            }
        }
        async fn state(db: &Database, id: Uuid) -> String {
            sqlx::query_scalar("SELECT state FROM vr2_jobs WHERE id=$1")
                .bind(id)
                .fetch_one(&db.pool)
                .await
                .unwrap()
        }
        let expired = seed(&db, Stage::Subtitle, "running", 5, 5, true).await;
        let paused = seed(&db, Stage::Subtitle, "paused", 5, 5, true).await;
        let live = seed(&db, Stage::Render, "running", 5, 5, false).await;
        let retry = seed(&db, Stage::Download, "running", 4, 5, true).await;
        let publish = seed(&db, Stage::Publish, "running", 1, 1, true).await;
        let replacement = scheduler.claim().await.unwrap().unwrap();
        assert_eq!(replacement.id, retry.id);
        assert_eq!(replacement.attempts, 5);
        assert_ne!(replacement.lease_token, retry.lease_token);
        assert!(
            scheduler.claim().await.unwrap().is_none(),
            "exhausted stage must not be reclaimed"
        );
        assert!(scheduler.fail(&expired, "late failure").await.is_err());
        assert!(scheduler.fail(&paused, "paused failure").await.is_err());
        let a = scheduler.clone();
        let b = scheduler.clone();
        let (a, b) = tokio::join!(a.reconcile_exhausted_jobs(), b.reconcile_exhausted_jobs());
        assert_eq!(a.unwrap() + b.unwrap(), 1);
        assert_eq!(state(&db, expired.id).await, "failed");
        assert_eq!(state(&db, paused.id).await, "running");
        assert_eq!(state(&db, live.id).await, "running");
        assert_eq!(state(&db, publish.id).await, "running");
        assert_eq!(scheduler.reclaim_paused_media_leases().await.unwrap(), 1);
        assert_eq!(state(&db, paused.id).await, "pending");
        let paused_proof:(String,i32,bool)=sqlx::query_as("SELECT w.state,j.attempts,j.lease_token IS NULL AND j.lease_until IS NULL FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.id=$1").bind(paused.id).fetch_one(&db.pool).await.unwrap();
        assert_eq!(paused_proof,("paused".to_owned(),5,true));
        assert_eq!(scheduler.reclaim_paused_media_leases().await.unwrap(), 0);
        assert_eq!(state(&db, live.id).await, "running");
        assert_eq!(state(&db, publish.id).await, "running");
        let event_count:i64=sqlx::query_scalar("SELECT count(*) FROM workflow_events WHERE job_id=$1 AND details->>'reason'='lease_attempt_budget_exhausted'").bind(expired.id).fetch_one(&db.pool).await.unwrap();
        assert_eq!(event_count, 1);
        assert_eq!(scheduler.reconcile_exhausted_jobs().await.unwrap(), 0);
        assert!(
            scheduler
                .fail(&retry, "previous worker failed")
                .await
                .is_err()
        );
        let dir = tempfile::tempdir().unwrap();
        let store = crate::storage::AssetRegistry::new(db.clone(), dir.path().to_path_buf());
        let key = "fixture/output.mp4";
        let path = store.resolve_existing(key).await.unwrap();
        tokio::fs::create_dir_all(path.parent().unwrap())
            .await
            .unwrap();
        tokio::fs::write(&path, b"original bytes").await.unwrap();
        assert!(
            crate::media::ffmpeg::ensure_task_asset(
                &db,
                &store,
                expired.task_id,
                &expired,
                "video_final",
                key
            )
            .await
            .is_err()
        );
        assert!(
            crate::media::ffmpeg::ensure_task_asset(
                &db,
                &store,
                paused.task_id,
                &paused,
                "video_final",
                key
            )
            .await
            .is_err()
        );
        let asset = crate::media::ffmpeg::ensure_task_asset(
            &db,
            &store,
            live.task_id,
            &live,
            "video_final",
            key,
        )
        .await
        .unwrap();
        assert_eq!(
            crate::media::ffmpeg::ensure_task_asset(
                &db,
                &store,
                live.task_id,
                &live,
                "video_final",
                key
            )
            .await
            .unwrap(),
            asset
        );
        let wrong = WorkItem {
            lease_token: Uuid::new_v4(),
            ..live.clone()
        };
        assert!(
            crate::media::ffmpeg::ensure_task_asset(
                &db,
                &store,
                live.task_id,
                &wrong,
                "video_final",
                key
            )
            .await
            .is_err()
        );
        // Stale workers are rejected before the file rename, even when
        // the old canonical object already has live references.
        assert!(
            crate::media::ffmpeg::write_task_asset(
                &db,
                &store,
                &wrong,
                "video_final",
                key,
                b"stale overwrite"
            )
            .await
            .is_err()
        );
        assert_eq!(tokio::fs::read(&path).await.unwrap(), b"original bytes");
        assert!(
            crate::media::ffmpeg::write_task_asset(
                &db,
                &store,
                &live,
                "video_final",
                key,
                b"conflicting bytes"
            )
            .await
            .is_err()
        );
        assert_eq!(tokio::fs::read(&path).await.unwrap(), b"original bytes");
        assert_eq!(
            crate::media::ffmpeg::write_task_asset(
                &db,
                &store,
                &live,
                "video_final",
                key,
                b"original bytes"
            )
            .await
            .unwrap(),
            asset
        );
        let new_key = "fixture/new.mp4";
        assert!(
            crate::media::ffmpeg::write_task_asset(
                &db,
                &store,
                &wrong,
                "video_final",
                new_key,
                b"stale"
            )
            .await
            .is_err()
        );
        assert!(!store.resolve_existing(new_key).await.unwrap().exists());
        assert!(
            crate::media::ffmpeg::write_task_asset(
                &db,
                &store,
                &live,
                "video_final",
                new_key,
                b"valid"
            )
            .await
            .is_ok()
        );
        assert_eq!(
            tokio::fs::read(store.resolve_existing(new_key).await.unwrap())
                .await
                .unwrap(),
            b"valid"
        );
        tokio::fs::write(&path, b"different bytes").await.unwrap();
        assert!(
            crate::media::ffmpeg::ensure_task_asset(
                &db,
                &store,
                live.task_id,
                &live,
                "video_final",
                key
            )
            .await
            .is_err()
        );
        tokio::fs::write(&path, b"original bytes").await.unwrap();
        sqlx::query("UPDATE storage_objects SET state='deleting' WHERE storage_key=$1")
            .bind(key)
            .execute(&db.pool)
            .await
            .unwrap();
        assert!(
            crate::media::ffmpeg::ensure_task_asset(
                &db,
                &store,
                live.task_id,
                &live,
                "video_final",
                key
            )
            .await
            .is_err()
        );
        let count: i64 = sqlx::query_scalar("SELECT count(*) FROM assets WHERE storage_key=$1")
            .bind(key)
            .fetch_one(&db.pool)
            .await
            .unwrap();
        assert_eq!(count, 1);
        assert!(scheduler.heartbeat(&live).await.unwrap());
        println!(
            "PASS exhausted lease budget and concurrent reconciliation; paused and live retained; stale failure rejected; publish kept for separate quarantine; asset lease/hash/GC fencing"
        );
    }
    #[test]
    fn publish_stages_have_no_automatic_retry() {
        assert!(Stage::Publish.has_irreversible_external_effect());
        assert!(!Stage::Subtitle.has_irreversible_external_effect());
    }
}

#[cfg(test)]
mod stage_restart_tests {
    use super::*;
    #[test]
    fn reusing_a_stage_does_not_silently_change_settings() {
        let saved = json!({"subtitle":{"translate_enabled":false,"asr_language":"en"},
            "render":{"burn_in":true},"auto_publish":false});
        let exact = json!({"subtitle":{"translate_enabled":false},"render":{"burn_in":true},
            "auto_publish":false});
        assert!(requested_settings_match(&saved, exact.as_object().unwrap()));
        let changed = json!({"subtitle":{"translate_enabled":true}});
        assert!(!requested_settings_match(
            &saved,
            changed.as_object().unwrap()
        ));
        let newkey = json!({"subtitle":{"model_id":"missing"}});
        assert!(!requested_settings_match(
            &saved,
            newkey.as_object().unwrap()
        ));
    }
}
