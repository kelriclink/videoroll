use super::*;
use crate::{domain::Stage, scheduler::Scheduler};
use axum::{Json, Router, extract::State, routing::post};
use std::sync::{Arc, atomic::{AtomicUsize, Ordering}};

#[derive(Default)]
struct Observed {
    summaries: AtomicUsize,
    translations: AtomicUsize,
    active: AtomicUsize,
    peak: AtomicUsize,
    shared_summary: AtomicUsize,
}

async fn fixture(State(observed): State<Arc<Observed>>, Json(body): Json<Value>) -> Json<Value> {
    let user=body["messages"].as_array().unwrap().last().unwrap()["content"].as_str().unwrap();
    let input:Value=serde_json::from_str(user).unwrap();
    let output=if body["model"]=="summary-fixture" {
        assert!(input["transcript"].as_str().unwrap().contains("Alice describes object 12"));
        observed.summaries.fetch_add(1,Ordering::SeqCst);
        json!({"summary":"全局摘要测试：爱丽丝描述十二个对象。","context_update":{"characters":[{"name":"Alice","target_name":"爱丽丝"}]}})
    } else {
        assert_eq!(body["model"],"translate-fixture");
        observed.translations.fetch_add(1,Ordering::SeqCst);
        let active=observed.active.fetch_add(1,Ordering::SeqCst)+1;
        observed.peak.fetch_max(active,Ordering::SeqCst);
        if body["messages"].to_string().contains("全局摘要测试") {
            observed.shared_summary.fetch_add(1,Ordering::SeqCst);
        }
        tokio::time::sleep(Duration::from_millis(150)).await;
        observed.active.fetch_sub(1,Ordering::SeqCst);
        let rows=input.as_array().unwrap().iter().map(|row|{
            let number=row["source"].as_str().unwrap().split_whitespace().last().unwrap().trim_end_matches('.');
            json!({"i":row["i"],"text":format!("爱丽丝描述对象{number}。")})
        }).collect::<Vec<_>>();
        json!({"items":rows})
    };
    Json(json!({"choices":[{"message":{"content":output.to_string()}}]}))
}

/// Full native subtitle flow with an isolated PostgreSQL and a local HTTP
/// model fixture. No external AI requests, uploads or production writes.
#[tokio::test]
async fn full_video_summary_parallel_batches_real_postgres() {
    let Ok(url)=std::env::var("VIDEOROLL_TEST_PARALLEL_TRANSLATION_DB_URL") else {return;};
    let parsed=Url::parse(&url).unwrap();
    assert_eq!(parsed.host_str(),Some("127.0.0.1"));
    assert_eq!(parsed.path(),"/videoroll_test");
    let db=Database::connect(&url).await.unwrap();
    sqlx::raw_sql(include_str!("../../tests/bootstrap_legacy_for_integration.sql")).execute(&db.pool).await.unwrap();
    db.migrate().await.unwrap();
    let observed=Arc::new(Observed::default());
    let app=Router::new().route("/v1/chat/completions",post(fixture)).with_state(observed.clone());
    let listener=tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr=listener.local_addr().unwrap();
    let server=tokio::spawn(async move {axum::serve(listener,app).await.unwrap()});
    let settings=[
        ("subtitle.model_providers",json!({"providers":[{"id":"fixture","name":"fixture","base_url":format!("http://{addr}/v1"),"api_type":"openai","models":[
            {"id":"translate-fixture","context_window":65536,"max_output_tokens":4096},
            {"id":"summary-fixture","context_window":65536,"max_output_tokens":4096}]}]})),
        ("subtitle.translate",json!({"default_parallelism":3,"default_batch_size":3,"default_enable_summary":true,"summary_model_provider_id":"fixture","summary_model_id":"summary-fixture","rag_enabled":false})),
        ("subtitle.rag",json!({"enabled":false})),
    ];
    for (key,value) in settings {
        sqlx::query("INSERT INTO app_settings(key,value_json,version) VALUES($1,$2,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json").bind(key).bind(value).execute(&db.pool).await.unwrap();
    }
    let tmp=tempfile::tempdir().unwrap();
    let mut config=Config::from_env().unwrap();
    config.storage_root=tmp.path().join("storage");
    fs::create_dir_all(&config.storage_root).await.unwrap();
    let store=AssetRegistry::new(db.clone(),config.storage_root.clone());
    let scheduler=Scheduler::new(db.clone(),Duration::from_secs(300));
    let (task,flow,id)=(Uuid::new_v4(),Uuid::new_v4(),Uuid::new_v4());
    sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES($1,'local','own','downloaded','rust',0,0)").bind(task).execute(&db.pool).await.unwrap();
    sqlx::query("INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,current_stage,request_json) VALUES($1,$2,1,'rust-v2','videoroll.rust.pipeline','running','subtitle',$3)").bind(flow).bind(task).bind(json!({"subtitle":{"translate_enabled":true,"target_lang":"zh","translate_provider":"openai","translate_model_provider_id":"fixture","translate_model_id":"translate-fixture","translate_batch_size":3,"translate_parallelism":3,"translate_enable_summary":true,"formats":["srt"]},"render":{"burn_in":false,"soft_sub":true},"auto_publish":false,"auto_dub_p2":false})).execute(&db.pool).await.unwrap();
    sqlx::query("INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status,request_json) VALUES($1,$2,'rust-v2',$3,$4,'subtitle',1,'pending','{}')").bind(id).bind(format!("parallel:{id}")).bind(task).bind(flow).execute(&db.pool).await.unwrap();
    let key=format!("v2/raw/{task}/source.mp4");
    let path=store.resolve_existing(&key).await.unwrap();
    fs::create_dir_all(path.parent().unwrap()).await.unwrap();
    assert!(tokio::process::Command::new("ffmpeg").args(["-v","error","-f","lavfi","-i","color=c=blue:s=160x120:r=10:d=26","-c:v","mpeg4","-y"]).arg(&path).status().await.unwrap().success());
    let (sha,size)=store.sha256(&key).await.unwrap();
    sqlx::query("INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES($1,$2,'video_raw',$3,$4,$5)").bind(Uuid::new_v4()).bind(task).bind(&key).bind(sha).bind(size).execute(&db.pool).await.unwrap();
    let job=scheduler.claim().await.unwrap().unwrap();
    assert_eq!(job.stage,Stage::Subtitle);
    assert_eq!(job.id,id);
    let cues=(0..12).map(|i|SubtitleCue{start_ms:i*2000,end_ms:i*2000+1500,text:format!("Alice describes object {}.",i+1),secondary_text:None,confidence:None}).collect::<Vec<_>>();
    let captions=crate::media::youtube_subtitles::Captions{selection:crate::media::youtube_subtitles::Selection{language:"en".into(),source:"fixture".into(),reason:"auto_source".into()},cues};
    let result=process(&config,&db,&store,&job,Some(captions)).await.unwrap();
    let snapshot:Value=serde_json::from_slice(&fs::read(store.resolve_existing(result["segments_key"].as_str().unwrap()).await.unwrap()).await.unwrap()).unwrap();
    let translated=snapshot["translated"].as_array().unwrap();
    assert_eq!(translated.len(),12);
    for (i,cue) in translated.iter().enumerate(){assert_eq!(cue["text"],format!("爱丽丝描述对象{}。",i+1));}
    assert_eq!(observed.summaries.load(Ordering::SeqCst),1);
    assert_eq!(observed.peak.load(Ordering::SeqCst),3);
    assert_eq!(observed.shared_summary.load(Ordering::SeqCst),observed.translations.load(Ordering::SeqCst));
    assert!(observed.translations.load(Ordering::SeqCst)>=4);
    server.abort();
    println!("PASS one whole-video summary, peak 3 concurrent HTTP translation requests, common summary, ordered 12 translated cues");
}
