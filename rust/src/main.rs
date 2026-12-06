use clap::{Parser, Subcommand};
use std::sync::Arc;
use tracing_subscriber::EnvFilter;
use videoroll_v2::{
    Config, Database,
    api::{self, AppState},
    executor::Executor,
    scheduler::Scheduler,
    storage::AssetRegistry,
};
#[derive(Parser)]
#[command(
    name = "videoroll-v2",
    version,
    about = "VideoRoll v2 Rust control plane (isolated migration)"
)]
struct Cli {
    #[command(subcommand)]
    command: Command,
}
#[derive(Subcommand)]
enum Command {
    /// Upgrade only v2 tables. Never modifies existing v1 table definitions.
    Migrate,
    /// Bind an independent API, without starting any media/publishing jobs.
    Api,
    /// Run an original internal service with native routes and HMAC authentication.
    Service {
        service: videoroll_v2::legacy_service_v1::LegacyService,
    },
    /// Start durable workflow workers. Requires a separate testing database.
    Worker,
    /// Internal child-owned local ASR broker (no database or HTTP).
    AsrBroker { #[arg(long)] root: std::path::PathBuf },
    /// Recover a specifically identified failed media operation, retaining checkpoints.
    RecoverFailedMedia {
        #[arg(long)]
        job:uuid::Uuid,
    },
    /// Process only one explicitly identified media-only workflow without global maintenance.
    TrialWorker {
        #[arg(long)]
        task: uuid::Uuid,
        #[arg(long)]
        workflow: uuid::Uuid,
    },
    /// Execute one authorized automatic workflow with the normal production stage handlers.
    AutoWorker {
        #[arg(long)]
        task: uuid::Uuid,
        #[arg(long)]
        workflow: uuid::Uuid,
    },
    /// Process at most one native Bilibili subtitle draft (outbox remains
    /// independent of the irreversible archive submission).
    SubtitlesTick,
    /// Inspect live Bilibili activity catalogue and creator mission mapping;
    /// read-only, never uploads, joins an event or submits a video.
    BilibiliActivityAudit {
        #[arg(long,default_value_t=8)]
        limit:usize,
    },
    /// Process at most one independently scheduled published-P1/P2 append.
    P2Tick,
    /// Explicitly resume one unknown P2 using its original upload receipt.
    P2ResumeUploaded {
        #[arg(long)]
        publish_job_id: uuid::Uuid,
        #[arg(long)]
        p1_cid:i64,
        #[arg(long)]
        p2_cid:i64,
    },
    /// Process one durable SAU social publication intent and reconcile receipts.
    SocialTick,
    /// Settle due native publish batch events, without running any external publisher.
    PublishBatchTick,
    /// Recover stale standalone Rust-owned publishing tasks; never submit.
    PublishTimeoutTick,
    /// Unified broker-free control-plane dispatch.
    OutboxTick,
    /// Read-only standalone schema, ownership and outbox admission check.
    StandalonePreflight {
        /// Steady-state boot: native unknown outcomes remain quarantined,
        /// not a reason to take the entire control plane offline.
        #[arg(long)]
        startup: bool,
    },

    /// Read-only paginated historical task ownership inventory.
    TaskOwnershipAudit {
        #[arg(long)]
        after: Option<uuid::Uuid>,
        #[arg(long, default_value_t = 100)]
        limit: i64,
    },
    /// Plan a bounded page of historical tasks; explicitly apply only safe terminal ownership.
    TaskOwnershipBulk {
        #[arg(long)]
        after: Option<uuid::Uuid>,
        #[arg(long, default_value_t = 200)]
        limit: i64,
        #[arg(long)]
        apply: bool,
        #[arg(long, requires = "apply")]
        quiesced: bool,
        /// Exact token returned by the reviewed read-only page.
        #[arg(long, requires = "apply")]
        plan_token: Option<String>,
    },
    /// Adopt one original task; optionally recover from verified media.
    TaskOwnershipAdopt {
        #[arg(long)]
        task: uuid::Uuid,
        #[arg(long)]
        quiesced: bool,
        #[arg(long)]
        resume: bool,
        /// Exact IDs of externally verified stopped Hatchet runs.
        #[arg(long)]
        stopped_run: Vec<uuid::Uuid>,
    },

    /// Read-only delivery ledger and cutover blocker inventory.
    OutboxAudit {
        /// Exit nonzero if any unresolved delivery rows remain.
        #[arg(long)]
        require_ready: bool,
    },
    /// Adopt only provably untouched compatible historical events.
    OutboxAdopt {
        /// Confirm all old and new producers/consumers have been stopped.
        #[arg(long)]
        quiesced: bool,
        /// Confirm the native SAU executor is configured for this database.
        #[arg(long)]
        sau_ready: bool,
    },
    /// Reconcile committed remote-render receipts without contacting a worker.
    RenderTick,
    /// Recover one explicitly queued historical P2 video render, without publishing.
    HistoricalP2RenderTick,
    /// Run one due-check for the original YouTube Home recommendation scanner.
    /// Exits without side effects unless home_scan_enabled is true and due.
    HomeTick,
    /// Run one original due-source scan cycle; never starts media workers.
    SourceTick,
    /// Run one bounded legacy storage retention page, with both opt-in flags.
    LegacyStorageTick,
    /// Read-only registered media integrity page and optional shallow directory scan.
    StorageIntegrityAudit {
        #[arg(long)]
        after: Option<String>,
        #[arg(long, default_value_t=100)]
        limit: i64,
        #[arg(long, default_value_t=256)]
        max_hash_mib: u64,
        #[arg(long)]
        directory: Option<String>,
    },
    /// Audit old Python sibling partials; delete exact selected names only offline.
    LegacyPartials {
        #[arg(long)]
        older_than_seconds: Option<u64>,
        #[arg(long, default_value_t=100)]
        limit: usize,
        #[arg(long, requires_all=["quiesced","exclusive_root"])]
        delete: Vec<String>,
        #[arg(long)]
        quiesced: bool,
        #[arg(long)]
        exclusive_root: bool,
    },
    /// Process expired v2 artifacts and explicitly enabled legacy pending deletes.
    Gc {
        #[arg(long, default_value_t = 50)]
        limit: i64,
    },
}
#[tokio::main]
async fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(EnvFilter::try_from_default_env().unwrap_or_else(|_| "info".into()))
        .init();
    let cli = Cli::parse();
    if let Command::AsrBroker { root } = &cli.command {
        videoroll_v2::asr_broker::serve(root.clone()).await?;
        return Ok(());
    }
    let config = Arc::new(Config::from_env()?);
    videoroll_v2::outbox_dispatcher::validate_config(&config)?;
    videoroll_v2::native_deployment::validate(&config)?;
    let db = Database::connect(&config.database_url).await?;
    match cli.command {
        Command::AsrBroker { .. } => unreachable!(),
        Command::Migrate => db.migrate().await?,
        Command::Api => {
            tokio::spawn(videoroll_v2::realtime::listen_commits(
                config.database_url.clone(),
            ));
            let scheduler = Scheduler::new(db.clone(), config.job_lease);
            let storage = AssetRegistry::new(db.clone(), config.storage_root.clone());
            let app = api::router(AppState {
                config: config.clone(),
                db,
                scheduler,
                storage,
            });
            let listener = tokio::net::TcpListener::bind(config.bind).await?;
            tracing::info!(address=%config.bind,"v2 API listening (worker side effects disabled)");
            axum::serve(
                listener,
                app.into_make_service_with_connect_info::<std::net::SocketAddr>(),
            )
            .await?;
        }
        Command::Service { service } => {
            if std::env::var_os("VIDEOROLL_V2_BIND").is_none() {
                anyhow::bail!("standalone service requires explicit VIDEOROLL_V2_BIND");
            }
            if !config.bind.ip().is_loopback()
                && std::env::var("VIDEOROLL_V2_SERVICE_ALLOW_CONTAINER_BIND")
                    .ok()
                    .as_deref()
                    != Some("true")
            {
                anyhow::bail!("standalone service requires loopback or explicit container bind");
            }
            let state = AppState {
                config: config.clone(),
                scheduler: Scheduler::new(db.clone(), config.job_lease),
                storage: AssetRegistry::new(db.clone(), config.storage_root.clone()),
                db,
            };
            let app = videoroll_v2::legacy_service_v1::router(service, state)?;
            let listener = tokio::net::TcpListener::bind(config.bind).await?;
            tracing::info!(address=%config.bind, ?service, "original internal service listening");
            axum::serve(
                listener,
                app.into_make_service_with_connect_info::<std::net::SocketAddr>(),
            )
            .await?;
        }
        Command::TrialWorker { task, workflow } => {
            anyhow::ensure!(!config.native_bilibili_allowed && !config.legacy_publish_allowed && !config.social_publish_allowed && !config.remote_renderer_enabled, "trial requires local rendering and all publication disabled");
            let scheduler = Scheduler::new(db.clone(), config.job_lease);
            let storage = AssetRegistry::new(db.clone(), config.storage_root.clone());
            Executor::new(config.clone(), db, scheduler, storage).trial_worker(task, workflow).await?;
        }
        Command::AutoWorker { task, workflow } => {
            anyhow::ensure!(config.native_bilibili_allowed && !config.legacy_publish_allowed && !config.social_publish_allowed && !config.remote_renderer_enabled, "scoped automatic worker requires native Bilibili and local rendering");
            let scheduler = Scheduler::new(db.clone(), config.job_lease);
            let storage = AssetRegistry::new(db.clone(), config.storage_root.clone());
            Executor::new(config.clone(), db, scheduler, storage).auto_worker(task, workflow).await?;
        }
        Command::RecoverFailedMedia {job}=>{
            let scheduler=Scheduler::new(db.clone(),config.job_lease);
            let storage=AssetRegistry::new(db.clone(),config.storage_root.clone());
            scheduler.recover_failed_media(job,&storage).await?;
            tracing::info!(%job,"checkpoint recovery admitted");
        }
        Command::Worker => {
            if let Err(error)=videoroll_v2::asr_broker::warm_start().await {
                tracing::warn!(%error, "ASR broker startup deferred");
            }
            let scheduler = Scheduler::new(db.clone(), config.job_lease);
            if !config.remote_renderer_enabled && config.worker_gateway.is_none(){
                match scheduler.recover_after_reboot().await{
                    Ok(count)=>tracing::info!(count,"local previous-boot recovery completed"),
                    Err(error)=>tracing::warn!(%error,"previous-boot recovery unavailable"),
                }
            }
            let storage = AssetRegistry::new(db.clone(), config.storage_root.clone());
            let maintenance_store = storage.clone();
            let trace_scheduler = scheduler.clone();
            tokio::spawn(async move {
                let mut tick = tokio::time::interval(std::time::Duration::from_secs(60));
                tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                loop {
                    tick.tick().await;
                    match trace_scheduler.requeue_expired_subtitles().await {
                        Ok(n) if n > 0 => tracing::info!(requeued=n,"expired subtitle leases returned to queue"),
                        Ok(_) => {},
                        Err(error) => tracing::warn!(%error,"expired subtitle requeue unavailable"),
                    }
                    match trace_scheduler.reclaim_paused_media_leases().await {
                        Ok(n) if n > 0 => tracing::info!(reclaimed=n,"paused media leases reclaimed"),
                        Ok(_) => {},
                        Err(error) => tracing::warn!(%error,"paused media lease recovery unavailable"),
                    }
                    if let Err(error) = trace_scheduler.reconcile_exhausted_jobs().await {
                        tracing::warn!(%error,"expired stage recovery unavailable");
                    }
                    if let Err(error) = trace_scheduler.reconcile_translation_traces().await {
                        tracing::warn!(%error,"translation trace recovery unavailable");
                    }
                }
            });

            // The original youtube.settings.home_scan_enabled flag is the
            // owner of this schedule. Worker startup checks due immediately;
            // API-only instances never start a scanner.
            let home_state = AppState {
                config: config.clone(),
                db: db.clone(),
                scheduler: scheduler.clone(),
                storage: storage.clone(),
            };
            tokio::spawn(async move {
                let mut tick = tokio::time::interval(std::time::Duration::from_secs(60));
                tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                loop {
                    tick.tick().await;
                    match videoroll_v2::youtube_home_run_v1::run_due(&home_state).await {
                        Ok(true) => tracing::info!("scheduled YouTube Home scan completed"),
                        Ok(false) => {}
                        Err(error) => {
                            tracing::warn!(error=%error,"scheduled YouTube Home scan failed")
                        }
                    }
                }
            });
            if config.source_scanner_enabled {
                let scanner_config = config.clone();
                let scanner_db = db.clone();
                let scanner_scheduler = scheduler.clone();
                tokio::spawn(async move {
                    let seconds=std::env::var("YOUTUBE_SOURCE_SCAN_TICK_SECONDS").ok().and_then(|v|v.parse::<u64>().ok()).unwrap_or(30).max(15);
                    loop {
                        if let Err(error) = videoroll_v2::sources::scan_due(
                            &scanner_config,
                            &scanner_db,
                            &scanner_scheduler,
                        )
                        .await
                        {
                            tracing::warn!(error=%error,"periodic YouTube source scan unavailable");
                        }
                        tokio::time::sleep(std::time::Duration::from_secs(seconds)).await;
                    }
                });
            }
            if config.native_bilibili_allowed {
                let mapping_config=config.clone();
                let mapping_db=db.clone();
                tokio::spawn(async move {
                    let mut tick=tokio::time::interval(std::time::Duration::from_secs(60));
                    tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                    loop {
                        tick.tick().await;
                        match videoroll_v2::bilibili::refresh_activity_mapping(&mapping_config,&mapping_db).await {
                            Ok(v) if v["cache_hit"]==false => tracing::info!(checked=v["entries"].as_object().map_or(0,|o|o.len()),complete=v["complete"].as_bool().unwrap_or(false),"Bilibili activity mapping refreshed"),
                            Ok(_)=>{},
                            Err(_)=>tracing::warn!("Bilibili activity mapping refresh unavailable"),
                        }
                    }
                });
            }
            if config.native_bilibili_allowed && config.native_bilibili_subtitles {
                let subtitles_config = config.clone();
                let subtitles_db = db.clone();
                let subtitles_storage = storage.clone();
                tokio::spawn(async move {
                    let mut tick = tokio::time::interval(std::time::Duration::from_secs(45));
                    loop {
                        tick.tick().await;
                        match videoroll_v2::bili_subtitles::tick(
                            &subtitles_config,
                            &subtitles_db,
                            &subtitles_storage,
                        )
                        .await
                        {
                            Ok(true) => tracing::debug!("native Bilibili subtitle task processed"),
                            Ok(false) => {}
                            Err(error) => tracing::warn!(error=%error,
                                "native Bilibili subtitle sync unavailable (publish unaffected)"),
                        }
                    }
                });
            }
            if config.native_bilibili_allowed {
                let collection_config = config.clone();
                let collection_db = db.clone();
                tokio::spawn(async move {
                    let mut tick = tokio::time::interval(std::time::Duration::from_secs(45));
                    tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                    loop {
                        tick.tick().await;
                        match videoroll_v2::bilibili::collection_tick(
                            &collection_config,
                            &collection_db,
                        )
                        .await
                        {
                            Ok(true) => {
                                tracing::debug!("optional Bilibili collection task processed")
                            }
                            Ok(false) => {}
                            Err(error) => {
                                tracing::warn!(error=%error,"optional Bilibili collection sync unavailable; publication unaffected")
                            }
                        }
                    }
                });
            }
            if config.native_bilibili_allowed {
                let p2_config = config.clone();
                let p2_db = db.clone();
                let p2_registry = storage.clone();
                tokio::spawn(async move {
                    let mut tick = tokio::time::interval(std::time::Duration::from_secs(15));
                    loop {
                        tick.tick().await;
                        if let Err(error) = videoroll_v2::bili_p2::reconcile_stale(&p2_db).await {
                            tracing::warn!(error=%error,"native Bilibili P2 stale intent reconciliation failed");
                        }
                        if let Err(error) =
                            videoroll_v2::bili_p2::tick(&p2_config, &p2_db, &p2_registry).await
                        {
                            tracing::warn!(error=%error,"native Bilibili P2 processing failed");
                        }
                    }
                });
            }
            if config.social_publish_allowed {
                let social_config = config.clone();
                let social_db = db.clone();
                tokio::spawn(async move {
                    let mut tick = tokio::time::interval(std::time::Duration::from_secs(15));
                    loop {
                        tick.tick().await;
                        if let Err(error) =
                            videoroll_v2::social_publish::reconcile_stale(&social_db).await
                        {
                            tracing::warn!(error=%error,"SAU social dispatch recovery failed");
                        }
                        if let Err(error) =
                            videoroll_v2::social_publish::reconcile_receipts(&social_db).await
                        {
                            tracing::warn!(error=%error,"SAU publish receipt reconciliation failed");
                        }
                        if let Err(error) =
                            videoroll_v2::social_publish::tick(&social_config, &social_db).await
                        {
                            tracing::warn!(error=%error,"SAU social publish handoff failed");
                        }
                    }
                });
            }
            let historical_db = db.clone();
            let historical_config = config.clone();
            tokio::spawn(async move {
                let mut timer = tokio::time::interval(std::time::Duration::from_secs(10));
                timer.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                loop {
                    timer.tick().await;
                    if let Err(error) =
                        videoroll_v2::historical_p2_render::tick(&historical_db, &historical_config)
                            .await
                    {
                        tracing::warn!(%error,"historical P2 rendering deferred");
                    }
                }
            });
            let outbox_db = db.clone();
            let outbox_config = config.clone();
            tokio::spawn(async move {
                let mut timer = tokio::time::interval(std::time::Duration::from_secs(5));
                timer.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                loop {
                    timer.tick().await;
                    if let Err(error) =
                        videoroll_v2::outbox_dispatcher::tick(&outbox_db, &outbox_config, 100).await
                    {
                        tracing::warn!(%error,"native outbox dispatch incomplete");
                    }
                }
            });
            let executor = Executor::new(config.clone(), db.clone(), scheduler, storage);
            let mut workers = tokio::task::JoinSet::new();
            let failed_retention = config.cleanup_grace;
            let timeout_db=db.clone();
            workers.spawn(async move {
                let mut tick=tokio::time::interval(std::time::Duration::from_secs(60));
                tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                let hours=videoroll_v2::maintenance_publish_timeout_v1::timeout_hours();
                let mut cursor=None;
                loop {
                    tick.tick().await;
                    match videoroll_v2::maintenance_publish_timeout_v1::tick(&timeout_db,hours,&mut cursor).await {
                        Ok(n) if n>0=>tracing::info!(recovered=n,"stale publishing tasks recovered"),
                        Ok(_)=>{},
                        Err(error)=>tracing::warn!(%error,"publishing timeout scan deferred"),
                    }
                }
            });
            if videoroll_v2::maintenance_terminal_storage_v1::scheduled_enabled() {
                let legacy_store=maintenance_store.clone();
                let cache_config=config.clone();
                workers.spawn(async move {
                    let mut tick=tokio::time::interval(std::time::Duration::from_secs(15));
                    tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                    loop {
                        tick.tick().await;
                        if let Err(error)=videoroll_v2::maintenance_terminal_storage_v1::scheduled_tick(
                            &legacy_store,failed_retention,false).await {
                            tracing::warn!(%error,"legacy retention page deferred");
                        }
                        match videoroll_v2::maintenance_terminal_storage_v1::cleanup_youdub(&cache_config,&legacy_store,8,false,None).await {
                            Ok(result) if result["tasks"].as_i64().unwrap_or(0)>0=>tracing::info!(%result,"YouDub cache retention page complete"),
                            Ok(_)=>{},
                            Err(error)=>tracing::warn!(%error,"YouDub cache retention page deferred"),
                        }
                    }
                });
            }
            workers.spawn(async move {
                // Indexed due-date GC; zero directory scans on idle cycles.
                let mut tick = tokio::time::interval(std::time::Duration::from_secs(300));
                let mut next_upload_sweep=tokio::time::Instant::now();
                loop {
                    tick.tick().await;
                    match videoroll_v2::auth::collect_expired_login_limits(&maintenance_store.db,1000).await {
                        Ok(n) if n>0=>tracing::info!(removed=n,"expired authentication buckets removed"),
                        Ok(_)=>{},
                        Err(error)=>tracing::warn!(%error,"authentication bucket cleanup deferred"),
                    }
                    if tokio::time::Instant::now()>=next_upload_sweep{
                        next_upload_sweep=tokio::time::Instant::now()+std::time::Duration::from_secs(3600);
                        match maintenance_store.collect_abandoned_uploads().await{
                            Ok(n) if n>0=>tracing::info!(removed=n,"abandoned uploads cleaned"),
                            Ok(_)=>{},
                            Err(error)=>tracing::warn!(%error,"abandoned upload cleanup deferred")
                        }
                    }
                    let retention=videoroll_v2::operations_v1::published_retention(
                        &maintenance_store.db
                    ).await;
                    match retention {
                        Ok(ttl)=>{
                            if let Err(error)=maintenance_store.reconcile_terminal_resources(50,failed_retention,ttl).await {
                                tracing::warn!(%error,"terminal resource release reconciliation failed");
                            }
                            if let Err(error)=maintenance_store
                                .reconcile_published_resources(50,ttl).await{
                                tracing::warn!(%error,"published resource retention backfill failed");
                            }
                        },
                        Err(error)=>tracing::warn!(%error,"published retention settings unavailable"),
                    }
                    match videoroll_v2::maintenance_terminal_storage_v1::retry_pending_deletes(&maintenance_store, 100).await {
                        Ok(n) if n > 0 => tracing::info!(removed=n,"legacy pending storage deletes completed"),
                        Ok(_) => {},
                        Err(error) => tracing::warn!(%error,"legacy pending storage deletion deferred"),
                    }
                    if let Err(e) = maintenance_store.collect(100, failed_retention).await {
                        tracing::warn!(error=%e,"v2 object garbage collection failed");
                    }
                    if let Err(e) = maintenance_store.collect_workdirs(20, failed_retention).await {
                        tracing::warn!(error=%e,"v2 workdir garbage collection failed");
                    }
                }
            });
            for index in 0..config.worker_count {
                let worker = executor.clone();
                workers.spawn(async move { worker.worker_loop(index).await });
            }
            while let Some(result) = workers.join_next().await {
                result?;
            }
        }
        Command::BilibiliActivityAudit {limit}=>{
            let result=videoroll_v2::bilibili::activity_catalog_audit(&config,&db,limit).await?;
            println!("{}",serde_json::to_string_pretty(&result)?);
        }
        Command::SubtitlesTick => {
            let storage = AssetRegistry::new(db.clone(), config.storage_root.clone());
            let processed = videoroll_v2::bili_subtitles::tick(&config, &db, &storage).await?;
            tracing::info!(processed, "native subtitle sync tick finished");
        }
        Command::P2ResumeUploaded {publish_job_id,p1_cid,p2_cid}=>{
            let result=videoroll_v2::bili_p2::resume_uploaded(&config,&db,publish_job_id,p1_cid,p2_cid).await?;
            println!("{}",serde_json::to_string_pretty(&result)?);
        }
        Command::P2Tick => {
            let store = AssetRegistry::new(db.clone(), config.storage_root.clone());
            let stale = videoroll_v2::bili_p2::reconcile_stale(&db).await?;
            let processed = videoroll_v2::bili_p2::tick(&config, &db, &store).await?;
            tracing::info!(stale, processed, "native post-P1 P2 append tick finished");
        }
        Command::SourceTick => {
            let count=if config.source_scanner_enabled{
                let scheduler=Scheduler::new(db.clone(),config.job_lease);
                videoroll_v2::sources::scan_due(&config,&db,&scheduler).await?
            }else{0};
            println!("source_scans_completed={count}");
        }
        Command::HomeTick => {
            let state = AppState {
                config: config.clone(),
                db: db.clone(),
                scheduler: Scheduler::new(db.clone(), config.job_lease),
                storage: AssetRegistry::new(db.clone(), config.storage_root.clone()),
            };
            let did_run = videoroll_v2::youtube_home_run_v1::run_due(&state).await?;
            println!("home_scan_run={did_run}");
        }
        Command::SocialTick => {
            let stale = videoroll_v2::social_publish::reconcile_stale(&db).await?;
            let receipts = videoroll_v2::social_publish::reconcile_receipts(&db).await?;
            let dispatched = videoroll_v2::social_publish::tick(&config, &db).await?;
            tracing::info!(
                stale,
                receipts,
                dispatched,
                "SAU social publish tick finished"
            );
        }
        Command::TaskOwnershipAudit { after, limit } => {
            println!(
                "{}",
                serde_json::to_string_pretty(
                    &videoroll_v2::task_ownership::audit(&db, after, limit).await?
                )?
            );
        }
        Command::TaskOwnershipBulk {
            after,
            limit,
            apply,
            quiesced,
            plan_token,
        } => {
            println!(
                "{}",
                serde_json::to_string_pretty(
                    &videoroll_v2::task_ownership::bulk(
                        &db,
                        &config,
                        after,
                        limit,
                        apply,
                        quiesced,
                        plan_token.as_deref()
                    )
                    .await?
                )?
            );
        }
        Command::TaskOwnershipAdopt {
            task,
            quiesced,
            resume,
            stopped_run,
        } => {
            println!(
                "{}",
                serde_json::to_string_pretty(
                    &videoroll_v2::task_ownership::adopt(
                        &db,
                        &config,
                        task,
                        quiesced,
                        resume,
                        stopped_run
                    )
                    .await?
                )?
            );
        }
        Command::StandalonePreflight { startup } => {
            let report = videoroll_v2::native_deployment::preflight(&db, &config, startup).await?;
            println!("{}", serde_json::to_string_pretty(&report)?);
            if report["ready"] != true {
                anyhow::bail!("standalone deployment preflight failed");
            }
        }
        Command::OutboxTick => {
            let result = videoroll_v2::outbox_dispatcher::tick(&db, &config, 100).await?;
            println!("{}", result);
        }
        Command::OutboxAudit { require_ready } => {
            let report = videoroll_v2::outbox_dispatcher::audit(&db).await?;
            println!("{}", serde_json::to_string_pretty(&report)?);
            if require_ready && report["delivery_ledger_ready"] != true {
                anyhow::bail!("unresolved outbox delivery rows block cutover");
            }
        }
        Command::OutboxAdopt {
            quiesced,
            sau_ready,
        } => {
            println!(
                "{}",
                serde_json::to_string_pretty(
                    &videoroll_v2::outbox_dispatcher::adopt(&db, quiesced, sau_ready).await?
                )?
            );
        }
        Command::HistoricalP2RenderTick => {
            let processed = videoroll_v2::historical_p2_render::tick(&db, &config).await?;
            tracing::info!(processed, "historical P2 render tick finished");
        }
        Command::RenderTick => {
            let processed = videoroll_v2::render_events::tick(&db, &config, 100).await?;
            tracing::info!(processed, "native render receipt tick finished");
        }
        Command::PublishBatchTick => {
            let processed = videoroll_v2::publish_batch_events::tick(&db, 100).await?;
            tracing::info!(processed, "native publish batch event tick finished");
        }
        Command::PublishTimeoutTick => {
            let mut cursor=None;
            let recovered=videoroll_v2::maintenance_publish_timeout_v1::tick(
                &db,videoroll_v2::maintenance_publish_timeout_v1::timeout_hours(),&mut cursor).await?;
            tracing::info!(recovered,"publishing timeout scan finished");
        }
        Command::LegacyStorageTick => {
            let registry=AssetRegistry::new(db,config.storage_root.clone());
            let removed=videoroll_v2::maintenance_terminal_storage_v1::scheduled_tick(
                &registry,config.cleanup_grace,true).await?;
            let youdub=videoroll_v2::maintenance_terminal_storage_v1::cleanup_youdub(&config,&registry,32,false,None).await?;
            tracing::info!(removed,%youdub,"legacy retention page finished");
        }
        Command::StorageIntegrityAudit{after,limit,max_hash_mib,directory}=>{
            let registry=AssetRegistry::new(db,config.storage_root.clone());
            println!("{}",serde_json::to_string_pretty(&videoroll_v2::storage_integrity::audit(&registry,after,limit,max_hash_mib,directory).await?)?);
        }
        Command::LegacyPartials{older_than_seconds,limit,delete,quiesced,exclusive_root}=>{
            let older=older_than_seconds.or_else(||std::env::var("STORAGE_PARTIAL_RETENTION_SECONDS").ok().and_then(|v|v.parse().ok())).unwrap_or(86400);
            let root=config.storage_root.clone();
            let report=tokio::task::spawn_blocking(move||videoroll_v2::storage_integrity::legacy_partials(&root,older,limit,&delete,quiesced,exclusive_root)).await??;
            println!("{}",serde_json::to_string_pretty(&report)?);
        }
        Command::Gc { limit } => {
            let registry = AssetRegistry::new(db, config.storage_root.clone());
            let batch_events =
                videoroll_v2::publish_batch_events::tick(&registry.db, limit).await?;
            let ttl = videoroll_v2::operations_v1::published_retention(&registry.db).await?;
            let released = registry
                .reconcile_terminal_resources(limit, config.cleanup_grace, ttl)
                .await?;
            let published = registry.reconcile_published_resources(limit, ttl).await?;
            let legacy_pending = videoroll_v2::maintenance_terminal_storage_v1::retry_pending_deletes(&registry, limit).await?;
            let deleted = registry.collect(limit, config.cleanup_grace).await?;
            let directories = registry.collect_workdirs(limit, config.cleanup_grace).await?;
            let auth_buckets=videoroll_v2::auth::collect_expired_login_limits(&registry.db,limit).await?;
            tracing::info!(
                auth_buckets,
                batch_events,
                released,
                legacy_pending,
                deleted,
                published,
                directories,
                "expired assets and workdirs deleted"
            );
        }
    }
    Ok(())
}
