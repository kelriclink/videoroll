//! Real PostgreSQL scheduler download-admission regression.
//! Enabled only inside the disposable videoroll_test created by smoke-isolated.sh.
use serde_json::{Value, json};
use std::time::Duration;
use uuid::Uuid;
use videoroll_v2::{Database, scheduler::Scheduler};

// These tests share the disposable database's admission settings.
static QUEUE_TEST_LOCK: tokio::sync::Mutex<()> = tokio::sync::Mutex::const_new(());

#[tokio::test(flavor = "multi_thread", worker_threads = 6)]
async fn simultaneous_worker_claims_respect_download_setting() {
    if std::env::var("VIDEOROLL_V2_TEST_QUEUE_CLAIM")
        .ok()
        .as_deref()
        != Some("1")
    {
        return;
    }
    let uri = std::env::var("DATABASE_URL").expect("test database URL");
    assert_eq!(
        uri.rsplit('/').next(),
        Some("videoroll_test"),
        "refuse scheduler mutation on any other database"
    );
    let db = Database::connect(&uri).await.unwrap();
    let _serial = QUEUE_TEST_LOCK.lock().await;
    let original: Option<Value> = sqlx::query_scalar(
        "SELECT value_json FROM app_settings WHERE key='workflow.youtube_download_concurrency'",
    )
    .fetch_optional(&db.pool)
    .await
    .unwrap();
    sqlx::query(
        "INSERT INTO app_settings(key,value_json,version) VALUES
       ('workflow.youtube_download_concurrency',$1,1)
       ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json",
    )
    .bind(json!({"max_concurrent":1}))
    .execute(&db.pool)
    .await
    .unwrap();
    let mut ids = Vec::<Uuid>::new();
    for idx in 0..4 {
        let task = Uuid::new_v4();
        let workflow = Uuid::new_v4();
        let job = Uuid::new_v4();
        sqlx::query(
            "INSERT INTO tasks(id,source_type,source_license,status,priority,retry_count)
             VALUES($1,'local','own','created',$2,0)",
        )
        .bind(task)
        .bind(idx)
        .execute(&db.pool)
        .await
        .unwrap();
        sqlx::query(
            "UPDATE tasks SET runtime_owner='rust',runtime_origin='local_upload' WHERE id=$1",
        )
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
        sqlx::query(
            "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
             VALUES($1,$2,1,'running','download')",
        )
        .bind(workflow)
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
        sqlx::query(
            "INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload)
             VALUES($1,$2,$3,'download',1,$4,'pending','{}'::jsonb)",
        )
        .bind(job)
        .bind(workflow)
        .bind(task)
        .bind(format!("queue-claim-cap-{task}"))
        .execute(&db.pool)
        .await
        .unwrap();
        ids.push(task);
    }
    let s = Scheduler::new(db.clone(), Duration::from_secs(300));
    let mut handles = Vec::new();
    for _ in 0..6 {
        let scheduler = s.clone();
        handles.push(tokio::spawn(
            async move { scheduler.claim().await.unwrap() },
        ));
    }
    let mut claimed = 0;
    for h in handles {
        if h.await.unwrap().is_some() {
            claimed += 1;
        }
    }
    assert_eq!(
        claimed, 1,
        "cap=1 must admit exactly one concurrent download"
    );
    let running: i64 = sqlx::query_scalar(
        "SELECT count(*)::BIGINT FROM vr2_jobs
        WHERE task_id=ANY($1) AND stage='download' AND state='running'
        AND lease_until>now()",
    )
    .bind(&ids)
    .fetch_one(&db.pool)
    .await
    .unwrap();
    assert_eq!(running, 1);
    sqlx::query(
        "UPDATE app_settings SET value_json=$1
        WHERE key='workflow.youtube_download_concurrency'",
    )
    .bind(json!({"max_concurrent":2}))
    .execute(&db.pool)
    .await
    .unwrap();
    let mut handles = Vec::new();
    for _ in 0..5 {
        let scheduler = s.clone();
        handles.push(tokio::spawn(
            async move { scheduler.claim().await.unwrap() },
        ));
    }
    let mut second = 0;
    for h in handles {
        if h.await.unwrap().is_some() {
            second += 1;
        }
    }
    assert_eq!(second, 1, "cap increase should admit one more download");
    let running: i64 = sqlx::query_scalar(
        "SELECT count(*)::BIGINT FROM vr2_jobs
        WHERE task_id=ANY($1) AND stage='download' AND state='running'
          AND lease_until>now()",
    )
    .bind(&ids)
    .fetch_one(&db.pool)
    .await
    .unwrap();
    assert_eq!(running, 2);
    // Keep test fixtures and config out of subsequent smoke stages.
    sqlx::query("DELETE FROM workflow_events WHERE workflow_id IN (SELECT id FROM vr2_workflows WHERE task_id=ANY($1))").bind(&ids).execute(&db.pool).await.unwrap();
    sqlx::query("DELETE FROM vr2_jobs WHERE task_id=ANY($1)")
        .bind(&ids)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM vr2_workflows WHERE task_id=ANY($1)")
        .bind(&ids)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("UPDATE tasks SET runtime_owner='python',runtime_origin=NULL WHERE id=ANY($1)")
        .bind(&ids)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM tasks WHERE id=ANY($1)")
        .bind(&ids)
        .execute(&db.pool)
        .await
        .unwrap();
    if let Some(value) = original {
        sqlx::query(
            "UPDATE app_settings SET value_json=$1
           WHERE key='workflow.youtube_download_concurrency'",
        )
        .bind(value)
        .execute(&db.pool)
        .await
        .unwrap();
    } else {
        sqlx::query("DELETE FROM app_settings WHERE key='workflow.youtube_download_concurrency'")
            .execute(&db.pool)
            .await
            .unwrap();
    }
    println!("PASS: simultaneous PostgreSQL leases enforce shared download cap 1→2");
}

#[tokio::test]
async fn repeated_failures_trip_durable_global_pause_and_reset_on_resume() {
    if std::env::var("VIDEOROLL_V2_TEST_QUEUE_CLAIM")
        .ok()
        .as_deref()
        != Some("1")
    {
        return;
    }
    let uri = std::env::var("DATABASE_URL").expect("test database URL");
    assert_eq!(
        uri.rsplit('/').next(),
        Some("videoroll_test"),
        "refuse mutations on production"
    );
    let db = Database::connect(&uri).await.unwrap();
    let _serial = QUEUE_TEST_LOCK.lock().await;
    db.migrate().await.unwrap();
    let scheduler = Scheduler::new(db.clone(), Duration::from_secs(180));
    scheduler.set_queue_paused(false).await.unwrap();
    let mut ids = Vec::new();
    for _ in 0..4 {
        let task = Uuid::new_v4();
        let flow = Uuid::new_v4();
        let job = Uuid::new_v4();
        sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,priority,retry_count) VALUES($1,'local','own','created',100,0)")
            .bind(task).execute(&db.pool).await.unwrap();
        sqlx::query(
            "UPDATE tasks SET runtime_owner='rust',runtime_origin='local_upload' WHERE id=$1",
        )
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
        sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES($1,$2,1,'running','download')")
            .bind(flow).bind(task).execute(&db.pool).await.unwrap();
        sqlx::query("INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload,max_attempts) VALUES($1,$2,$3,'download',1,$4,'pending','{}'::jsonb,3)")
            .bind(job).bind(flow).bind(task).bind(format!("error-pause-test-{task}")).execute(&db.pool).await.unwrap();
        ids.push((task, flow, job));
    }
    let message = format!("fixture repeated network outage {}", Uuid::new_v4());
    for (idx, (task, flow, job)) in ids.iter().take(3).enumerate() {
        let work = scheduler
            .claim_scoped(Some((*task, *flow)))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(work.id, *job);
        scheduler.fail(&work, &message).await.unwrap();
        assert_eq!(Scheduler::queue_paused(&db).await.unwrap(), idx == 2);
        assert!(
            scheduler.fail(&work, &message).await.is_err(),
            "stale lease must not count"
        );
    }
    let fresh = Scheduler::new(db.clone(), Duration::from_secs(180));
    let info = Scheduler::queue_pause_info(&db).await.unwrap();
    assert_eq!(info["source"], "repeated_error");
    assert_eq!(info["count"], 3);
    assert!(info.get("samples").is_none());
    assert!(
        fresh
            .claim_scoped(Some((ids[3].0, ids[3].1)))
            .await
            .unwrap()
            .is_none()
    );
    let attempts: i32 = sqlx::query_scalar("SELECT attempts FROM vr2_jobs WHERE id=$1")
        .bind(ids[2].2)
        .fetch_one(&db.pool)
        .await
        .unwrap();
    assert_eq!(
        attempts, 0,
        "triggering media job must preserve retry budget"
    );
    fresh.set_queue_paused(false).await.unwrap();
    let work = fresh
        .claim_scoped(Some((ids[3].0, ids[3].1)))
        .await
        .unwrap()
        .unwrap();
    fresh.fail(&work, &message).await.unwrap();
    assert!(
        !Scheduler::queue_paused(&db).await.unwrap(),
        "old samples must not trip after resume"
    );
    for (task, flow, _) in ids {
        sqlx::query("DELETE FROM workflow_events WHERE workflow_id=$1")
            .bind(flow)
            .execute(&db.pool)
            .await
            .unwrap();
        sqlx::query("DELETE FROM vr2_jobs WHERE task_id=$1")
            .bind(task)
            .execute(&db.pool)
            .await
            .unwrap();
        sqlx::query("DELETE FROM vr2_workflows WHERE task_id=$1")
            .bind(task)
            .execute(&db.pool)
            .await
            .unwrap();
        sqlx::query("UPDATE tasks SET runtime_owner='python',runtime_origin=NULL WHERE id=$1")
            .bind(task)
            .execute(&db.pool)
            .await
            .unwrap();
        sqlx::query("DELETE FROM tasks WHERE id=$1")
            .bind(task)
            .execute(&db.pool)
            .await
            .unwrap();
    }
    sqlx::query("DELETE FROM app_settings WHERE key='workflow.global_pause'")
        .execute(&db.pool)
        .await
        .unwrap();
}

#[tokio::test]
async fn global_pause_preserves_job_and_attempt_budget() {
    if std::env::var("VIDEOROLL_V2_TEST_QUEUE_CLAIM")
        .ok()
        .as_deref()
        != Some("1")
    {
        return;
    }
    let uri = std::env::var("DATABASE_URL").expect("test database URL");
    assert_eq!(
        uri.rsplit('/').next(),
        Some("videoroll_test"),
        "refuse mutations on production"
    );
    let db = Database::connect(&uri).await.unwrap();
    let _serial = QUEUE_TEST_LOCK.lock().await;
    let scheduler = Scheduler::new(db.clone(), Duration::from_secs(180));
    // The database is disposable. Establish deterministic admission capacity.
    sqlx::query("INSERT INTO app_settings(key,value_json,version) VALUES('workflow.youtube_download_concurrency',$1,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
        .bind(json!({"max_concurrent":2})).execute(&db.pool).await.unwrap();
    let task = Uuid::new_v4();
    let flow = Uuid::new_v4();
    let id = Uuid::new_v4();
    sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,priority,retry_count) VALUES($1,'local','own','created',100,0)")
        .bind(task).execute(&db.pool).await.unwrap();
    sqlx::query("UPDATE tasks SET runtime_owner='rust',runtime_origin='local_upload' WHERE id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES($1,$2,1,'running','download')")
        .bind(flow).bind(task).execute(&db.pool).await.unwrap();
    sqlx::query("INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload) VALUES($1,$2,$3,'download',1,$4,'pending','{}'::jsonb)")
        .bind(id).bind(flow).bind(task).bind(format!("global-pause-test-{task}")).execute(&db.pool).await.unwrap();

    scheduler.set_queue_paused(true).await.unwrap();
    assert!(Scheduler::queue_paused(&db).await.unwrap());
    assert!(
        scheduler
            .claim_scoped(Some((task, flow)))
            .await
            .unwrap()
            .is_none()
    );
    // A fresh scheduler instance must see the same persistent state.
    let scheduler = Scheduler::new(db.clone(), Duration::from_secs(180));
    assert!(
        scheduler
            .claim_scoped(Some((task, flow)))
            .await
            .unwrap()
            .is_none()
    );
    scheduler.set_queue_paused(false).await.unwrap();
    let first = scheduler
        .claim_scoped(Some((task, flow)))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(first.id, id);
    scheduler.set_queue_paused(true).await.unwrap();
    scheduler.suspend_claim(&first).await.unwrap();
    assert!(
        scheduler
            .claim_scoped(Some((task, flow)))
            .await
            .unwrap()
            .is_none()
    );
    assert!(
        scheduler.suspend_claim(&first).await.is_err(),
        "old lease must not suspend twice"
    );
    scheduler.set_queue_paused(false).await.unwrap();
    let second = scheduler
        .claim_scoped(Some((task, flow)))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(second.id, first.id);
    assert_eq!(second.workflow_id, first.workflow_id);
    assert_eq!(second.generation, first.generation);
    assert_eq!(second.attempts, first.attempts);
    assert_ne!(second.lease_token, first.lease_token);
    assert!(
        scheduler.suspend_claim(&first).await.is_err(),
        "stale lease must not alter resumed job"
    );
    scheduler
        .defer_claim(&second, Some("GPU not ready"))
        .await
        .unwrap();
    assert!(!Scheduler::queue_paused(&db).await.unwrap());
    let pause_info = Scheduler::queue_pause_info(&db).await.unwrap();
    assert_eq!(pause_info["paused"], false);
    let samples:i64=sqlx::query_scalar("SELECT COALESCE((SELECT jsonb_array_length(value_json->'samples') FROM app_settings WHERE key='workflow.global_pause'),0)::bigint").fetch_one(&db.pool).await.unwrap();
    assert_eq!(
        samples, 0,
        "GPU wait must not contribute to the auto-pause threshold"
    );
    assert!(
        scheduler
            .claim_scoped(Some((task, flow)))
            .await
            .unwrap()
            .is_none(),
        "infrastructure retry must back off"
    );
    let (attempts, delay): (i32, bool) =
        sqlx::query_as("SELECT attempts,available_at>now() FROM vr2_jobs WHERE id=$1")
            .bind(id)
            .fetch_one(&db.pool)
            .await
            .unwrap();
    assert_eq!(attempts, 0);
    assert!(delay);
    sqlx::query("UPDATE vr2_jobs SET available_at=now() WHERE id=$1")
        .bind(id)
        .execute(&db.pool)
        .await
        .unwrap();
    let third = scheduler
        .claim_scoped(Some((task, flow)))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(third.attempts, first.attempts);
    sqlx::query("UPDATE workflow_events SET details=jsonb_set(details,'{boot_id}',to_jsonb('old-test-boot'::text)) WHERE job_id=$1 AND kind='job.claimed' AND details->>'lease_token'=$2").bind(id).bind(third.lease_token.to_string()).execute(&db.pool).await.unwrap();
    assert_eq!(scheduler.recover_after_reboot().await.unwrap(), 1);
    let fourth = scheduler
        .claim_scoped(Some((task, flow)))
        .await
        .unwrap()
        .unwrap();
    assert_eq!(fourth.attempts, first.attempts);
    assert_ne!(fourth.lease_token, third.lease_token);
    assert_eq!(scheduler.recover_after_reboot().await.unwrap(), 0);
    sqlx::query("DELETE FROM workflow_events WHERE workflow_id=$1")
        .bind(flow)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM vr2_jobs WHERE task_id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM vr2_workflows WHERE task_id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("UPDATE tasks SET runtime_owner='python',runtime_origin=NULL WHERE id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM tasks WHERE id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM app_settings WHERE key IN ('workflow.global_pause','workflow.youtube_download_concurrency')").execute(&db.pool).await.unwrap();
    println!("PASS: durable global pause, fenced resume, unchanged job/generation/attempts");
}

#[tokio::test]
async fn dubbing_pipeline_cap() {
    if std::env::var("VIDEOROLL_V2_TEST_QUEUE_CLAIM")
        .ok()
        .as_deref()
        != Some("1")
    {
        return;
    }
    let uri = std::env::var("DATABASE_URL").expect("test database URL");
    assert_eq!(uri.rsplit('/').next(), Some("videoroll_test"));
    let _serial = QUEUE_TEST_LOCK.lock().await;
    let db = Database::connect(&uri).await.unwrap();
    let s = Scheduler::new(db.clone(), Duration::from_secs(180));
    let expected = std::env::var("VIDEOROLL_V2_DUBBING_SLOTS")
        .ok()
        .and_then(|v| v.parse::<usize>().ok())
        .unwrap_or(1)
        .clamp(1, 2);
    let mut ids = Vec::new();
    for i in 0..3 {
        let task = Uuid::new_v4();
        let flow = Uuid::new_v4();
        sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,priority,retry_count) VALUES($1,'local','own','created',100,0)")
            .bind(task).execute(&db.pool).await.unwrap();
        sqlx::query(
            "UPDATE tasks SET runtime_owner='rust',runtime_origin='local_upload' WHERE id=$1",
        )
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
        sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES($1,$2,1,'running','dubbing',$3)")
            .bind(flow).bind(task).bind(json!({"auto_dub_p2":true})).execute(&db.pool).await.unwrap();
        sqlx::query("INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload) VALUES($1,$2,$3,'dubbing',1,$4,'pending','{}'::jsonb)")
            .bind(Uuid::new_v4()).bind(flow).bind(task).bind(format!("dub-cap-{i}-{task}")).execute(&db.pool).await.unwrap();
        ids.push(task);
    }
    let mut handles = Vec::new();
    for _ in 0..6 {
        let s = s.clone();
        handles.push(tokio::spawn(async move { s.claim().await.unwrap() }));
    }
    let mut claimed = 0;
    for h in handles {
        if h.await.unwrap().is_some() {
            claimed += 1;
        }
    }
    assert_eq!(claimed, expected, "dubbing pipeline cap");
    sqlx::query("DELETE FROM workflow_events WHERE workflow_id IN (SELECT id FROM vr2_workflows WHERE task_id=ANY($1))").bind(&ids).execute(&db.pool).await.unwrap();
    sqlx::query("DELETE FROM vr2_jobs WHERE task_id=ANY($1)")
        .bind(&ids)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM vr2_workflows WHERE task_id=ANY($1)")
        .bind(&ids)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("UPDATE tasks SET runtime_owner='python',runtime_origin=NULL WHERE id=ANY($1)")
        .bind(&ids)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM tasks WHERE id=ANY($1)")
        .bind(&ids)
        .execute(&db.pool)
        .await
        .unwrap();
    println!("PASS: concurrent dubbing admissions capped at {expected}");
}

#[tokio::test]
async fn recover_exact_failed_subtitle_keeps_generation() {
    if std::env::var("VIDEOROLL_V2_TEST_QUEUE_CLAIM")
        .ok()
        .as_deref()
        != Some("1")
    {
        return;
    }
    let uri = std::env::var("DATABASE_URL").expect("test database URL");
    assert_eq!(uri.rsplit('/').next(), Some("videoroll_test"));
    let _serial = QUEUE_TEST_LOCK.lock().await;
    let db = Database::connect(&uri).await.unwrap();
    let scheduler = Scheduler::new(db.clone(), Duration::from_secs(180));
    let task = Uuid::new_v4();
    let flow = Uuid::new_v4();
    let id = Uuid::new_v4();
    let temp = tempfile::tempdir().unwrap();
    let key = format!("v2/raw/{task}/source.mp4");
    let path = temp.path().join(&key);
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    std::fs::write(&path, b"fixture media").unwrap();
    let registry = videoroll_v2::storage::AssetRegistry::new(db.clone(), temp.path().to_path_buf());
    sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,priority,retry_count) VALUES($1,'local','own','failed',100,0)").bind(task).execute(&db.pool).await.unwrap();
    sqlx::query("UPDATE tasks SET runtime_owner='rust',runtime_origin='local_upload' WHERE id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES($1,$2,1,'failed','subtitle')").bind(flow).bind(task).execute(&db.pool).await.unwrap();
    sqlx::query("INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload,attempts,max_attempts,last_error,finished_at) VALUES($1,$2,$3,'subtitle',1,$4,'failed','{}',5,5,'stage is not available: translation is not a JSON object',now())").bind(id).bind(flow).bind(task).bind(format!("recover:{task}")).execute(&db.pool).await.unwrap();
    sqlx::query("INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES($1,$2,'video_raw',$3,$4,13)").bind(Uuid::new_v4()).bind(task).bind(&key).bind("0".repeat(64)).execute(&db.pool).await.unwrap();
    scheduler.recover_failed_media(id, &registry).await.unwrap();
    let (state, generation, attempts): (String, i32, i32) =
        sqlx::query_as("SELECT state,generation,attempts FROM vr2_jobs WHERE id=$1")
            .bind(id)
            .fetch_one(&db.pool)
            .await
            .unwrap();
    assert_eq!((state, generation, attempts), ("pending".to_owned(), 1, 0));
    assert!(scheduler.recover_failed_media(id, &registry).await.is_err());
    sqlx::query("DELETE FROM workflow_events WHERE workflow_id=$1")
        .bind(flow)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM vr2_jobs WHERE task_id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM vr2_workflows WHERE task_id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM assets WHERE task_id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("UPDATE tasks SET runtime_owner='python',runtime_origin=NULL WHERE id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    sqlx::query("DELETE FROM tasks WHERE id=$1")
        .bind(task)
        .execute(&db.pool)
        .await
        .unwrap();
    println!("PASS: exact failed subtitle resumed with same job and generation");
}
