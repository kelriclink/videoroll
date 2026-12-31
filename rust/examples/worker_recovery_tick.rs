//! Test-only driver of the production recovery primitives; never executes work.
//! Require a private PG18 socket, fixture marker and loopback-only namespace.
use anyhow::{Result, ensure};
use videoroll_v2::{Config, Database, scheduler::Scheduler};

#[tokio::main]
async fn main() -> Result<()> {
    tracing_subscriber::fmt().with_writer(std::io::stderr).init();
    let config = Config::from_env()?;
    let root = config.storage_root.to_str().unwrap_or("");
    ensure!(root.starts_with("/tmp/vr-recovery-"));
    ensure!(config.database_url.ends_with(&format!("{root}/pg").replace('/', "%2F")));
    let net = std::fs::read_to_string("/proc/net/dev")?;
    let interfaces: Vec<_> = net.lines().skip(2).filter_map(|l| l.split_once(':').map(|(n, _)| n.trim())).collect();
    ensure!(interfaces == ["lo"]);
    let db = Database::connect(&config.database_url).await?;
    let marker: String = sqlx::query_scalar("SELECT marker FROM worker_recovery_fixture_marker")
        .fetch_one(&db.pool).await?;
    ensure!(marker == config.internal_token);
    let scheduler = Scheduler::new(db.clone(), config.job_lease);
    match std::env::args().nth(1).as_deref() {
        Some("worker-reboot-recovery-tick") => println!("previous-boot recovery: {}", scheduler.recover_after_reboot().await?),
        Some("worker-maintenance-tick") => {
            println!("expired subtitle requeue: {}", scheduler.requeue_expired_subtitles().await?);
            println!("paused media reclaim: {}", scheduler.reclaim_paused_media_leases().await?);
            println!("expired publish quarantine: {}", scheduler.quarantine_expired_publish().await?);
            println!("exhausted job reconcile: {}", scheduler.reconcile_exhausted_jobs().await?);
            println!("translation trace reap: {}", scheduler.reconcile_translation_traces().await?);
        }
        Some("render-tick") => println!("settled render receipts: {}", videoroll_v2::render_events::tick(&db, &config, 100).await?),
        _ => anyhow::bail!("fixture recovery command required"),
    }
    Ok(())
}
