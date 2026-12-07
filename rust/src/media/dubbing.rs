//! Isolated subprocess adapter for the third-party YouDub VoxCPM2/Demucs pipeline.
//! The original model runtime is not embedded inside the Tokio API.
use crate::{
    AppError, AppResult, Config, Database,
    domain::WorkItem,
    media::ffmpeg::{ensure_task_asset, install_task_asset, latest_asset_key, probe_video},
    storage::AssetRegistry,
};
use serde_json::{Value, json};
use std::{
    path::{Path, PathBuf},
    process::Stdio,
    time::Duration,
};
use tokio::{fs, process::Command};
use uuid::Uuid;

/// Select the completed P1 receipt from this workflow, never a raw input
/// or another generation's result when this workflow has its own render job.
async fn p1_video_for_mux(db: &Database, registry: &AssetRegistry, job: &WorkItem) -> AppResult<PathBuf> {
    let current: Option<(String, Option<String>, Option<String>)> = sqlx::query_as(
        "SELECT state,result->>'storage_key',result->>'sha256' FROM vr2_jobs WHERE workflow_id=$1 AND generation=$2 AND stage='render'"
    ).bind(job.workflow_id).bind(job.generation).fetch_optional(&db.pool).await?;
    let (key, expected) = match current {
        Some((state, Some(key), sha)) if state == "succeeded" => (key, sha),
        Some(_) => return Err(AppError::Conflict("P2 requires a completed P1 render receipt".into())),
        // Explicit dubbing-only restarts do not create a new P1 render job.
        None => (latest_asset_key(db, job.task_id, "video_final").await?
            .ok_or_else(|| AppError::Conflict("P2 requires an existing P1 video_final asset".into()))?, None),
    };
    let asset_sha: Option<String> = sqlx::query_scalar(
        "SELECT sha256 FROM assets WHERE task_id=$1 AND kind::text='video_final' AND storage_key=$2 ORDER BY created_at DESC LIMIT 1"
    ).bind(job.task_id).bind(&key).fetch_optional(&db.pool).await?.flatten();
    let actual = registry.sha256(&key).await?.0;
    if asset_sha.as_deref() != Some(actual.as_str()) || expected.as_ref().is_some_and(|v| v != &actual) {
        return Err(AppError::Conflict("P1 video asset differs from its completed receipt".into()));
    }
    registry.resolve_existing(&key).await
}

pub async fn auto_enabled(db: &Database, job: &WorkItem) -> AppResult<bool> {
    let setting = crate::settings::effective(db, "subtitle.auto_profile").await?;
    let settings: Option<Value> =
        sqlx::query_scalar("SELECT configuration FROM vr2_workflows WHERE id=$1")
            .bind(job.workflow_id)
            .fetch_optional(&db.pool)
            .await?;
    dubbing_enabled(&setting, &settings.unwrap_or_else(|| json!({})))
}

async fn selected_tts_provider(db: &Database, job: &WorkItem, runtime: &Path) -> AppResult<String> {
    let workflow: Option<Value> =
        sqlx::query_scalar("SELECT configuration FROM vr2_workflows WHERE id=$1")
            .bind(job.workflow_id)
            .fetch_optional(&db.pool)
            .await?;
    let explicit = workflow
        .as_ref()
        .and_then(|value| {
            value
                .pointer("/dubbing/provider")
                .or_else(|| value.pointer("/dubbing/tts_provider"))
        })
        .and_then(Value::as_str);
    let provider = if let Some(value) = explicit {
        value.to_owned()
    } else {
        match fs::read(runtime.join("videoroll-control.json")).await {
            Ok(bytes) => {
                serde_json::from_slice::<Value>(&bytes).unwrap_or_default()["tts_provider"]
                    .as_str()
                    .unwrap_or("voxcpm2")
                    .to_owned()
            }
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => "voxcpm2".to_owned(),
            Err(error) => return Err(error.into()),
        }
    };
    if !matches!(provider.as_str(), "voxcpm2" | "moss-tts") {
        return Err(AppError::Invalid(format!(
            "unsupported YouDub TTS provider: {provider}"
        )));
    }
    Ok(provider)
}
async fn pinned_tts_provider(runtime: &Path, id: &str) -> AppResult<String> {
    let path = runtime
        .join(".videoroll-source-pins")
        .join(format!("{id}.json"));
    let bytes = match fs::read(path).await {
        Ok(bytes) => bytes,
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok("voxcpm2".into()),
        Err(error) => return Err(error.into()),
    };
    let pin: Value = serde_json::from_slice(&bytes)
        .map_err(|_| AppError::Conflict("YouDub source pin is invalid".into()))?;
    let provider = pin["tts_provider"].as_str().unwrap_or("voxcpm2");
    if !matches!(provider, "voxcpm2" | "moss-tts") {
        return Err(AppError::Conflict(
            "YouDub source pin has an unsupported TTS provider".into(),
        ));
    }
    Ok(provider.to_owned())
}
pub(crate) async fn pinned_provider_for_workflow(
    runtime: &Path,
    workflow_id: Uuid,
    fallback: Option<&str>,
) -> AppResult<String> {
    let id = Uuid::new_v5(
        &Uuid::NAMESPACE_OID,
        format!("VideoRoll-v2-YouDub:{workflow_id}").as_bytes(),
    );
    let pin = runtime
        .join(".videoroll-source-pins")
        .join(format!("{id}.json"));
    match fs::read(&pin).await {
        Ok(bytes) => {
            let value: Value = serde_json::from_slice(&bytes)
                .map_err(|_| AppError::Conflict("YouDub source pin is invalid".into()))?;
            let provider = value["tts_provider"].as_str().unwrap_or("voxcpm2");
            if !matches!(provider, "voxcpm2" | "moss-tts") {
                return Err(AppError::Conflict(
                    "YouDub source pin has an unsupported TTS provider".into(),
                ));
            }
            Ok(provider.to_owned())
        }
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
            if let Some(provider) = fallback {
                if !matches!(provider, "voxcpm2" | "moss-tts") {
                    return Err(AppError::Conflict(
                        "workflow has an unsupported YouDub TTS provider".into(),
                    ));
                }
                return Ok(provider.to_owned());
            }
            match fs::read(runtime.join("videoroll-control.json")).await {
                Ok(bytes) => {
                    let value: Value = serde_json::from_slice(&bytes).unwrap_or_default();
                    let provider = value["tts_provider"].as_str().unwrap_or("voxcpm2");
                    if !matches!(provider, "voxcpm2" | "moss-tts") {
                        return Err(AppError::Conflict(
                            "runtime has an unsupported YouDub TTS provider".into(),
                        ));
                    }
                    Ok(provider.to_owned())
                }
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                    Ok("voxcpm2".to_owned())
                }
                Err(error) => Err(error.into()),
            }
        }
        Err(error) => Err(error.into()),
    }
}
fn moss_model_dir() -> PathBuf {
    std::env::var_os("MOSS_TTS_MODEL_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5"))
}
fn moss_codec_dir() -> PathBuf {
    std::env::var_os("MOSS_TTS_CODEC_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|| {
            PathBuf::from("/DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer")
        })
}
async fn moss_model_revision() -> AppResult<String> {
    use sha2::{Digest, Sha256};
    let model = moss_model_dir();
    let codec = moss_codec_dir();
    let mut digest = Sha256::new();
    for path in [
        model.join("config.json"),
        model.join("model.safetensors.index.json"),
        codec.join("config.json"),
        codec.join("model.safetensors.index.json"),
    ] {
        digest.update(echo_sha(&path).await?.as_bytes());
    }
    for path in (1..=4)
        .map(|index| model.join(format!("model-{index:05}-of-00004.safetensors")))
        .chain((1..=2).map(|index| codec.join(format!("model-{index:05}-of-00002.safetensors"))))
    {
        let metadata = fs::metadata(&path).await?;
        digest.update(metadata.len().to_le_bytes());
        let modified = metadata
            .modified()
            .ok()
            .and_then(|value| value.duration_since(std::time::UNIX_EPOCH).ok())
            .map(|value| value.as_nanos())
            .unwrap_or_default();
        digest.update(modified.to_le_bytes());
    }
    Ok(hex::encode(digest.finalize()))
}

pub(crate) fn dubbing_enabled(profile: &Value, overrides: &Value) -> AppResult<bool> {
    // Manual/explicit settings (including historical adoption fences) win.
    if let Some(value) = overrides
        .pointer("/dubbing/enabled")
        .and_then(Value::as_bool)
    {
        return Ok(value);
    }
    if let Some(value) = overrides["auto_dub_p2"].as_bool() {
        return Ok(value);
    }
    // Auto dubbing is an independent media stage, not a publish option.
    Ok(profile["auto_dub_p2"].as_bool() == Some(true))
}
fn ensure_isolated_runtime(path: &Path) -> AppResult<()> {
    if !path.is_absolute() {
        return Err(AppError::Invalid(
            "YouDub runtime must be an absolute isolated path".into(),
        ));
    }
    if path == Path::new("/DATA/youdub-runtime") || path == Path::new("/") {
        return Err(AppError::Invalid(
            "v2 cannot use original production YouDub runtime".into(),
        ));
    }
    Ok(())
}
fn bridge_args<'a>(mode: &'a str, task_id: &'a str) -> Vec<&'a str> {
    vec![mode, "--task-id", task_id]
}
fn parse_json_stdout(output: &[u8]) -> AppResult<Value> {
    let value = std::str::from_utf8(output)
        .map_err(|_| AppError::Unavailable("YouDub emitted invalid UTF-8".into()))?;
    // Some third-party ML dependencies print progress before the JSON line.
    for row in value.lines().rev() {
        if let Ok(json) = serde_json::from_str::<Value>(row.trim())
            && json.is_object()
        {
            return Ok(json);
        }
    }
    Err(AppError::Unavailable(
        "YouDub adapter did not return JSON".into(),
    ))
}
async fn active_lease(db: &Database, job: &WorkItem) -> AppResult<()> {
    let active:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.id=$1 AND j.lease_token=$2 AND j.state='running' AND j.lease_until>now() AND w.state='running')")
        .bind(job.id).bind(job.lease_token).fetch_one(&db.pool).await?;
    if !active {
        return Err(AppError::Conflict("YouDub lease lost".into()));
    }
    Ok(())
}
pub(crate) fn parallel_phases_enabled() -> bool {
    std::env::var("VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL").as_deref() == Ok("1") && !echo_selected()
}
pub(crate) fn cpu_extra_slots() -> i64 {
    if parallel_phases_enabled() {
        std::env::var("VIDEOROLL_V2_DUBBING_CPU_EXTRA")
            .ok()
            .and_then(|v| v.parse::<i64>().ok())
            .unwrap_or(1)
            .clamp(0, 1)
    } else {
        0
    }
}
async fn gpu_slot(
    runtime: &Path,
    db: &Database,
    job: &WorkItem,
    shared: bool,
) -> AppResult<std::fs::File> {
    phase_slot(runtime, db, job, ".videoroll-native-gpu.lock", shared).await
}
async fn phase_slot(
    runtime: &Path,
    db: &Database,
    job: &WorkItem,
    name: &str,
    shared: bool,
) -> AppResult<std::fs::File> {
    fs::create_dir_all(runtime).await?;
    // This is the same per-runtime flock used by the old Python adapter.
    // Never hold a SQL transaction during GPU admission or inference.
    let file = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(runtime.join(name))?;
    use std::os::fd::AsRawFd;
    loop {
        active_lease(db, job).await?;
        if unsafe {
            libc::flock(
                file.as_raw_fd(),
                (if shared { libc::LOCK_SH } else { libc::LOCK_EX }) | libc::LOCK_NB,
            )
        } == 0
        {
            return Ok(file);
        }
        let error = std::io::Error::last_os_error();
        if error.kind() != std::io::ErrorKind::WouldBlock {
            return Err(error.into());
        }
        tokio::time::sleep(Duration::from_secs(2)).await;
    }
}
fn missing_task(error: &AppError) -> bool {
    // Only an explicit missing task response authorizes creation. Do not
    // treat SQLite busy, transport, permission or malformed JSON as absent.
    matches!(error,AppError::NotFound(message) if message=="YouDub task absent")
}
pub(crate) fn typed_cuda_error(tail: &str, pid: Option<u32>) -> bool {
    tail.lines().rev().take(8).any(|line| {
        serde_json::from_str::<Value>(line).ok().is_some_and(|v|
            v["error_code"] == "cuda_gpu_not_ready" &&
            pid.is_none_or(|p| v["pid"].as_u64() == Some(u64::from(p))))
    })
}
pub(crate) async fn command(config: &Config, runtime: &Path, args: &[&str]) -> AppResult<Value> {
    let python = config
        .youdub_python
        .as_ref()
        .ok_or_else(|| AppError::Unavailable("YouDub Python runtime is not configured".into()))?;
    let bridge = config
        .youdub_bridge
        .as_ref()
        .ok_or_else(|| AppError::Unavailable("YouDub bridge path is not configured".into()))?;
    let result = Command::new(python)
        .arg(bridge)
        .args(args)
        .env("VIDEOROLL_YOUDUB_RUNTIME", runtime)
        .env("VIDEOROLL_YOUDUB_STATUS_PROTOCOL", "2")
        .stdin(Stdio::null())
        .kill_on_drop(true)
        .output()
        .await?;
    if !result.status.success() {
        let error = String::from_utf8_lossy(&result.stderr);
        if args.first() == Some(&"--status")
            && result.status.code() == Some(44)
            && error.trim() == "VIDEOROLL_YOUDUB_TASK_NOT_FOUND"
        {
            return Err(AppError::NotFound("YouDub task absent".into()));
        }
        if result.status.code() == Some(46) && typed_cuda_error(&error, None) {
            tracing::warn!(detail=%error.chars().take(1000).collect::<String>(), "YouDub CUDA temporarily unavailable");
            return Err(AppError::Unavailable("cuda_gpu_not_ready".into()));
        }
        if result.status.code() == Some(45)
            && error.lines().last() == Some("VIDEOROLL_YOUDUB_SQLITE_BUSY") {
            return Err(AppError::Unavailable("youdub_sqlite_busy".into()));
        }
        return Err(AppError::Unavailable(format!(
            "YouDub bridge exited with {}: {}",
            result.status,
            error
                .chars()
                .rev()
                .take(500)
                .collect::<String>()
                .chars()
                .rev()
                .collect::<String>()
        )));
    }
    parse_json_stdout(&result.stdout)
}
fn native_progress(value: &Value) -> (String, u64) {
    let stage = value["current_stage"].as_str().unwrap_or("");
    let rows = value["stages"].as_array();
    let count = rows.map_or(0, |r| r.len()).clamp(1, 64);
    let completed = rows
        .into_iter()
        .flatten()
        .filter(|v| matches!(v["status"].as_str(), Some("succeeded" | "skipped")))
        .count()
        .min(count);
    let partial = rows
        .into_iter()
        .flatten()
        .find(|v| {
            v["name"].as_str() == Some(stage)
                && !matches!(v["status"].as_str(), Some("succeeded" | "skipped"))
        })
        .and_then(|v| v["progress"].as_f64())
        .filter(|v| v.is_finite())
        .unwrap_or(0.)
        .clamp(0., 100.);
    let progress = ((completed as f64 + partial / 100.) * 96. / count as f64)
        .floor()
        .clamp(1., 96.) as u64;
    let status = match stage {
        "tts" => "synthesizing",
        "waiting_demucs" | "waiting_voxcpm" => "waiting_gpu",
        "waiting_merge_audio" => "waiting_cpu",
        "merge_audio" | "split_audio" => "aligning",
        "merge_video" => "mixing",
        "render_video" => "rendering",
        _ => "preparing",
    };
    (status.into(), progress)
}
// Ignore wall-clock elapsed counters: unchanged status must not generate WAL.
fn progress_sample(value: &Value) -> Value {
    let stage = &value["current_stage"];
    let row = value["stages"].as_array().and_then(|rows| rows.iter().find(|r| &r["name"] == stage));
    json!([native_progress(value), stage, value["engine"], value["segments_completed"],
        value["segments_total"], value["cpu_ready"],
        row.map(|r| &r["progress"]), row.map(|r| &r["message"])])
}
async fn save_progress(db: &Database, job: &WorkItem, value: &Value) -> AppResult<()> {
    let (phase, progress) = native_progress(value);
    let engine = value["engine"].as_str().unwrap_or("youdub");
    let stage = value["current_stage"]
        .as_str()
        .unwrap_or("")
        .chars()
        .take(64)
        .collect::<String>();
    let stage_row = value["stages"].as_array().and_then(|rows| {
        rows.iter()
            .find(|v| v["name"].as_str() == Some(stage.as_str()))
    });
    let stage_progress = stage_row
        .and_then(|r| r["progress"].as_i64())
        .map(|n| n.clamp(0, 100) as i32);
    let message = stage_row
        .and_then(|r| r["message"].as_str())
        .map(|s| s.chars().take(300).collect::<String>());
    let rows=sqlx::query("UPDATE operation_inbox j SET result_json=jsonb_set(COALESCE(j.result_json,'{}'::jsonb),'{dubbing_progress}',jsonb_build_object('phase',$3::text,'progress',CASE WHEN j.result_json#>>'{dubbing_progress,attempt}'=($7::int)::text THEN GREATEST($4::int,CASE WHEN jsonb_typeof(j.result_json#>'{dubbing_progress,progress}')='number' THEN (j.result_json#>>'{dubbing_progress,progress}')::int ELSE 0 END) ELSE $4::int END,'stage',$5::text,'engine',$6::text,'attempt',$7::int,'segments_completed',$8::int,'segments_total',$9::int,'stage_progress',$10::int,'message',$11::text),true) || CASE WHEN $12::bool THEN jsonb_build_object('dubbing_cpu_ready',true) ELSE '{}'::jsonb END,updated_at=now() WHERE j.id=$1 AND j.lease_token=$2 AND j.runtime_engine='rust-v2' AND j.status='running' AND j.lease_until>now() AND EXISTS(SELECT 1 FROM pipeline_runs w WHERE w.id=j.workflow_id AND w.state='running')")
        .bind(job.id).bind(job.lease_token).bind(phase).bind(progress as i32).bind(stage).bind(engine).bind(job.attempts).bind(value["segments_completed"].as_i64().map(|v|v as i32)).bind(value["segments_total"].as_i64().map(|v|v as i32)).bind(stage_progress).bind(message).bind(value["cpu_ready"].as_bool()==Some(true)).execute(&db.pool).await?.rows_affected();
    if rows != 1 {
        return Err(AppError::Conflict(
            "YouDub lease lost while reporting progress".into(),
        ));
    }
    Ok(())
}
// Progress is observational; phase boundaries and lease checks are not.
// Slow telemetry must not cancel a valid inference or block its heartbeat.
async fn save_poll_progress(
    db: &Database, job: &WorkItem, value: &Value, last: &mut Option<Value>,
) -> AppResult<()> {
    let sample=progress_sample(value);
    if last.as_ref()==Some(&sample) { return Ok(()); }
    match tokio::time::timeout(Duration::from_secs(3),save_progress(db,job,value)).await {
        Ok(Ok(())) => { *last=Some(sample); Ok(()) }
        Ok(Err(AppError::Database(error))) => {
            tracing::debug!(job_id=%job.id,%error,"YouDub telemetry write deferred");
            Ok(())
        }
        Err(_) => {
            tracing::debug!(job_id=%job.id,"YouDub telemetry write timed out; will resample");
            Ok(())
        }
        Ok(Err(error)) => Err(error),
    }
}
struct OwnedGroup(Option<u32>);
impl Drop for OwnedGroup {
    fn drop(&mut self) {
        if let Some(pid) = self.0.take() {
            if pid > 1 && pid <= i32::MAX as u32 {
                unsafe {
                    libc::kill(-(pid as i32), libc::SIGKILL);
                }
            }
        }
    }
}
// Capture an exact resident process via a Linux pidfd; never signal a
// reused PID, a process from another runtime, or an arbitrary PID file.
// The control API starts residents with setsid and a dedicated runtime.
struct ResidentGuard {
    fd: std::os::fd::OwnedFd,
    armed: bool,
}
impl ResidentGuard {
    fn capture(runtime: &Path, bridge: &Path) -> AppResult<Self> {
        use std::os::fd::{AsRawFd, FromRawFd};
        let pid = std::fs::read_to_string(runtime.join("voxcpm-resident.pid"))?
            .trim()
            .parse::<i32>()
            .map_err(|_| AppError::Conflict("invalid resident identity".into()))?;
        if pid <= 1 {
            return Err(AppError::Conflict("unsafe resident identity".into()));
        }
        let fd = unsafe { libc::syscall(libc::SYS_pidfd_open, pid, 0) };
        if fd < 0 {
            return Err(std::io::Error::last_os_error().into());
        }
        let fd = unsafe { std::os::fd::OwnedFd::from_raw_fd(fd as i32) };
        if !crate::youdub_control_v1::pid_matches(pid as u32, runtime, bridge)? {
            return Err(AppError::Conflict("resident bridge/runtime identity mismatch".into()));
        }
        let mut poll = libc::pollfd {
            fd: fd.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        if unsafe { libc::poll(&mut poll, 1, 0) } != 0 {
            return Err(AppError::Conflict("resident process exited".into()));
        }
        Ok(Self { fd, armed: false })
    }
    fn stop(&mut self) {
        use std::os::fd::AsRawFd;
        if self.armed {
            unsafe {
                libc::syscall(
                    libc::SYS_pidfd_send_signal,
                    self.fd.as_raw_fd(),
                    libc::SIGKILL,
                    std::ptr::null::<libc::siginfo_t>(),
                    0,
                );
            };
            self.armed = false;
        }
    }
    async fn wait_stopped(&self) -> AppResult<()> {
        use std::os::fd::AsRawFd;
        for _ in 0..100 {
            let mut poll = libc::pollfd {
                fd: self.fd.as_raw_fd(),
                events: libc::POLLIN,
                revents: 0,
            };
            if unsafe { libc::poll(&mut poll, 1, 0) } > 0 {
                return Ok(());
            }
            tokio::time::sleep(Duration::from_millis(100)).await;
        }
        Err(AppError::Conflict(
            "resident process stop not confirmed".into(),
        ))
    }
}
impl Drop for ResidentGuard {
    fn drop(&mut self) {
        self.stop();
    }
}
async fn run_monitored(
    config: &Config,
    db: &Database,
    job: &WorkItem,
    runtime: &Path,
    id: &str,
    registry: &AssetRegistry,
) -> AppResult<Value> {
    let provider = pinned_tts_provider(runtime, id).await?;
    let control: Value = match fs::read(runtime.join("videoroll-control.json")).await {
        Ok(raw) => serde_json::from_slice(&raw).unwrap_or_default(),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => json!({}),
        Err(error) => return Err(error.into()),
    };
    if !parallel_phases_enabled() {
        if provider == "moss-tts" {
            // A different resident provider is replaced by the pinned provider
            // before its model is loaded, so do not wait for both models to fit.
            let resident = control["resident"].as_bool() == Some(true);
            wait_phase_memory(db, job, runtime, 24_000, resident).await?;
        }
        return run_monitored_phase(config, db, job, runtime, id, registry, "--run").await;
    }
    // Each phase independently holds its lane admission lock. The original
    // global lock is shared by these native jobs, but excludes legacy users.
    let mut current = command(config, runtime, &bridge_args("--status", id)).await?;
    if !native_stage_complete(&current, "separate") {
        let mut waiting = current.clone();
        waiting["current_stage"] = json!("waiting_demucs");
        save_progress(db, job, &waiting).await?;
        let lane = phase_slot(runtime, db, job, ".videoroll-demucs-slot.lock", false).await?;
        // Publish a kernel-owned demand marker BEFORE waiting for VRAM.
        // A busy resident server may not answer release_idle IPC; its next
        // completed TTS boundary must nevertheless see this Demucs request.
        let _demucs_demand = phase_slot(runtime, db, job, ".videoroll-demucs-admission-wait-v1.lock", false).await?;
        // The native bridge separately holds the whole-allocation lifetime fence.
        crate::youdub_control_v1::release_idle_moss(runtime).await;
        wait_phase_memory(db, job, runtime, 12_000, false).await?;
        // VoxCPM2 is small enough to warm alongside Demucs. MOSS is loaded
        // after separation because its 8B weights consume substantially more VRAM.
        if provider == "voxcpm2"
            && std::env::var("VIDEOROLL_V2_YOUDUB_PRELOAD").as_deref() != Ok("0")
        {
            if control["enabled"].as_bool() != Some(false)
                && control["resident"].as_bool() == Some(true)
            {
                let state = crate::api::AppState {
                    config: std::sync::Arc::new(config.clone()),
                    db: db.clone(),
                    scheduler: crate::scheduler::Scheduler::new(db.clone(), config.job_lease),
                    storage: registry.clone(),
                };
                if let Err(error) =
                    crate::youdub_control_v1::start_resident(&state, runtime, Some("voxcpm2")).await
                {
                    tracing::warn!(%error, "VoxCPM preloading deferred");
                }
            }
        }
        current =
            run_monitored_phase(config, db, job, runtime, id, registry, "--run-separate").await?;
        if current["status"] != "paused" || !native_stage_complete(&current, "separate") {
            return Err(AppError::Conflict(
                "YouDub separation receipt missing".into(),
            ));
        }
        drop(lane);
    }
    if !native_stage_complete(&current, "tts") {
        let mut waiting = current.clone();
        waiting["current_stage"] = json!("waiting_tts");
        save_progress(db, job, &waiting).await?;
        if provider == "moss-tts" && control["resident"].as_bool() == Some(true) {
            wait_moss_cohort(db, job, runtime).await?;
        }
        let lane = phase_slot(runtime, db, job, ".videoroll-voxcpm-slot.lock", false).await?;
        let minimum = if provider == "moss-tts" {
            24_000
        } else {
            12_000
        };
        // Any idle resident model can be replaced before this TTS phase.
        // start_resident verifies the target provider and rechecks VRAM after release.
        let resident_mode = control["resident"].as_bool() == Some(true);
        wait_phase_memory(db, job, runtime, minimum, resident_mode).await?;
        current = run_monitored_phase(config, db, job, runtime, id, registry, "--run").await?;
        if current["status"] != "paused" || !native_stage_complete(&current, "tts") {
            return Err(AppError::Conflict("YouDub TTS receipt missing".into()));
        }
        drop(lane);
    }
    // Audio alignment and mixing are CPU work; neither model lane is held.
    let mut merge_progress = current;
    merge_progress["current_stage"] = json!("waiting_merge_audio");
    merge_progress["cpu_ready"] = json!(true);
    save_progress(db, job, &merge_progress).await?;
    let _lane = phase_slot(runtime, db, job, ".videoroll-merge-slot.lock", false).await?;
    run_monitored_phase(config, db, job, runtime, id, registry, "--run-merge").await
}
/// Experimental bounded cohort admission: if another pinned MOSS task is
/// already near the end of separation, allow it to finish before loading
/// weights. Both TTS requests can then reuse the same resident model.
/// No GPU/lane lock is held during this optional wait.
async fn wait_moss_cohort(db: &Database, job: &WorkItem, runtime: &Path) -> AppResult<()> {
    let seconds = std::env::var("VIDEOROLL_V2_MOSS_COHORT_WAIT_SECONDS")
        .ok().and_then(|v| v.parse::<u64>().ok()).unwrap_or(0).min(120);
    if seconds == 0 { return Ok(()); }
    let deadline = tokio::time::Instant::now() + Duration::from_secs(seconds);
    loop {
        active_lease(db, job).await?;
        if tokio::time::Instant::now() >= deadline { return Ok(()); }
        let peers: Vec<Uuid> = sqlx::query_scalar(
            "SELECT j.workflow_id FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
             WHERE j.id<>$1 AND j.stage='dubbing' AND j.state='running'
               AND j.lease_until>now() AND w.state='running' AND j.generation=w.generation
               AND j.result#>>'{dubbing_progress,stage}'='separate'
               AND CASE WHEN jsonb_typeof(j.result#>'{dubbing_progress,stage_progress}')='number'
                        THEN (j.result#>>'{dubbing_progress,stage_progress}')::double precision>=80
                        ELSE false END LIMIT 8")
            .bind(job.id).fetch_all(&db.pool).await?;
        let mut near_ready = false;
        for peer in peers {
            let id = Uuid::new_v5(&Uuid::NAMESPACE_OID,
                format!("VideoRoll-v2-YouDub:{peer}").as_bytes()).to_string();
            if matches!(pinned_tts_provider(runtime, &id).await.as_deref(), Ok("moss-tts")) {
                near_ready = true;
                break;
            }
        }
        if !near_ready { return Ok(()); }
        tokio::time::sleep(Duration::from_secs(2)).await;
    }
}

fn native_stage_complete(value: &Value, stage: &str) -> bool {
    value["stages"].as_array().is_some_and(|rows| {
        rows.iter().any(|s| {
            s["name"] == stage && matches!(s["status"].as_str(), Some("succeeded" | "skipped"))
        })
    })
}
async fn wait_phase_memory(
    db: &Database,
    job: &WorkItem,
    runtime: &Path,
    minimum_free: i64,
    resident_mode: bool,
) -> AppResult<()> {
    // MOSS needs more free VRAM than VoxCPM2. When resident mode is enabled,
    // an existing PID may be warming up or may hold the other provider; the
    // resident controller will verify the cold-load threshold after releasing
    // that process. Demucs passes false and retains its full overlap budget.
    loop {
        active_lease(db, job).await?;
        let pid = fs::read_to_string(runtime.join("voxcpm-resident.pid"))
            .await
            .ok()
            .and_then(|text| text.trim().parse::<u32>().ok());
        let process_starting =
            pid.is_some_and(|pid| pid > 1 && Path::new(&format!("/proc/{pid}")).exists());
        let resident = resident_mode
            && !crate::youdub_control_v1::resident_idle_released(runtime).await
            && (process_starting || crate::youdub_control_v1::resident_loaded(runtime).await);
        let required_free = if resident {
            minimum_free.min(5_000)
        } else {
            minimum_free
        };
        let raw = tokio::time::timeout(
            Duration::from_secs(5),
            Command::new("nvidia-smi")
                .args([
                    "--query-gpu=memory.total,memory.free",
                    "--format=csv,noheader,nounits",
                ])
                .kill_on_drop(true)
                .output(),
        )
        .await
        .map_err(|_| AppError::Unavailable("GPU phase admission probe timed out".into()))??;
        let data = String::from_utf8_lossy(&raw.stdout);
        let mut rows = data.lines();
        let values = rows
            .next()
            .unwrap_or("")
            .split(',')
            .map(|s| s.trim().parse::<i64>())
            .collect::<Result<Vec<_>, _>>();
        let values =
            values.map_err(|_| AppError::Unavailable("GPU phase admission probe failed".into()))?;
        if !raw.status.success() || values.len() != 2 || rows.next().is_some() || values[0] < 30000
        {
            return Err(AppError::Conflict(
                "parallel YouDub phases require one GPU with at least 30000 MiB".into(),
            ));
        }
        if values[1] >= required_free {
            return Ok(());
        }
        tokio::time::sleep(Duration::from_secs(2)).await;
    }
}
async fn run_monitored_phase(
    config: &Config,
    db: &Database,
    job: &WorkItem,
    runtime: &Path,
    id: &str,
    registry: &AssetRegistry,
    mode: &str,
) -> AppResult<Value> {
    let python = config
        .youdub_python
        .as_ref()
        .ok_or_else(|| AppError::Unavailable("YouDub Python missing".into()))?;
    let bridge = config
        .youdub_bridge
        .as_ref()
        .ok_or_else(|| AppError::Unavailable("YouDub bridge missing".into()))?;
    let provider = pinned_tts_provider(runtime, id).await?;
    let control: Value = match fs::read(runtime.join("videoroll-control.json")).await {
        Ok(raw) => serde_json::from_slice(&raw)
            .map_err(|_| AppError::Conflict("YouDub control invalid".into()))?,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => json!({}),
        Err(e) => return Err(e.into()),
    };
    if control["enabled"].as_bool() == Some(false) {
        return Err(AppError::Unavailable("YouDub disabled".into()));
    }
    let resident = mode == "--run"
        && control["resident"]
            .as_bool()
            .unwrap_or_else(|| std::env::var("VIDEOROLL_YOUDUB_RESIDENT").as_deref() == Ok("1"));
    let mut resident_guard = if resident {
        let state = crate::api::AppState {
            config: std::sync::Arc::new(config.clone()),
            db: db.clone(),
            scheduler: crate::scheduler::Scheduler::new(db.clone(), config.job_lease),
            storage: registry.clone(),
        };
        crate::youdub_control_v1::start_resident(&state, runtime, Some(&provider)).await?;
        // Do not turn legitimate GPU memory admission waits into failed jobs.
        let warmup_seconds = if provider == "moss-tts" { 1_800 } else { 180 };
        let deadline = tokio::time::Instant::now() + Duration::from_secs(warmup_seconds);
        let mut loading_sample=None;
        loop {
            active_lease(db, job).await?;
            if crate::youdub_control_v1::resident_ready_for_provider(runtime, &provider).await {
                break;
            }
            if let Some(error) = crate::youdub_control_v1::resident_startup_error(runtime, bridge).await? {
                return Err(error);
            }
            if tokio::time::Instant::now() >= deadline {
                return Err(AppError::Unavailable(
                    "YouDub resident startup timeout".into(),
                ));
            }
            save_poll_progress(db, job, &json!({"current_stage":"loading_model"}), &mut loading_sample).await?;
            tokio::time::sleep(Duration::from_secs(2)).await;
        }
        Some(ResidentGuard::capture(runtime, bridge)?)
    } else {
        if mode == "--run"
            && fs::symlink_metadata(runtime.join("voxcpm-resident.sock"))
                .await
                .is_ok()
        {
            return Err(AppError::Conflict(
                "resident YouDub socket exists; refuse competing on-demand model".into(),
            ));
        }
        None
    };
    let log = tempfile::tempfile_in(runtime)?;
    let mut command = Command::new(python);
    command
        .arg(bridge)
        .args(bridge_args(mode, id))
        .env("VIDEOROLL_YOUDUB_RUNTIME", runtime)
        .env("MOSS_TTS_MODEL_DIR", moss_model_dir())
        .env("MOSS_TTS_CODEC_DIR", moss_codec_dir())
        .env("VIDEOROLL_YOUDUB_STATUS_PROTOCOL", "2")
        .env(
            "VIDEOROLL_YOUDUB_RESIDENT",
            if resident { "1" } else { "0" },
        )
        .stdin(Stdio::null())
        .stdout(Stdio::from(log.try_clone()?))
        .stderr(Stdio::from(log.try_clone()?))
        .kill_on_drop(true)
        .process_group(0);
    active_lease(db, job).await?;
    let mut child = command.spawn()?;
    let mut group = OwnedGroup(child.id());
    if let Some(guard) = resident_guard.as_mut() {
        guard.armed = true;
    }
    let mut tick = tokio::time::interval(Duration::from_secs(10));
    tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    let mut last_sample = None;
    let outcome = loop {
        tokio::select! {
            exited=child.wait()=>{let result=exited?;group.0=None;break Ok(result);}
            _=tick.tick()=>{
                if let Err(e)=active_lease(db,job).await{break Err(e);}
                match tokio::time::timeout(Duration::from_secs(4),self::command(config,runtime,&bridge_args("--status",id))).await{
                    Ok(Ok(value))=>{
                        if let Err(e)=save_poll_progress(db,job,&value,&mut last_sample).await{break Err(e);}
                    },
                    _=>{tracing::debug!(job_id=%job.id,"YouDub status sample temporarily unavailable");}
                }
            }
        }
    };
    let exit = match outcome {
        Ok(v) => v,
        Err(error) => {
            // Kill only the group we created, then wait before releasing the
            // GPU lock. Lease loss never authorizes an external replay.
            drop(group);
            let _ = child.wait().await;
            if let Some(guard) = resident_guard.as_mut() {
                guard.stop();
                guard.wait_stopped().await?;
            }
            // The owned runner has exited. Reconcile only its exact native
            // task; a later worker can resume the completed upstream stages.
            let _ = tokio::time::timeout(
                Duration::from_secs(10),
                self::command(config, runtime, &bridge_args("--interrupt", id)),
            )
            .await;
            return Err(error);
        }
    };
    if !exit.success() {
        // The child writes stdout/stderr to an owned anonymous file. Read
        // only a bounded tail after it exits, never an unbounded inference log.
        use std::io::{Read, Seek, SeekFrom};
        let mut log = log;
        let mut bytes = Vec::new();
        let end = log.metadata()?.len();
        log.seek(SeekFrom::Start(end.saturating_sub(8192)))?;
        log.take(8192).read_to_end(&mut bytes)?;
        let tail = String::from_utf8_lossy(&bytes);
        let typed_gpu = exit.code() == Some(46) && typed_cuda_error(&tail, None);
        if typed_gpu {
            tracing::warn!(job_id=%job.id,native_id=%id,detail=%tail,"YouDub CUDA temporarily unavailable");
            return Err(AppError::Unavailable("cuda_gpu_not_ready".into()));
        }
        if exit.code() == Some(45) && tail.lines().last() == Some("VIDEOROLL_YOUDUB_SQLITE_BUSY") {
            return Err(AppError::Unavailable("youdub_sqlite_busy".into()));
        }
        tracing::error!(job_id=%job.id,native_id=%id,detail=%tail,"YouDub runner failed");
        // A full traceback includes task-specific paths and would defeat
        // the existing repeated-error fingerprint. Keep it in the journal;
        // use the final exception line as the business error.
        let detail: String = tail.lines().rev().find(|s| !s.trim().is_empty())
            .unwrap_or("no child diagnostics").chars().take(500).collect();
        return Err(AppError::Unavailable(format!(
            "YouDub runner exited with {exit}: {detail}"
        )));
    }
    if let Some(guard) = resident_guard.as_mut() {
        guard.armed = false;
    }
    active_lease(db, job).await?;
    self::command(config, runtime, &bridge_args("--status", id)).await
}
/// Only an explicit operator selection switches new jobs. Existing pins
/// keep their original backend so retries cannot replace historical P2.
pub(crate) fn echo_selected() -> bool {
    std::env::var("VIDEOROLL_V2_DUBBING_BACKEND").as_deref() == Ok("index-echo")
}
pub fn configured(config: &Config) -> bool {
    echo_selected() || (config.youdub_bridge.is_some() && config.youdub_python.is_some())
}
fn echo_path(name: &str) -> AppResult<PathBuf> {
    let p = std::env::var_os(name)
        .map(PathBuf::from)
        .ok_or_else(|| AppError::Unavailable(format!("{name} missing")))?;
    if !p.is_absolute() {
        return Err(AppError::Invalid(format!("{name} must be absolute")));
    }
    Ok(p)
}
pub(crate) fn echo_url() -> AppResult<String> {
    let raw = std::env::var("VIDEOROLL_V2_INDEX_ECHO_URL")
        .unwrap_or_else(|_| "http://127.0.0.1:8094".into());
    let u = reqwest::Url::parse(&raw)
        .map_err(|_| AppError::Invalid("Index-Echo URL invalid".into()))?;
    if u.scheme() != "http"
        || u.host_str() != Some("127.0.0.1")
        || !u.username().is_empty()
        || u.password().is_some()
        || u.query().is_some()
        || u.fragment().is_some()
        || u.path() != "/"
    {
        return Err(AppError::Invalid(
            "Index-Echo service must be a loopback HTTP origin".into(),
        ));
    }
    Ok(u.as_str().trim_end_matches('/').to_owned())
}
async fn echo_sha(path: &Path) -> AppResult<String> {
    use sha2::{Digest, Sha256};
    use tokio::io::AsyncReadExt;
    let mut f = fs::File::open(path).await?;
    let mut h = Sha256::new();
    let mut buf = vec![0u8; 1024 * 1024];
    loop {
        let n = f.read(&mut buf).await?;
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    Ok(hex::encode(h.finalize()))
}
fn validate_echo_manifest(rows: &Value, duration: f64) -> AppResult<()> {
    let rows = rows.as_array().filter(|v| !v.is_empty()).ok_or_else(|| {
        AppError::Unavailable("Index-Echo returned no translated segments".into())
    })?;
    let mut previous = 0.;
    for row in rows {
        let start = row["start"].as_f64().unwrap_or(-1.);
        let end = row["end"].as_f64().unwrap_or(-1.);
        if !start.is_finite()
            || !end.is_finite()
            || start < 0.
            || start + 0.02 < previous
            || end <= start
            || end > duration + 0.5
            || row["text"].as_str().is_none_or(|s| s.trim().is_empty())
        {
            return Err(AppError::Unavailable(
                "Index-Echo segment missing translation or has invalid timing".into(),
            ));
        }
        previous = end;
    }
    Ok(())
}
fn echo_duration(info: &Value) -> AppResult<f64> {
    let duration = info["format"]["duration"]
        .as_str()
        .and_then(|s| s.parse::<f64>().ok())
        .filter(|d| d.is_finite() && *d > 0.)
        .ok_or_else(|| AppError::Unavailable("Index-Echo media duration invalid".into()))?;
    if !info["streams"].as_array().is_some_and(|s| {
        s.iter().any(|v| v["codec_type"] == "audio") && s.iter().any(|v| v["codec_type"] == "video")
    }) {
        return Err(AppError::Unavailable(
            "Index-Echo requires video and audio streams".into(),
        ));
    }
    Ok(duration)
}
async fn validate_echo_output(
    config: &Config,
    output: &Path,
    manifest: &Path,
    duration: f64,
) -> AppResult<()> {
    let actual = echo_duration(&probe_video(&config.ffprobe_binary, output).await?)?;
    if (actual - duration).abs() > 1.0 {
        return Err(AppError::Unavailable(
            "Index-Echo output duration differs from source".into(),
        ));
    }
    let bytes = fs::metadata(manifest).await?.len();
    if bytes > 32 * 1024 * 1024 {
        return Err(AppError::Invalid(
            "Index-Echo manifest exceeds limit".into(),
        ));
    }
    let rows: Value = serde_json::from_slice(&fs::read(manifest).await?)
        .map_err(|_| AppError::Unavailable("Index-Echo manifest invalid".into()))?;
    validate_echo_manifest(&rows, duration)
}
/// Conservative, inspectable screening against the translated P1 timeline.
/// This detects gross omissions, not semantic equivalence.
fn reference_quality(rows: &Value, cues: &[crate::subtitles::SubtitleCue]) -> Value {
    let Some(segments) = rows.as_array().filter(|v| !v.is_empty()) else {
        return json!({"status":"needs_review","reason":"missing_segment_transcripts"});
    };
    let mut issues = Vec::new();
    let han = |s: &str| {
        s.chars()
            .filter(|c| matches!(*c, '\u{3400}'..='\u{9fff}'))
            .count()
    };
    let words = |s: &str| {
        s.split(|c: char| !c.is_ascii_alphanumeric())
            .filter(|w| w.len() > 2)
            .map(str::to_ascii_lowercase)
            .collect::<Vec<_>>()
    };
    let mut ref_chars = 0usize;
    let mut covered_chars = 0f64;
    let mut target_chars = 0usize;
    for row in segments {
        let start = row["start"].as_f64().unwrap_or(-1.) * 1000.;
        let end = row["end"].as_f64().unwrap_or(-1.) * 1000.;
        let source = row["src"].as_str().unwrap_or("");
        let target = row["text"].as_str().unwrap_or("");
        if start < 0. || end <= start || source.trim().is_empty() || target.trim().is_empty() {
            issues.push(json!({"start_ms":start,"reason":"invalid_transcript"}));
            continue;
        }
        target_chars += han(target);
        let mut expected = 0.;
        let mut reference_words = Vec::new();
        for c in cues {
            let overlap = (end.min(c.end_ms as f64) - start.max(c.start_ms as f64)).max(0.);
            let duration = (c.end_ms - c.start_ms).max(1) as f64;
            if overlap > 0. {
                expected += han(&c.text) as f64 * overlap / duration;
                if overlap / duration >= 0.75 {
                    for line in c.text.lines().filter(|s| han(s) == 0) {
                        reference_words.extend(words(line));
                    }
                }
            }
        }
        if expected >= 14. && (han(target) as f64) < expected * 0.5 {
            issues.push(json!({"start_ms":start,"reason":"short_translation","reference_chars":expected.round(),"translated_chars":han(target)}));
        }
        let observed = words(source);
        if reference_words.len() >= 8 && observed.len() >= 3 {
            let hits = reference_words
                .iter()
                .filter(|w| observed.contains(w))
                .count();
            if (hits as f64) < reference_words.len() as f64 * 0.45 {
                issues.push(json!({"start_ms":start,"reason":"source_transcript_mismatch","matched_words":hits,"reference_words":reference_words.len()}));
            }
        }
    }
    for cue in cues {
        let count = han(&cue.text);
        ref_chars += count;
        let overlap: f64 = segments
            .iter()
            .map(|r| {
                let s = r["start"].as_f64().unwrap_or(-1.) * 1000.;
                let e = r["end"].as_f64().unwrap_or(-1.) * 1000.;
                (e.min(cue.end_ms as f64) - s.max(cue.start_ms as f64)).max(0.)
            })
            .sum();
        let ratio = (overlap / (cue.end_ms - cue.start_ms).max(1) as f64).clamp(0., 1.);
        covered_chars += count as f64 * ratio;
        if count >= 8 && ratio < 0.4 {
            issues.push(json!({"start_ms":cue.start_ms,"reason":"uncovered_subtitle_cue"}));
        }
    }
    let coverage = if ref_chars > 0 {
        covered_chars / ref_chars as f64
    } else {
        0.
    };
    if ref_chars == 0 || coverage < 0.85 || (target_chars as f64) < ref_chars as f64 * 0.55 {
        issues.push(json!({"reason":"insufficient_global_coverage"}));
    }
    let count = issues.len();
    issues.truncate(30);
    json!({"status":if count==0{"passed"}else{"needs_review"},"method":"timeline_lexical_v1","issues":issues,"issue_count":count,"reference_chars":ref_chars,"translated_chars":target_chars,"coverage":coverage})
}
/// Apply at both initial archive assembly and deferred append admission.
pub(crate) async fn p2_quality_allowed(
    db: &Database,
    registry: &AssetRegistry,
    task: Uuid,
    dub: Uuid,
) -> AppResult<bool> {
    let row:Option<Value>=sqlx::query_scalar("SELECT result FROM vr2_jobs WHERE id=$1 AND task_id=$2 AND stage='dubbing' AND state='succeeded'").bind(dub).bind(task).fetch_optional(&db.pool).await?.flatten();
    let Some(result) = row else { return Ok(false) };
    if result["engine"] != "index-echo" {
        return Ok(true);
    }
    let mut report = json!({"status":"needs_review","reason":"reference_subtitle_missing"});
    if let Some(key) = latest_asset_key(db, task, "subtitle_srt").await? {
        if !crate::storage::task_asset_key(task, &key) {
            return Ok(false);
        }
        let path = registry.resolve_existing(&key).await?;
        if fs::metadata(&path).await?.len() <= 16 * 1024 * 1024 {
            let text = fs::read_to_string(&path).await?;
            let cues = crate::subtitles::parse_srt(&text)?;
            report = reference_quality(&result["quality_segments"], &cues);
            report["reference_srt_key"] = json!(key);
            report["reference_sha256"] = json!(registry.sha256(&key).await?.0);
        }
    }
    let passed = report["status"] == "passed";
    sqlx::query("UPDATE vr2_jobs SET result=COALESCE(result,'{}'::jsonb)||$3::jsonb,updated_at=now() WHERE id=$1 AND task_id=$2 AND state='succeeded'").bind(dub).bind(task).bind(json!({"quality_review":report})).execute(&db.pool).await?;
    Ok(passed)
}
pub(crate) fn echo_model_revision(model: &str) -> Option<&'static str> {
    match model {
        "2B" => Some("b06ca93bc5643fbf98b6d4cd3e63e67cf403eeea"),
        "9B" => Some("71baf9657268d85049409c857c4a977196ec8bfd"),
        _ => None,
    }
}
fn echo_selected_revision(
    path: &Path,
    bootstrap: impl FnOnce() -> AppResult<String>,
) -> AppResult<String> {
    match std::fs::read_to_string(path) {
        Ok(model) => echo_model_revision(model.trim())
            .map(str::to_owned)
            .ok_or_else(|| AppError::Invalid("invalid Index-Echo model selection".into())),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => bootstrap(),
        Err(e) => Err(e.into()),
    }
}
pub(crate) fn echo_revision() -> AppResult<String> {
    let path = echo_path("VIDEOROLL_V2_INDEX_ECHO_RUNTIME")?.join("model-selection");
    echo_selected_revision(&path, || {
        std::env::var("VIDEOROLL_V2_INDEX_ECHO_MODEL_REVISION")
            .map_err(|_| AppError::Unavailable("Index-Echo model revision missing".into()))
    })
}
pub(crate) fn echo_installed() -> bool {
    [
        "VIDEOROLL_V2_INDEX_ECHO_PYTHON",
        "VIDEOROLL_V2_INDEX_ECHO_SCRIPT",
        "VIDEOROLL_V2_INDEX_ECHO_UPSTREAM",
    ]
    .iter()
    .all(|name| echo_path(name).is_ok_and(|p| p.exists()))
        && echo_path("VIDEOROLL_V2_INDEX_ECHO_RUNTIME").is_ok()
        && echo_revision().is_ok_and(|s| !s.trim().is_empty())
}
pub(crate) async fn echo_health() -> Option<Value> {
    let origin = echo_url().ok()?;
    let client = reqwest::Client::builder()
        .redirect(reqwest::redirect::Policy::none())
        .timeout(Duration::from_secs(3))
        .build()
        .ok()?;
    let response = client
        .get(format!("{origin}/healthz"))
        .send()
        .await
        .ok()?
        .error_for_status()
        .ok()?;
    let revision = echo_revision().ok()?;
    let value = response.json::<Value>().await.ok()?;
    (value["ok"] == true
        && value["model_revision"] == revision
        && value["langs"]
            .as_array()
            .is_some_and(|a| a.iter().any(|lang| lang == "zh")))
    .then_some(value)
}
pub(crate) async fn echo_healthy() -> bool {
    echo_health().await.is_some()
}
async fn run_echo(
    config: &Config,
    db: &Database,
    job: &WorkItem,
    runtime: &Path,
    id: &str,
    video: &Path,
    source_info: &Value,
    source_pin: &Value,
    registry: &AssetRegistry,
) -> AppResult<Value> {
    let python = echo_path("VIDEOROLL_V2_INDEX_ECHO_PYTHON")?;
    let script = echo_path("VIDEOROLL_V2_INDEX_ECHO_SCRIPT")?;
    let upstream = echo_path("VIDEOROLL_V2_INDEX_ECHO_UPSTREAM")?;
    let revision = source_pin["model_revision"]
        .as_str()
        .ok_or_else(|| AppError::Invalid("Index-Echo model revision missing".into()))?;
    let origin = echo_url()?;
    let duration = echo_duration(source_info)?;
    let work = runtime.join(id);
    fs::create_dir_all(&work).await?;
    if fs::canonicalize(&work).await?.parent() != Some(fs::canonicalize(runtime).await?.as_path()) {
        return Err(AppError::Invalid(
            "Index-Echo work path escaped runtime".into(),
        ));
    }
    let output = work.join("output.mp4");
    let manifest = work.join("output.segments.json");
    let receipt = work.join("completed.json");
    if fs::try_exists(&receipt).await? {
        let bytes = fs::read(&receipt).await?;
        let proof: Value = serde_json::from_slice(&bytes)
            .map_err(|_| AppError::Conflict("Index-Echo completion receipt invalid".into()))?;
        validate_echo_output(config, &output, &manifest, duration).await?;
        if proof["sha256"] != echo_sha(&output).await?
            || proof["manifest_sha256"] != echo_sha(&manifest).await?
        {
            return Err(AppError::Conflict(
                "Index-Echo cached output checksum differs".into(),
            ));
        }
        return Ok(
            json!({"status":"succeeded","output_video":output,"quality_segments":serde_json::from_slice::<Value>(&fs::read(&manifest).await?).map_err(|_|AppError::Invalid("Index-Echo manifest invalid".into()))?}),
        );
    }
    // Require a live model service. Never silently fall back to YouDub.
    save_progress(
        db,
        job,
        &json!({"engine":"index-echo","current_stage":"preparing","stages":[]}),
    )
    .await?;
    if echo_revision()? != revision {
        return Err(AppError::Conflict("Index-Echo task is pinned to a different model; select the original model before retrying".into()));
    }
    let health = echo_health()
        .await
        .ok_or_else(|| AppError::Unavailable("Index-Echo service not ready".into()))?;
    if health["quality_protocol"] != 2 {
        return Err(AppError::Unavailable(
            "Index-Echo quality protocol v2 not loaded".into(),
        ));
    }
    let attempt = tempfile::Builder::new()
        .prefix("attempt-")
        .tempdir_in(&work)?;
    let candidate = attempt.path().join("output.mp4");
    let segments = attempt.path().join("output.segments.json");
    // Retain attempt logs outside the temporary media directory. Failed
    // subprocess output must survive retries and successful media cleanup.
    let logs = runtime.join(".videoroll-logs").join(job.id.to_string());
    fs::create_dir_all(&logs).await?;
    use std::os::unix::fs::OpenOptionsExt;
    let log_path = logs.join(format!("attempt-{}-{}.log", job.attempts, job.lease_token));
    let log = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .create_new(true)
        .mode(0o640)
        .open(&log_path)?;
    let mut paths = vec![
        python
            .parent()
            .ok_or_else(|| AppError::Invalid("Index-Echo Python parent missing".into()))?
            .to_path_buf(),
    ];
    if let Some(path) = std::env::var_os("PATH") {
        paths.extend(std::env::split_paths(&path));
    }
    let path = std::env::join_paths(paths)
        .map_err(|_| AppError::Invalid("Index-Echo PATH invalid".into()))?;
    let mut command = Command::new(python);
    command
        .arg("-u")
        .arg(script)
        .arg("--upstream")
        .arg(upstream)
        .arg("--checkpoint-dir")
        .arg(work.join("segments"))
        .arg("--revision")
        .arg(revision)
        .arg("--quality-v2")
        .arg("--job-attempt")
        .arg(job.attempts.to_string())
        .arg(video)
        .args([
            "--lang",
            "zh",
            "--s2st-url",
            &origin,
            "--workers",
            "1",
            "--vad",
            "silero",
            "--srt",
            "--output",
        ])
        .arg(&candidate)
        .env("PATH", path)
        .env("TMPDIR", attempt.path())
        .env("CUDA_VISIBLE_DEVICES", "")
        .stdin(Stdio::null())
        .stdout(Stdio::from(log.try_clone()?))
        .stderr(Stdio::from(log.try_clone()?))
        .kill_on_drop(true)
        .process_group(0);
    if let Some(key) = source_pin["reference_srt_key"].as_str() {
        if registry.sha256(key).await?.0
            != source_pin["reference_srt_sha256"].as_str().unwrap_or("")
        {
            return Err(AppError::Conflict(
                "Index-Echo sentence reference changed".into(),
            ));
        }
        command
            .arg("--reference-srt")
            .arg(registry.resolve_existing(key).await?);
    }
    active_lease(db, job).await?;
    let mut child = command.spawn()?;
    let mut group = OwnedGroup(child.id());
    let limit = Duration::from_secs((duration * 30.).clamp(1800., 86400.) as u64);
    let deadline = tokio::time::Instant::now() + limit;
    let mut tick = tokio::time::interval(Duration::from_secs(10));
    tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    let mut last_sample=None;
    let outcome = loop {
        tokio::select! {
            exited=child.wait()=>{let result=exited?;group.0=None;break Ok(result)}
            _=tick.tick()=>{
                if tokio::time::Instant::now()>deadline{break Err(AppError::Unavailable("Index-Echo dubbing deadline exceeded".into()))}
                if let Err(e)=active_lease(db,job).await{break Err(e)}
                let progress=echo_log_progress(&log)?;
                if let Err(e)=save_poll_progress(db,job,&progress,&mut last_sample).await{break Err(e)}
            }
        }
    };
    let exit = match outcome {
        Ok(v) => v,
        Err(e) => {
            drop(group);
            let _ = child.wait().await;
            return Err(e);
        }
    };
    if !exit.success() {
        let category = echo_failure_category(&log)?;
        tracing::warn!(job_id=%job.id,attempt=job.attempts,category=%category,log_path=%log_path.display(),"Index-Echo client failed; retained attempt log");
        return Err(AppError::Unavailable(format!(
            "Index-Echo client exited with {exit}; {category}; attempt {}",
            job.attempts
        )));
    }
    // Upstream intentionally retains source audio on a failed segment.
    // That is NOT a successful P2. Reject partial/text-only and missing
    // separation rather than accidentally publishing the original voice.
    let size = log.metadata()?.len();
    if size > 32 * 1024 * 1024 {
        return Err(AppError::Unavailable(
            "Index-Echo log exceeds validation limit".into(),
        ));
    }
    use std::io::{Read, Seek, SeekFrom};
    let mut scan = log.try_clone()?;
    scan.seek(SeekFrom::Start(0))?;
    let mut raw = Vec::new();
    scan.read_to_end(&mut raw)?;
    let text = String::from_utf8_lossy(&raw);
    if echo_log_failed(&text) {
        return Err(AppError::Unavailable(
            "Index-Echo reported incomplete dubbing or vocal separation".into(),
        ));
    }
    validate_echo_output(config, &candidate, &segments, duration).await?;
    active_lease(db, job).await?;
    fs::File::open(&candidate).await?.sync_all().await?;
    fs::File::open(&segments).await?.sync_all().await?;
    fs::rename(&candidate, &output).await?;
    fs::rename(&segments, &manifest).await?;
    let proof =
        json!({"sha256":echo_sha(&output).await?,"manifest_sha256":echo_sha(&manifest).await?});
    let tmp = receipt.with_extension(format!("{}.partial", Uuid::new_v4()));
    fs::write(
        &tmp,
        serde_json::to_vec(&proof)
            .map_err(|_| AppError::Invalid("Index-Echo receipt encode failed".into()))?,
    )
    .await?;
    fs::File::open(&tmp).await?.sync_all().await?;
    fs::rename(&tmp, &receipt).await?;
    Ok(
        json!({"status":"succeeded","output_video":output,"quality_segments":serde_json::from_slice::<Value>(&fs::read(&manifest).await?).map_err(|_|AppError::Invalid("Index-Echo manifest invalid".into()))?}),
    )
}
fn echo_failure_category(log: &std::fs::File) -> AppResult<&'static str> {
    use std::os::unix::fs::FileExt;
    let size = log.metadata()?.len();
    let mut buf = vec![0; size.min(65536) as usize];
    let offset = size.saturating_sub(buf.len() as u64);
    let n = log.read_at(&mut buf, offset)?;
    buf.truncate(n);
    let text = String::from_utf8_lossy(&buf);
    for (marker, label) in [
        ("VIDEOROLL_ECHO_ERROR token_limit", "token_limit"),
        (
            "VIDEOROLL_ECHO_ERROR alignment_overflow",
            "alignment_overflow",
        ),
        (
            "VIDEOROLL_ECHO_ERROR separation_failed",
            "separation_failed",
        ),
        (
            "VIDEOROLL_ECHO_ERROR segment_validation",
            "segment_validation",
        ),
    ] {
        if text.contains(marker) {
            return Ok(label);
        }
    }
    Ok("pipeline_failed")
}
fn echo_log_failed(text: &str) -> bool {
    [
        "FAILED,",
        "fell back to original voice",
        "text-only response",
        "vocal separation unavailable",
    ]
    .iter()
    .any(|s| text.contains(s))
}
fn echo_log_progress(log: &std::fs::File) -> AppResult<Value> {
    // pread avoids moving the child's shared output file offset.
    use std::os::unix::fs::FileExt;
    let size = log.metadata()?.len();
    let mut buf = vec![0u8; size.min(65536) as usize];
    let offset = size.saturating_sub(buf.len() as u64);
    let n = log.read_at(&mut buf, offset)?;
    buf.truncate(n);
    let text = String::from_utf8_lossy(&buf);
    let mut phase = "preparing";
    let mut progress = 5.;
    let mut completed = None;
    let mut total_segments = None;
    for line in text.lines() {
        if line.starts_with("[5/6]") {
            phase = "merge_audio";
            progress = 85.;
        } else if line.starts_with("[6/6]") {
            phase = "merge_video";
            progress = 99.;
        } else if let Some(v) = line
            .trim_start()
            .strip_prefix('[')
            .and_then(|s| s.split_once(']'))
            .map(|(a, _)| a)
            && let Some((a, b)) = v.split_once('/')
            && let (Ok(i), Ok(total)) = (a.parse::<f64>(), b.parse::<f64>())
            && total > 0.
            && i <= total
            && line.starts_with("      [")
        {
            phase = "tts";
            progress = 10. + 70. * i / total;
            completed = Some(i as i32);
            total_segments = Some(total as i32);
        }
    }
    Ok(
        json!({"engine":"index-echo","current_stage":phase,"segments_completed":completed,"segments_total":total_segments,"stages":[{"name":phase,"status":"running","progress":progress}]}),
    )
}
// P1's display SRT can contain both languages or readability splits.
// Use the canonical translated timeline, retaining its original timing.
fn translated_tts_srt(snapshot: &Value) -> AppResult<String> {
    let mut cues: Vec<crate::subtitles::SubtitleCue> =
        serde_json::from_value(snapshot["translated"].clone()).map_err(|_| {
            AppError::Conflict("YouDub requires the canonical translated subtitle timeline".into())
        })?;
    if cues.is_empty() {
        return Err(AppError::Conflict(
            "translated subtitle timeline is empty".into(),
        ));
    }
    for cue in &mut cues {
        cue.secondary_text = None;
    }
    crate::subtitles::to_srt(&cues)
}
pub async fn process(
    config: &Config,
    db: &Database,
    registry: &AssetRegistry,
    job: &WorkItem,
) -> AppResult<Value> {
    if !auto_enabled(db, job).await? {
        return Ok(json!({"skipped":"automatic P2 dubbing is disabled"}));
    }
    let no_speech:Option<Value>=sqlx::query_scalar(
        "SELECT result FROM vr2_jobs WHERE workflow_id=$1 AND stage='subtitle' AND state='succeeded'"
    ).bind(job.workflow_id).fetch_optional(&db.pool).await?.flatten();
    if no_speech
        .as_ref()
        .and_then(|v| v.get("no_speech"))
        .and_then(Value::as_bool)
        == Some(true)
    {
        return Ok(json!({"skipped":"no credible speech: P2 was not generated"}));
    }
    let legacy_id = Uuid::new_v5(
        &Uuid::NAMESPACE_OID,
        format!("VideoRoll-v2-YouDub:{}", job.workflow_id).as_bytes(),
    );
    let echo_id = Uuid::new_v5(
        &Uuid::NAMESPACE_OID,
        format!("VideoRoll-v2-IndexEcho:{}", job.workflow_id).as_bytes(),
    );
    let echo_root = std::env::var_os("VIDEOROLL_V2_INDEX_ECHO_RUNTIME").map(PathBuf::from);
    let old_pinned = match config.youdub_runtime.as_ref() {
        Some(p) => {
            fs::try_exists(
                p.join(".videoroll-source-pins")
                    .join(format!("{legacy_id}.json")),
            )
            .await?
        }
        None => false,
    };
    let echo_pinned = match echo_root.as_ref() {
        Some(p) => {
            fs::try_exists(
                p.join(".videoroll-source-pins")
                    .join(format!("{echo_id}.json")),
            )
            .await?
        }
        None => false,
    };
    if old_pinned && echo_pinned {
        return Err(AppError::Conflict("multiple dubbing backend pins".into()));
    }
    let echo = echo_pinned || (!old_pinned && echo_selected());
    if echo && !echo_selected() {
        return Err(AppError::Conflict("Index-Echo is disabled; create a new YouDub job from the original video and translated subtitles".into()));
    }
    let runtime = if echo {
        echo_root.as_deref()
    } else {
        config.youdub_runtime.as_deref()
    }
    .ok_or_else(|| AppError::Unavailable("selected dubbing runtime is not configured".into()))?;
    ensure_isolated_runtime(runtime)?;
    if echo && config.youdub_runtime.as_deref() == Some(runtime) {
        return Err(AppError::Invalid(
            "Index-Echo and YouDub runtime must be separate".into(),
        ));
    }
    let video_only:bool=sqlx::query_scalar("SELECT COALESCE(configuration->'parallel_echo'='true'::jsonb,false) FROM vr2_workflows WHERE id=$1").bind(job.workflow_id).fetch_one(&db.pool).await?;
    if video_only && !echo {
        return Err(AppError::Conflict(
            "video-only dubbing requires Index-Echo".into(),
        ));
    }
    // Empty SRT identity explicitly denotes video-only Index-Echo evidence.
    // Older YouDub and nonparallel Index-Echo receipts retain their exact SRT pin.
    let srt_key = if video_only {
        String::new()
    } else {
        latest_asset_key(db, job.task_id, "subtitle_srt")
            .await?
            .ok_or_else(|| AppError::NotFound("P2 requires translated subtitle_srt".into()))?
    };
    if !video_only {
        let completed_srt:Option<String>=sqlx::query_scalar("SELECT result->>'srt_key' FROM vr2_jobs WHERE workflow_id=$1 AND stage='subtitle' AND state='succeeded'").bind(job.workflow_id).fetch_optional(&db.pool).await?.flatten();
        if completed_srt.as_ref().is_some_and(|key| key != &srt_key) {
            return Err(AppError::Conflict("completed subtitle result differs from latest subtitle asset; restart dubbing with current subtitles".into()));
        }
    }
    let video_key = latest_asset_key(db, job.task_id, "video_raw")
        .await?
        .ok_or_else(|| AppError::NotFound("P2 requires original video_raw".into()))?;
    let srt = if video_only {
        None
    } else {
        Some(registry.resolve_existing(&srt_key).await?)
    };
    let video = registry.resolve_existing(&video_key).await?;
    let video_info = probe_video(&config.ffprobe_binary, &video).await?;
    if video_info.get("streams").is_none()
        || (if let Some(path) = &srt {
            fs::metadata(path).await?.len() < 10
        } else {
            false
        })
    {
        return Err(AppError::Unavailable(
            "P2 source media or subtitles are invalid".into(),
        ));
    }
    let native_id = if echo { echo_id } else { legacy_id };
    let id = native_id.to_string();
    let prior_pin = runtime
        .join(".videoroll-source-pins")
        .join(format!("{id}.json"));
    let previous = match fs::read(&prior_pin).await {
        Ok(bytes) => Some(
            serde_json::from_slice::<Value>(&bytes)
                .map_err(|_| AppError::Conflict("dubbing pin invalid".into()))?,
        ),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => None,
        Err(e) => return Err(e.into()),
    };
    let local_profile: Option<super::ffmpeg::RenderProfile> = if echo {
        None
    } else if let Some(p) = previous.as_ref() {
        p.get("local_render_profile")
            .map(|v| {
                serde_json::from_value(v.clone())
                    .map_err(|_| AppError::Conflict("invalid pinned P2 render profile".into()))
            })
            .transpose()?
    } else {
        // Even when P1 is rendered remotely, its completed asset is local
        // shared storage. P2 only needs a local stream-copy continuation.
        Some(super::ffmpeg::profile(db, job).await?)
    };
    let font_scale = if let Some(p) = previous.as_ref() {
        p["local_font_scale"].as_u64().unwrap_or(100) as u32
    } else if local_profile.is_some() {
        super::asr::settings(db, job)
            .await?
            .primary_font_scale_percent
    } else {
        100
    };
    let ext = if local_profile
        .as_ref()
        .is_some_and(|p| !p.burn_in && p.soft_sub)
    {
        "mkv"
    } else {
        "mp4"
    };
    let dest_key = format!("v2/dubbing/{}/{}.{ext}", job.task_id, job.id);
    let dest = registry.resolve_existing(&dest_key).await?;
    let existing=sqlx::query("SELECT source_video_key,source_srt_key,output_video_key,model_job_id FROM vr2_dubbing_runs WHERE job_id=$1")
        .bind(job.id).fetch_optional(&db.pool).await?;
    use sqlx::Row;
    let mut source_pin = json!({
        "schema":1,"native_id":native_id,"video_key":video_key,"srt_key":srt_key,
        "video_sha256":registry.sha256(&video_key).await?.0,
        "srt_sha256":if video_only{Value::Null}else{json!(registry.sha256(&srt_key).await?.0)}
    });
    if let Some(p) = &local_profile {
        source_pin["local_render_profile"] = json!(p);
        source_pin["local_font_scale"] = json!(font_scale);
    }
    let pin_dir = runtime.join(".videoroll-source-pins");
    let pin = pin_dir.join(format!("{id}.json"));
    if echo {
        // An existing source pin is authoritative for replay, including
        // after a global model switch. A cached receipt may be reused
        // without loading its original model; new inference may not.
        let revision = match fs::read(&pin).await {
            Ok(bytes) => {
                let previous: Value = serde_json::from_slice(&bytes)
                    .map_err(|_| AppError::Conflict("Index-Echo source pin is invalid".into()))?;
                previous["model_revision"]
                    .as_str()
                    .filter(|v| {
                        echo_model_revision("2B") == Some(*v)
                            || echo_model_revision("9B") == Some(*v)
                    })
                    .ok_or_else(|| {
                        AppError::Conflict("Index-Echo pinned revision is invalid".into())
                    })?
                    .to_owned()
            }
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => echo_revision()?,
            Err(e) => return Err(e.into()),
        };
        if revision.trim().is_empty() {
            return Err(AppError::Invalid("Index-Echo model revision empty".into()));
        }
        source_pin["engine"] = json!("index-echo");
        source_pin["model_revision"] = json!(revision);
        source_pin["script_sha256"] =
            json!(echo_sha(&echo_path("VIDEOROLL_V2_INDEX_ECHO_SCRIPT")?).await?);
        let upstream = echo_path("VIDEOROLL_V2_INDEX_ECHO_UPSTREAM")?;
        let mut hashes = serde_json::Map::new();
        for rel in [
            "dub_video.py",
            "index_dub/s2st.py",
            "index_dub/media.py",
            "index_dub/separate.py",
            "index_dub/segment.py",
            "index_dub/timeline.py",
            "index_dub/subtitles.py",
        ] {
            hashes.insert(rel.into(), json!(echo_sha(&upstream.join(rel)).await?));
        }
        source_pin["upstream_sha256"] = Value::Object(hashes);
        source_pin["target"] = json!("zh");
        source_pin["quality_protocol"] = json!(2);
        // Choose an already completed subtitle reference once. Never wait
        // for P1 before starting inference or change boundaries on retry.
        let reference=match fs::read(&pin).await {
            Ok(bytes)=>serde_json::from_slice::<Value>(&bytes).map_err(|_|AppError::Conflict("Index-Echo source pin invalid".into()))?["reference_srt_key"].as_str().map(str::to_owned),
            Err(e) if e.kind()==std::io::ErrorKind::NotFound=>latest_asset_key(db,job.task_id,"subtitle_srt").await?,
            Err(e)=>return Err(e.into())
        };
        if let Some(key) = reference {
            if !crate::storage::task_asset_key(job.task_id, &key) {
                return Err(AppError::Conflict(
                    "sentence reference belongs to another task".into(),
                ));
            }
            source_pin["reference_srt_sha256"] = json!(registry.sha256(&key).await?.0);
            source_pin["reference_srt_key"] = json!(key);
        }
    }
    // New native jobs synthesize the primary translation only. Preserve
    // prior pins exactly so old interrupted tasks remain safely resumable.
    let mut tts_srt = None;
    if !echo {
        let prior = match fs::read(&pin).await {
            Ok(bytes) => Some(
                serde_json::from_slice::<Value>(&bytes)
                    .map_err(|_| AppError::Conflict("YouDub source pin is invalid".into()))?,
            ),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => None,
            Err(e) => return Err(e.into()),
        };
        if prior
            .as_ref()
            .is_none_or(|p| p.get("tts_srt_sha256").is_some())
        {
            if let Some(prefix) = srt_key
                .strip_suffix("/subtitle.srt")
                .filter(|k| k.starts_with(&format!("v2/sub/{}/", job.task_id)))
            {
                use sha2::{Digest, Sha256};
                let key = format!("{prefix}/segments.json");
                let expected:Option<String>=sqlx::query_scalar("SELECT sha256 FROM assets WHERE task_id=$1 AND kind::text='segments_json' AND storage_key=$2 ORDER BY created_at DESC LIMIT 1").bind(job.task_id).bind(&key).fetch_optional(&db.pool).await?.flatten();
                let path = registry.resolve_existing(&key).await?;
                if fs::metadata(&path).await?.len() > 32 * 1024 * 1024 {
                    return Err(AppError::Invalid(
                        "translated timeline exceeds size limit".into(),
                    ));
                }
                let bytes = fs::read(&path).await?;
                let hash = hex::encode(Sha256::digest(&bytes));
                if expected.as_deref() != Some(hash.as_str()) {
                    return Err(AppError::Conflict(
                        "translated timeline checksum mismatch or unregistered".into(),
                    ));
                }
                let snapshot: Value = serde_json::from_slice(&bytes)
                    .map_err(|_| AppError::Conflict("translated timeline invalid".into()))?;
                if let Some(source) = snapshot["source_video_sha256"].as_str() {
                    if source_pin["video_sha256"].as_str() != Some(source) {
                        return Err(AppError::Conflict(
                            "translated timeline belongs to a different source video".into(),
                        ));
                    }
                }
                let content = translated_tts_srt(&snapshot)?;
                source_pin["tts_segments_key"] = json!(key);
                source_pin["tts_segments_sha256"] = json!(hash);
                source_pin["tts_srt_sha256"] =
                    json!(hex::encode(Sha256::digest(content.as_bytes())));
                // Private temporary file; the bridge copies it into its
                // persistent task input. It is never a new business asset.
                let mut temp = tempfile::NamedTempFile::new()?;
                use std::io::Write;
                temp.write_all(content.as_bytes())?;
                temp.as_file().sync_all()?;
                tts_srt = Some(temp);
            }
        }
    }
    if !echo {
        let legacy_pin = previous
            .as_ref()
            .is_some_and(|value| value.get("tts_provider").is_none());
        let provider = if let Some(previous_provider) = previous
            .as_ref()
            .and_then(|value| value["tts_provider"].as_str())
        {
            previous_provider.to_owned()
        } else if legacy_pin {
            "voxcpm2".to_owned()
        } else {
            selected_tts_provider(db, job, runtime).await?
        };
        if !matches!(provider.as_str(), "voxcpm2" | "moss-tts") {
            return Err(AppError::Conflict(
                "pinned YouDub TTS provider is invalid".into(),
            ));
        }
        if !legacy_pin {
            source_pin["tts_provider"] = json!(provider);
        }
        if provider == "moss-tts" && !legacy_pin {
            let revision = moss_model_revision().await?;
            if let Some(previous_revision) = previous
                .as_ref()
                .and_then(|value| value["tts_model_revision"].as_str())
            {
                if previous_revision != revision {
                    return Err(AppError::Conflict("pinned MOSS model files changed; refusing to resume with a different model".into()));
                }
            }
            source_pin["tts_model_revision"] = json!(revision);
        }
    }
    let pinned = match fs::read(&pin).await {
        Ok(bytes) => {
            let previous: Value = serde_json::from_slice(&bytes)
                .map_err(|_| AppError::Conflict("YouDub source pin is invalid".into()))?;
            if previous != source_pin {
                return Err(AppError::Conflict(
                    "YouDub input changed after native task creation".into(),
                ));
            }
            true
        }
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => false,
        Err(e) => return Err(e.into()),
    };
    if let Some(proof) = existing.as_ref() {
        if !pinned {
            return Err(AppError::Conflict(
                "confirmed YouDub receipt has no input fingerprint".into(),
            ));
        }
        if proof.try_get::<String, _>("source_video_key")? != video_key
            || proof.try_get::<String, _>("source_srt_key")? != srt_key
            || proof.try_get::<String, _>("output_video_key")? != dest_key
            || proof.try_get::<Uuid, _>("model_job_id")? != native_id
        {
            return Err(AppError::Conflict(
                "YouDub source or receipt changed; cannot reuse output".into(),
            ));
        }
        if fs::metadata(&dest).await.is_ok()
            && probe_video(&config.ffprobe_binary, &dest).await.is_ok()
        {
            let expected:Option<String>=sqlx::query_scalar("SELECT sha256 FROM assets WHERE task_id=$1 AND kind::text='video_dubbed' AND storage_key=$2 ORDER BY created_at DESC LIMIT 1")
                .bind(job.task_id).bind(&dest_key).fetch_optional(&db.pool).await?.flatten();
            let actual = registry.sha256(&dest_key).await?.0;
            if expected
                .as_ref()
                .is_some_and(|v| v.eq_ignore_ascii_case(&actual))
            {
                active_lease(db, job).await?;
                let outcome =
                    ensure_task_asset(db, registry, job.task_id, job, "video_dubbed", &dest_key)
                        .await?;
                let prior: Option<Value> =
                    sqlx::query_scalar("SELECT result FROM vr2_jobs WHERE id=$1")
                        .bind(job.id)
                        .fetch_one(&db.pool)
                        .await?;
                let prior = prior.unwrap_or_default();
                return Ok(
                    json!({"native_id":native_id,"video_key":dest_key,"result":outcome,"engine":if echo{"index-echo"}else{"youdub"},"quality_segments":prior["quality_segments"],"render_metrics":prior["render_metrics"]}),
                );
            }
            return Err(AppError::Conflict(
                "YouDub output checksum is absent or mismatched".into(),
            ));
        }
    }
    // Both dubbing adapters share the original admission lock if present.
    // The resident Index-Echo service must be sized independently; do not
    // enable it while old YouDub inference still needs the same VRAM.
    let lock_root = config.youdub_runtime.as_deref().unwrap_or(runtime);
    let render_ready:bool=sqlx::query_scalar("SELECT COALESCE(result->'local_render_ready'='true'::jsonb,false) FROM vr2_jobs WHERE id=$1 AND lease_token=$2")
        .bind(job.id).bind(job.lease_token).fetch_one(&db.pool).await?;
    if render_ready && (echo || local_profile.is_none()) {
        return Err(AppError::Conflict(
            "local render handoff profile changed".into(),
        ));
    }
    // A render continuation can only read a previously completed native
    // receipt, never acquire a GPU inference slot or start synthesis again.
    let gpu = if render_ready {
        None
    } else {
        Some(gpu_slot(lock_root, db, job, !echo && parallel_phases_enabled()).await?)
    };
    active_lease(db, job).await?;
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent).await?;
    }
    // The dedicated v2 runtime is persistent, and can resume YouDub stages.
    if !echo && !render_ready {
        command(config, runtime, &["--prepare"]).await?;
    }
    // Keep the input identity durable across creation, interrupted copies,
    // retries and native status recovery. Never attach an old model result
    // to a changed subtitle/source just because the workflow UUID matches.
    fs::create_dir_all(&pin_dir).await?;
    let pinned = match fs::read(&pin).await {
        Ok(bytes) => {
            let previous: Value = serde_json::from_slice(&bytes)
                .map_err(|_| AppError::Conflict("invalid YouDub source pin".into()))?;
            if previous != source_pin {
                return Err(AppError::Conflict(
                    "YouDub source changed while waiting for GPU".into(),
                ));
            }
            true
        }
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => false,
        Err(e) => return Err(e.into()),
    };
    let final_result = if echo {
        if !pinned {
            let tmp = pin.with_extension(format!("{}.partial", Uuid::new_v4()));
            fs::write(
                &tmp,
                serde_json::to_vec(&source_pin)
                    .map_err(|_| AppError::Invalid("Index-Echo pin encode failed".into()))?,
            )
            .await?;
            fs::File::open(&tmp).await?.sync_all().await?;
            fs::rename(&tmp, &pin).await?;
        }
        run_echo(
            config,
            db,
            job,
            runtime,
            &id,
            &video,
            &video_info,
            &source_pin,
            registry,
        )
        .await?
    } else {
        let state = match command(config, runtime, &bridge_args("--status", &id)).await {
            Ok(value) if pinned || existing.is_some() => value,
            Ok(_) => {
                return Err(AppError::Conflict(
                    "unproven historical YouDub task; reconcile source receipt before reuse".into(),
                ));
            }
            Err(error) if missing_task(&error) => {
                if render_ready {
                    return Err(AppError::Conflict(
                        "local render handoff native receipt absent".into(),
                    ));
                }
                if existing.is_some() {
                    return Err(AppError::Conflict(
                        "previously confirmed YouDub task is absent".into(),
                    ));
                }
                if !pinned {
                    let temporary = pin.with_extension(format!("{}.partial", Uuid::new_v4()));
                    let bytes = serde_json::to_vec(&source_pin)
                        .map_err(|_| AppError::Invalid("YouDub source pin encode failed".into()))?;
                    {
                        use tokio::io::AsyncWriteExt;
                        let mut file = fs::OpenOptions::new()
                            .write(true)
                            .create_new(true)
                            .open(&temporary)
                            .await?;
                        file.write_all(&bytes).await?;
                        file.sync_all().await?;
                    }
                    fs::rename(&temporary, &pin).await?;
                }
                let video = video
                    .to_str()
                    .ok_or_else(|| AppError::Invalid("YouDub video path is not UTF-8".into()))?;
                let srt = tts_srt
                    .as_ref()
                    .map(|f| f.path())
                    .or(srt.as_deref())
                    .ok_or_else(|| AppError::Conflict("YouDub requires SRT".into()))?
                    .to_str()
                    .ok_or_else(|| AppError::Invalid("YouDub SRT path is not UTF-8".into()))?;
                let mut args = vec![
                    "--create",
                    "--task-id",
                    &id,
                    "--video",
                    video,
                    "--srt",
                    srt,
                    "--direction",
                    "en-zh",
                ];
                if local_profile.is_some()
                    || (config.remote_renderer_enabled
                        && std::env::var("VIDEOROLL_V2_YOUDUB_AUDIO_ONLY")
                            .ok()
                            .as_deref()
                            == Some("1"))
                {
                    args.push("--audio-only");
                }
                command(config, runtime, &args).await?
            }
            Err(error) => return Err(error),
        };
        let status = state.get("status").and_then(Value::as_str).unwrap_or("");
        if render_ready && status != "succeeded" {
            return Err(AppError::Conflict(
                "local render handoff native receipt no longer completed".into(),
            ));
        }
        match status {
            "succeeded" => state,
            "queued" | "paused" => run_monitored(config, db, job, runtime, &id, registry).await?,
            "failed" | "running" => {
                active_lease(db, job).await?;
                let recovered = tokio::time::timeout(
                    // Lightweight recovery is bounded, with room for the
                    // bridge's SQLite transaction retry budget.
                    Duration::from_secs(60),
                    command(config, runtime, &bridge_args("--recover", &id)),
                )
                .await
                .map_err(|_| AppError::Unavailable("YouDub recovery probe timed out".into()))??;
                match recovered["status"].as_str() {
                    Some("succeeded") => recovered,
                    Some("queued" | "paused") => {
                        run_monitored(config, db, job, runtime, &id, registry).await?
                    }
                    _ => {
                        return Err(AppError::Conflict(
                            "YouDub recovery did not establish an idle resumable task".into(),
                        ));
                    }
                }
            }
            other => {
                return Err(AppError::Unavailable(format!(
                    "YouDub has non-resumable state {other}; manual reconciliation required"
                )));
            }
        }
    };
    if final_result.get("status").and_then(Value::as_str) != Some("succeeded") {
        return Err(AppError::Unavailable(
            "YouDub did not report completed status".into(),
        ));
    }
    // A recovered completed native task can skip run_monitored entirely;
    // release its GPU admission budget too, after the successful receipt.
    if !echo && parallel_phases_enabled() {
        let mut ready = final_result.clone();
        ready["current_stage"] = json!("render_video");
        ready["cpu_ready"] = json!(true);
        save_progress(db, job, &ready).await?;
    }
    // The native runner has settled and all subsequent paths are job-owned
    // artifacts and CPU/VAAPI rendering. Let the next job use the V100 now.
    // Retain the conservative lock for Index-Echo until its whole job settles.
    let _echo_gpu = if echo {
        Some(gpu)
    } else {
        drop(gpu);
        None
    };
    if let Some(key) = source_pin["tts_segments_key"].as_str() {
        if registry.sha256(key).await?.0 != source_pin["tts_segments_sha256"].as_str().unwrap_or("")
        {
            return Err(AppError::Conflict(
                "translated timeline changed during dubbing".into(),
            ));
        }
    }
    // A source may be replaced while the model is running. Do not attach
    // audio or video generated from the old snapshot to a new source.
    if registry.sha256(&video_key).await?.0 != source_pin["video_sha256"].as_str().unwrap_or("")
        || (!video_only
            && registry.sha256(&srt_key).await?.0
                != source_pin["srt_sha256"].as_str().unwrap_or(""))
    {
        return Err(AppError::Conflict(
            "YouDub inputs changed during inference".into(),
        ));
    }
    if final_result["audio_only"] == true && local_profile.is_none() {
        let ticket = super::dubbing_handoff::enqueue(
            config,
            db,
            registry,
            job,
            runtime,
            native_id,
            &video_key,
            &srt_key,
            &final_result,
        )
        .await?;
        return Ok(json!({"remote_render_ticket":ticket}));
    }
    let (output, render_metrics) = if let Some(profile) = &local_profile {
        if final_result["audio_only"] != true {
            return Err(AppError::Conflict(
                "expected audio-only YouDub result".into(),
            ));
        }
        active_lease(db, job).await?;
        if !render_ready {
            if !fs::try_exists(&pin).await? {
                return Err(AppError::Conflict(
                    "local render handoff requires durable source pin".into(),
                ));
            }
            // The next claim is a bounded IO-only mux, not a GPU encode.
            return Ok(json!({"local_render_ready_seconds":1}));
        }
        save_progress(db,job,&json!({"current_stage":"render_video","stages":[{"name":"audio","status":"succeeded"},{"name":"render_video","status":"running","progress":98}]})).await?;
        let p1 = p1_video_for_mux(db, registry, job).await?;
        let media = super::ffmpeg::probe_video(&config.ffprobe_binary, &p1).await?;
        let duration = media["format"]["duration"]
            .as_str()
            .and_then(|v| v.parse::<f64>().ok())
            .unwrap_or(0.);
        super::ffmpeg::with_render_progress(
            db,
            job,
            duration,
            super::dubbing_handoff::render_local(
                config,
                runtime,
                job,
                &p1,
                &final_result,
                profile,
                font_scale,
            ),
        )
        .await?
    } else {
        (
            final_result
                .get("output_video")
                .and_then(Value::as_str)
                .map(PathBuf::from)
                .ok_or_else(|| AppError::Unavailable("YouDub output path absent".into()))?,
            Value::Null,
        )
    };
    // The adapter must never import arbitrary paths returned by a third-party script.
    let root = fs::canonicalize(runtime).await?;
    let source = fs::canonicalize(&output).await?;
    if !source.starts_with(&root) {
        return Err(AppError::Invalid(
            "YouDub produced an output outside v2 isolated runtime".into(),
        ));
    }
    probe_video(&config.ffprobe_binary, &source).await?;
    let temp = tempfile::Builder::new()
        .prefix(".dub-attempt-")
        .suffix(".vr2-upload.partial")
        .tempfile_in(
            dest.parent()
                .ok_or_else(|| AppError::Invalid("YouDub output parent missing".into()))?,
        )?;
    fs::copy(&source, temp.path()).await?;
    fs::File::open(temp.path()).await?.sync_all().await?;
    active_lease(db, job).await?;
    if let Ok(meta) = fs::metadata(&dest).await {
        let partial_key = Path::new(&dest_key).with_file_name(
            temp.path()
                .file_name()
                .ok_or_else(|| AppError::Invalid("YouDub attempt filename missing".into()))?,
        );
        let partial_key = partial_key
            .to_str()
            .ok_or_else(|| AppError::Invalid("YouDub attempt key invalid".into()))?;
        let same = meta.len() == fs::metadata(temp.path()).await?.len()
            && registry.sha256(&dest_key).await?.0 == registry.sha256(partial_key).await?.0;
        if !same {
            return Err(AppError::Conflict(
                "existing YouDub output differs from recovered native receipt".into(),
            ));
        }
    }
    let outcome =
        install_task_asset(db, registry, job, "video_dubbed", &dest_key, temp.path()).await?;
    sqlx::query(
        "UPDATE operation_inbox SET
            dubbing_source_video_key=$4,dubbing_source_srt_key=$5,
            dubbing_output_video_key=$6,dubbing_model_job_id=$7,
            dubbing_model_status='succeeded',dubbing_run_created_at=now(),updated_at=now()
          WHERE id=$1 AND workflow_id=$2 AND task_id=$3
            AND runtime_engine='rust-v2' AND stage='dubbing'
            AND dubbing_model_status IS NULL
            AND EXISTS(SELECT 1 FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
                WHERE j.id=$1 AND j.lease_token=$8 AND j.state='running' AND j.lease_until>now() AND w.state='running')",
    )
    .bind(job.id)
    .bind(job.workflow_id)
    .bind(job.task_id)
    .bind(&video_key)
    .bind(&srt_key)
    .bind(&dest_key)
    .bind(native_id)
    .bind(job.lease_token)
    .execute(&db.pool)
    .await?;
    // Completed dubbing is an immutable proof for the selected subtitle and
    // source media. Never silently replace it when a replay differs.
    let proof = sqlx::query(
        "SELECT source_video_key,source_srt_key,output_video_key,model_job_id
         FROM vr2_dubbing_runs WHERE job_id=$1",
    )
    .bind(job.id)
    .fetch_optional(&db.pool)
    .await?
    .ok_or_else(|| {
        AppError::Conflict("native YouDub operation no longer owns dubbing evidence".into())
    })?;
    if proof.try_get::<String, _>("source_video_key")? != video_key
        || proof.try_get::<String, _>("source_srt_key")? != srt_key
        || proof.try_get::<String, _>("output_video_key")? != dest_key
        || proof.try_get::<Uuid, _>("model_job_id")? != native_id
    {
        return Err(AppError::Conflict(
            "native YouDub output differs from already persisted proof".into(),
        ));
    }
    let quality = final_result.get("quality_segments").cloned();
    if echo || local_profile.is_some() {
        // Preserve render metrics/transcripts for a crash after asset
        // installation but before scheduler settlement.
        sqlx::query("UPDATE operation_inbox SET result_json=COALESCE(result_json,'{}'::jsonb)||$2::jsonb WHERE id=$1 AND lease_token=$3 AND status='running'").bind(job.id).bind(json!({"quality_segments":quality,"render_metrics":render_metrics})).bind(job.lease_token).execute(&db.pool).await?;
    }
    if local_profile.is_some() {
        // The immutable installed asset is now authoritative; don't retain
        // a second full video in the YouDub runtime indefinitely.
        let folder = super::dubbing_handoff::LOCAL_P1_MUX_DIR;
        if let Err(e) = fs::remove_dir_all(runtime.join(folder).join(job.id.to_string())).await {
            if e.kind() != std::io::ErrorKind::NotFound {
                tracing::warn!(job_id=%job.id,error=%e,"local P2 render cache cleanup failed");
            }
        }
    }
    if echo {
        // After immutable asset/proof commit, remove only this owned work
        // directory. The source pin stays for completed-job replay.
        if let Err(e) = fs::remove_dir_all(runtime.join(&id)).await {
            tracing::warn!(job_id=%job.id,error=%e,"Index-Echo temporary work cleanup failed");
        }
    }
    Ok(
        json!({"native_id":native_id,"video_key":dest_key,"result":outcome,"engine":if echo{"index-echo"}else{"youdub"},"quality_segments":quality,"render_metrics":render_metrics}),
    )
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn typed_cuda_error_requires_structured_marker_and_matching_pid() {
        let marker = "noise\n{\"error_code\":\"cuda_gpu_not_ready\",\"pid\":42,\"detail\":\"device unavailable\"}\n";
        assert!(typed_cuda_error(marker, None));
        assert!(typed_cuda_error(marker, Some(42)));
        assert!(!typed_cuda_error(marker, Some(43)));
        assert!(!typed_cuda_error("RuntimeError: cuda_gpu_not_ready", None));
        assert!(!typed_cuda_error("{\"error_code\":\"cuda_oom\"}", None));
    }
    #[test]
    fn echo_model_selection_is_persistent_and_fails_closed() {
        let temp = tempfile::tempdir().unwrap();
        let path = temp.path().join("model-selection");
        let initial = || Ok(echo_model_revision("2B").unwrap().to_owned());
        assert_eq!(
            echo_selected_revision(&path, initial).unwrap(),
            echo_model_revision("2B").unwrap()
        );
        for model in ["9B", "2B"] {
            std::fs::write(&path, model).unwrap();
            assert_eq!(
                echo_selected_revision(&path, initial).unwrap(),
                echo_model_revision(model).unwrap()
            );
        }
        std::fs::write(&path, "../other").unwrap();
        assert!(echo_selected_revision(&path, initial).is_err());
    }
    #[tokio::test]
    async fn youdub_local_render_real_postgres_video() {
        let Ok(url) = std::env::var("VIDEOROLL_TEST_YOUDUB_LOCAL_DB_URL") else {
            return;
        };
        let parsed = reqwest::Url::parse(&url).unwrap();
        assert_eq!(parsed.host_str(), Some("127.0.0.1"));
        assert_eq!(parsed.path(), "/videoroll_test");
        assert!(!echo_selected());
        let db = Database::connect(&url).await.unwrap();
        sqlx::raw_sql(include_str!(
            "../../tests/bootstrap_legacy_for_integration.sql"
        ))
        .execute(&db.pool)
        .await
        .unwrap();
        db.migrate().await.unwrap();
        let mut config = Config::from_env().unwrap();
        config.remote_renderer_enabled = false;
        let runtime = PathBuf::from(std::env::var("VIDEOROLL_TEST_YOUDUB_LOCAL_RUNTIME").unwrap());
        config.youdub_runtime = Some(runtime.clone());
        assert!(
            !fs::try_exists(runtime.join("data/youdub.sqlite"))
                .await
                .unwrap()
        );
        fs::create_dir_all(&config.storage_root).await.unwrap();
        let registry = AssetRegistry::new(db.clone(), config.storage_root.clone());
        let scheduler = crate::scheduler::Scheduler::new(db.clone(), Duration::from_secs(1800));
        let (task, flow, id) = (Uuid::new_v4(), Uuid::new_v4(), Uuid::new_v4());
        sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES($1,'local','own','rendered','rust',0,0)").bind(task).execute(&db.pool).await.unwrap();
        sqlx::query("INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,current_stage,request_json) VALUES($1,$2,1,'rust-v2','videoroll.rust.pipeline','running','dubbing',$3)").bind(flow).bind(task).bind(json!({"dubbing":{"enabled":true},"auto_publish":false,"render":{"burn_in":true,"soft_sub":false,"video_codec":"av1","use_intel_gpu":true}})).execute(&db.pool).await.unwrap();
        sqlx::query("INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status,request_json) VALUES($1,$2,'rust-v2',$3,$4,'dubbing',1,'pending','{}')").bind(id).bind(format!("fixture:{id}")).bind(task).bind(flow).execute(&db.pool).await.unwrap();
        let video_key = format!("v2/raw/{task}/source.mp4");
        let prefix = format!("v2/sub/{task}/{}", Uuid::new_v4());
        let srt_key = format!("{prefix}/subtitle.srt");
        let segments_key = format!("{prefix}/segments.json");
        let video = registry.resolve_existing(&video_key).await.unwrap();
        fs::create_dir_all(video.parent().unwrap()).await.unwrap();
        fs::copy(
            std::env::var("VIDEOROLL_TEST_YOUDUB_LOCAL_VIDEO").unwrap(),
            &video,
        )
        .await
        .unwrap();
        let cue = json!({"start_ms":0,"end_ms":4500,"text":"它与大气中的水汽含量有何关系？水汽又会改变天气，","secondary_text":"English must not be read."});
        let cue2 = json!({"start_ms":4500,"end_ms":8650,"text":"天气会影响土地利用，进而改变尘埃的多少。","secondary_text":"English must not be read."});
        let srt = registry.resolve_existing(&srt_key).await.unwrap();
        fs::create_dir_all(srt.parent().unwrap()).await.unwrap();
        let rows: Vec<crate::subtitles::SubtitleCue> =
            serde_json::from_value(json!([cue, cue2])).unwrap();
        fs::write(&srt, crate::subtitles::to_srt(&rows).unwrap())
            .await
            .unwrap();
        fs::write(registry.resolve_existing(&segments_key).await.unwrap(),serde_json::to_vec(&json!({"translated":rows,"source_video_sha256":registry.sha256(&video_key).await.unwrap().0})).unwrap()).await.unwrap();
        for (kind, key) in [
            ("video_raw", &video_key),
            ("video_final", &video_key),
            ("subtitle_srt", &srt_key),
            ("segments_json", &segments_key),
        ] {
            let (sha, size) = registry.sha256(key).await.unwrap();
            sqlx::query("INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES($1,$2,$3::asset_kind,$4,$5,$6)").bind(Uuid::new_v4()).bind(task).bind(kind).bind(key).bind(sha).bind(size).execute(&db.pool).await.unwrap();
        }
        let item = scheduler
            .claim_scoped(Some((task, flow)))
            .await
            .unwrap()
            .unwrap();
        let ready = process(&config, &db, &registry, &item).await.unwrap();
        assert!(ready["local_render_ready_seconds"].as_u64().is_some());
        scheduler
            .complete(
                &item,
                crate::domain::StageOutcome::LocalRenderReady {
                    estimated_seconds: ready["local_render_ready_seconds"].as_u64().unwrap(),
                },
            )
            .await
            .unwrap();
        let item = scheduler
            .claim_scoped(Some((task, flow)))
            .await
            .unwrap()
            .unwrap();
        let result = process(&config, &db, &registry, &item).await.unwrap();
        assert_eq!(result["engine"], "youdub");
        assert_eq!(result["render_metrics"]["encoder"], "copy");
        assert_eq!(result["render_metrics"]["p1_video_reused"], true);
        assert_eq!(result["render_metrics"]["audio_mode"], "copy");
        let key = result["video_key"].as_str().unwrap();
        let output = registry.resolve_existing(key).await.unwrap();
        let native = result["native_id"].as_str().unwrap();
        let handoff = command(&config, &runtime, &bridge_args("--status", native))
            .await
            .unwrap();
        assert_eq!(handoff["audio_only"], true);
        let status_path = Path::new(handoff["mixed_audio"].as_str().unwrap());
        let session = status_path.parent().unwrap().parent().unwrap();
        assert!(
            !session.join("media/video_source.mp4").exists()
                && !session.join("media/video_final.mp4").exists()
        );
        let uploaded = fs::read_to_string(
            runtime
                .join("workfolder/_uploads")
                .join(native)
                .join("subtitle/translated.srt"),
        )
        .await
        .unwrap();
        assert!(!uploaded.contains("English must not be read"));
        let source_probe = probe_video(&config.ffprobe_binary, &video).await.unwrap();
        let probe_video_codec = source_probe["streams"].as_array().unwrap().iter()
            .find(|s| s["codec_type"] == "video").unwrap()["codec_name"].clone();
        let probe = Command::new(&config.ffprobe_binary)
            .args([
                "-v",
                "error",
                "-show_entries",
                "stream=codec_name,codec_type,sample_rate,channels:format=duration",
                "-of",
                "json",
            ])
            .arg(&output)
            .output()
            .await
            .unwrap();
        assert!(probe.status.success());
        let p: Value = serde_json::from_slice(&probe.stdout).unwrap();
        assert!(
            p["streams"]
                .as_array()
                .unwrap()
                .iter()
                .any(|s| s["codec_type"] == "video" && s["codec_name"] == probe_video_codec)
        );
        assert!(
            p["streams"]
                .as_array()
                .unwrap()
                .iter()
                .any(|s| s["codec_type"] == "audio"
                    && s["sample_rate"] == "48000"
                    && s["channels"] == 2)
        );
        println!(
            "local YouDub full pipeline: {} {}",
            result["render_metrics"], p
        );
        let first = registry.sha256(key).await.unwrap();
        let replay = process(&config, &db, &registry, &item).await.unwrap();
        assert_eq!(registry.sha256(key).await.unwrap(), first);
        assert_eq!(replay["render_metrics"]["encoder"], "copy");
        for soft in [false, true] {
            let mut other = item.clone();
            other.id = Uuid::new_v4();
            let profile = super::super::ffmpeg::RenderProfile {
                burn_in: false,
                soft_sub: soft,
                ..Default::default()
            };
            let (path, metrics) = super::super::dubbing_handoff::render_local(
                &config, &runtime, &other, &video, &handoff, &profile, 100,
            )
            .await
            .unwrap();
            assert_eq!(metrics["encoder"], "copy");
            let p = probe_video(&config.ffprobe_binary, &path).await.unwrap();
            assert!(
                p["streams"]
                    .as_array()
                    .unwrap()
                    .iter()
                    .any(|s| s["codec_name"] == "h264")
            );
            if soft {
                assert!(super::super::ffmpeg::is_soft_sub_media(&p));
            }
            let (again, again_metrics) = super::super::dubbing_handoff::render_local(
                &config, &runtime, &other, &video, &handoff, &profile, 100,
            )
            .await
            .unwrap();
            assert_eq!(again, path);
            assert_eq!(again_metrics, metrics);
            println!("P2 copy mode soft={soft} validated");
        }
        scheduler
            .complete(&item, crate::domain::StageOutcome::Completed { result })
            .await
            .unwrap();
    }
    #[tokio::test]
    async fn index_echo_real_postgres_video() {
        let Ok(url) = std::env::var("VIDEOROLL_TEST_INDEX_ECHO_DB_URL") else {
            return;
        };
        let parsed = reqwest::Url::parse(&url).unwrap();
        assert_eq!(parsed.host_str(), Some("127.0.0.1"));
        assert_eq!(parsed.path(), "/videoroll_test");
        assert!(echo_selected() && echo_healthy().await);
        let db = Database::connect(&url).await.unwrap();
        sqlx::raw_sql(include_str!(
            "../../tests/bootstrap_legacy_for_integration.sql"
        ))
        .execute(&db.pool)
        .await
        .unwrap();
        db.migrate().await.unwrap();
        let temp = tempfile::tempdir().unwrap();
        let mut config = Config::from_env().unwrap();
        config.storage_root = temp.path().join("storage");
        config.youdub_runtime = None;
        config.youdub_python = None;
        config.youdub_bridge = None;
        fs::create_dir_all(&config.storage_root).await.unwrap();
        let registry = AssetRegistry::new(db.clone(), config.storage_root.clone());
        let scheduler = crate::scheduler::Scheduler::new(db.clone(), Duration::from_secs(600));
        let (task, flow, id) = (Uuid::new_v4(), Uuid::new_v4(), Uuid::new_v4());
        let video_only =
            std::env::var("VIDEOROLL_TEST_INDEX_ECHO_VIDEO_ONLY").as_deref() == Ok("true");
        sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES($1,'local','own','rendered','rust',0,0)").bind(task).execute(&db.pool).await.unwrap();
        sqlx::query("INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,current_stage,request_json) VALUES($1,$2,1,'rust-v2','videoroll.rust.pipeline','running',$3,$4)").bind(flow).bind(task).bind(if video_only{"subtitle"}else{"dubbing"}).bind(json!({"dubbing":{"enabled":true},"auto_publish":false,"parallel_echo":video_only})).execute(&db.pool).await.unwrap();
        sqlx::query("INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status,request_json) VALUES($1,$2,'rust-v2',$3,$4,'dubbing',1,'pending','{}')").bind(id).bind(format!("fixture:{id}")).bind(task).bind(flow).execute(&db.pool).await.unwrap();
        let video_key = format!("v2/raw/{task}/source.mp4");
        let srt_key = format!("v2/subtitles/{task}/source.srt");
        let video = registry.resolve_existing(&video_key).await.unwrap();
        let srt = registry.resolve_existing(&srt_key).await.unwrap();
        fs::create_dir_all(video.parent().unwrap()).await.unwrap();
        fs::copy(
            std::env::var("VIDEOROLL_TEST_INDEX_ECHO_VIDEO").unwrap(),
            &video,
        )
        .await
        .unwrap();
        let mut inputs = vec![("video_raw", &video_key)];
        if !video_only {
            fs::create_dir_all(srt.parent().unwrap()).await.unwrap();
            fs::write(&srt, "1\n00:00:00,900 --> 00:00:03,600\n配音测试\n\n")
                .await
                .unwrap();
            inputs.push(("subtitle_srt", &srt_key));
        }
        for (kind, key) in inputs {
            let (sha, size) = registry.sha256(key).await.unwrap();
            sqlx::query("INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES($1,$2,$3::asset_kind,$4,$5,$6)").bind(Uuid::new_v4()).bind(task).bind(kind).bind(key).bind(sha).bind(size).execute(&db.pool).await.unwrap();
        }
        // An operator pause must not consume retries or strand P1-only
        // workflows that intentionally skip the dubbing stage.
        sqlx::query("INSERT INTO app_settings(key,value_json,version) VALUES($1,$2,1)")
            .bind(crate::youdub_control_v1::ECHO_GATE)
            .bind(json!({"state":"paused"}))
            .execute(&db.pool)
            .await
            .unwrap();
        assert!(
            scheduler
                .claim_scoped(Some((task, flow)))
                .await
                .unwrap()
                .is_none()
        );
        assert_eq!(
            sqlx::query_scalar::<_, i32>("SELECT attempts FROM vr2_jobs WHERE id=$1")
                .bind(id)
                .fetch_one(&db.pool)
                .await
                .unwrap(),
            0
        );
        let (p1_task, p1_flow, p1_id) = (Uuid::new_v4(), Uuid::new_v4(), Uuid::new_v4());
        sqlx::query("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES($1,'local','own','rendered','rust',0,0)").bind(p1_task).execute(&db.pool).await.unwrap();
        sqlx::query("INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,current_stage,request_json) VALUES($1,$2,1,'rust-v2','videoroll.rust.pipeline','running','dubbing',$3)").bind(p1_flow).bind(p1_task).bind(json!({"dubbing":{"enabled":false}})).execute(&db.pool).await.unwrap();
        sqlx::query("INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status,request_json) VALUES($1,$2,'rust-v2',$3,$4,'dubbing',1,'pending','{}')").bind(p1_id).bind(format!("fixture:{p1_id}")).bind(p1_task).bind(p1_flow).execute(&db.pool).await.unwrap();
        let skipped = scheduler
            .claim_scoped(Some((p1_task, p1_flow)))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(skipped.id, p1_id);
        assert!(!auto_enabled(&db, &skipped).await.unwrap());
        scheduler
            .complete(
                &skipped,
                crate::domain::StageOutcome::Skipped {
                    reason: "P1-only test".into(),
                },
            )
            .await
            .unwrap();
        sqlx::query("UPDATE app_settings SET value_json=$2 WHERE key=$1")
            .bind(crate::youdub_control_v1::ECHO_GATE)
            .bind(json!({"state":"starting","generation":Uuid::new_v4()}))
            .execute(&db.pool)
            .await
            .unwrap();
        let item = scheduler
            .claim_scoped(Some((task, flow)))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(item.id, id);
        assert_eq!(
            crate::settings::effective(&db, crate::youdub_control_v1::ECHO_GATE)
                .await
                .unwrap()["state"],
            "running"
        );
        let result = process(&config, &db, &registry, &item).await.unwrap();
        assert_eq!(result["engine"], "index-echo");
        let output = result["video_key"].as_str().unwrap();
        let path = registry.resolve_existing(output).await.unwrap();
        assert_eq!(
            echo_duration(&probe_video(&config.ffprobe_binary, &path).await.unwrap()).unwrap(),
            8.0
        );
        let first = registry.sha256(output).await.unwrap();
        let again = process(&config, &db, &registry, &item).await.unwrap();
        assert_eq!(again["video_key"], result["video_key"]);
        assert_eq!(registry.sha256(output).await.unwrap(), first);
        assert_eq!(
            sqlx::query_scalar::<_, i64>("SELECT count(*) FROM vr2_dubbing_runs WHERE job_id=$1")
                .bind(id)
                .fetch_one(&db.pool)
                .await
                .unwrap(),
            1
        );
        scheduler
            .complete(&item, crate::domain::StageOutcome::Completed { result })
            .await
            .unwrap();
        assert_eq!(
            sqlx::query_scalar::<_, String>("SELECT state FROM vr2_jobs WHERE id=$1")
                .bind(id)
                .fetch_one(&db.pool)
                .await
                .unwrap(),
            "succeeded"
        );
        assert_eq!(sqlx::query_scalar::<_,i64>("SELECT count(*) FROM vr2_jobs WHERE workflow_id=$1 AND stage='publish' AND state='pending'").bind(flow).fetch_one(&db.pool).await.unwrap(),if video_only{0}else{1});
        if video_only {
            assert_eq!(
                scheduler.workflow(flow).await.unwrap().current_stage,
                "subtitle"
            );
            assert_eq!(
                sqlx::query_scalar::<_, String>(
                    "SELECT source_srt_key FROM vr2_dubbing_runs WHERE job_id=$1"
                )
                .bind(id)
                .fetch_one(&db.pool)
                .await
                .unwrap(),
                ""
            );
            assert_eq!(
                sqlx::query_scalar::<_, i64>(
                    "SELECT count(*) FROM assets WHERE task_id=$1 AND kind::text='subtitle_srt'"
                )
                .bind(task)
                .fetch_one(&db.pool)
                .await
                .unwrap(),
                0
            );
            println!("video-only Index-Echo inference: succeeded before subtitles");
        }
    }
    #[test]
    fn auto_dubbing_does_not_depend_on_publish_policy() {
        for publish in [false, true] {
            for platforms in [json!([]), json!(["douyin"]), json!(["bilibili"])] {
                for enabled in [false, true] {
                    let profile = json!({"auto_publish":publish,"auto_publish_platforms":platforms,"auto_dub_p2":enabled});
                    assert_eq!(
                        dubbing_enabled(&profile, &json!({"legacy_auto_runtime_profile":true}))
                            .unwrap(),
                        enabled
                    );
                    assert_eq!(dubbing_enabled(&profile, &json!({})).unwrap(), enabled);
                    assert!(!dubbing_enabled(&profile, &json!({"auto_dub_p2":false})).unwrap());
                    assert!(
                        dubbing_enabled(
                            &profile,
                            &json!({"auto_dub_p2":false,"dubbing":{"enabled":true}})
                        )
                        .unwrap()
                    );
                }
            }
        }
    }
    #[test]
    fn youdub_uses_canonical_primary_translation_without_readability_splits() {
        let snapshot = json!({"translated":[{"start_ms":1000,"end_ms":8000,"text":"完整中文译稿，不应朗读原文。","secondary_text":"Do not read the English source."}],"render_display":[{"start_ms":1000,"end_ms":4000,"text":"完整中文译稿"}]});
        let text = translated_tts_srt(&snapshot).unwrap();
        assert_eq!(
            text,
            "1\n00:00:01,000 --> 00:00:08,000\n完整中文译稿，不应朗读原文。\n\n"
        );
        assert!(translated_tts_srt(&json!({"translated":[]})).is_err());
    }
    #[test]
    fn reference_quality_flags_nasa_omission_and_missing_transcript() {
        let cues=crate::subtitles::parse_srt("1\n00:00:23,600 --> 00:00:27,580\n它和大气中的水汽含量有什么关系而水汽含量又会改变\n\n2\n00:00:27,580 --> 00:00:31,888\n天气天气又会影响土地利用进而改变尘埃的多少\n").unwrap();
        let short = json!([{"start":23.472,"end":32.122,"src":"How does that relate to the moisture in the atmosphere","text":"这又如何影响大气中的湿度呢"}]);
        assert_eq!(reference_quality(&short, &cues)["status"], "needs_review");
        let full = json!([{"start":23.472,"end":32.122,"src":"How does that relate to moisture in the atmosphere and changes in weather land use and dust","text":"它和大气中的水汽含量有什么关系而水汽含量又会改变天气天气又会影响土地利用进而改变尘埃的多少"}]);
        assert_eq!(reference_quality(&full, &cues)["status"], "passed");
        assert_eq!(
            reference_quality(&json!([]), &cues)["status"],
            "needs_review"
        );
    }
    #[test]
    fn echo_manifest_rejects_partial_translation_and_invalid_timing() {
        assert!(
            validate_echo_manifest(
                &json!([{"start":0.,"end":1.,"text":"你好"},{"start":1.,"end":2.,"text":"世界"}]),
                2.
            )
            .is_ok()
        );
        for rows in [
            json!([]),
            json!([{"start":0.,"end":1.,"text":""}]),
            json!([{"start":0.,"end":3.,"text":"你好"}]),
            json!([{"start":1.,"end":2.,"text":"你好"},{"start":0.,"end":1.,"text":"世界"}]),
        ] {
            assert!(validate_echo_manifest(&rows, 2.).is_err());
        }
        assert!(echo_log_failed(
            "      [1/3] 0.0-1.0s FAILED, keeping original audio"
        ));
        assert!(echo_log_failed("text-only response, original audio kept"));
        assert!(echo_log_failed("[2/6] vocal separation unavailable"));
        assert!(!echo_log_failed("[6/6] wrote output.mp4"));
    }
    #[test]
    fn echo_attempt_log_reports_segments_and_failure_category() {
        use std::io::Write;
        let mut log = tempfile::tempfile().unwrap();
        writeln!(log,"[2/6] separating vocals\n      [3/20] 2.0-3.0s gen=1s\nVIDEOROLL_ECHO_ERROR token_limit").unwrap();
        let progress = echo_log_progress(&log).unwrap();
        assert_eq!(progress["segments_completed"], 3);
        assert_eq!(progress["segments_total"], 20);
        assert_eq!(echo_failure_category(&log).unwrap(), "token_limit");
    }
    #[test]
    fn progress_matches_native_stage_and_is_bounded() {
        let (phase, progress) = native_progress(
            &json!({"current_stage":"tts","stages":[{"name":"download","status":"succeeded","progress":100},{"name":"tts","status":"running","progress":50},{"name":"merge_video","status":"queued"}]}),
        );
        assert_eq!(phase, "synthesizing");
        assert_eq!(progress, 48);
        assert_eq!(
            native_progress(&json!({"current_stage":"waiting_gpu","stages":[]})),
            ("preparing".into(), 1)
        );
    }
    #[test]
    fn progress_samples_ignore_elapsed_time_but_keep_meaningful_changes() {
        let mut status = json!({"current_stage":"tts","stages":[{"name":"tts","status":"running","progress":50,"elapsed_seconds":1,"message":"working"}]});
        let first = progress_sample(&status);
        status["stages"][0]["elapsed_seconds"] = json!(11);
        assert_eq!(progress_sample(&status), first);
        status["stages"][0]["progress"] = json!(51);
        assert_ne!(progress_sample(&status), first);
        status["stages"][0]["progress"] = json!(50);
        status["cpu_ready"] = json!(true);
        assert_ne!(progress_sample(&status), first);
    }
    #[test]
    fn only_explicit_absence_allows_native_create() {
        assert!(missing_task(&AppError::NotFound(
            "YouDub task absent".into()
        )));
        assert!(!missing_task(&AppError::Unavailable(
            "SQLite database locked".into()
        )));
        assert!(!missing_task(&AppError::Unavailable(
            "Unknown YouDub task".into()
        )));
    }
    #[test]
    fn requires_dedicated_external_runtime() {
        assert!(ensure_isolated_runtime(Path::new("/DATA/youdub-runtime")).is_err());
        assert!(ensure_isolated_runtime(Path::new("/var/lib/videoroll-v2/youdub")).is_ok());
        assert!(ensure_isolated_runtime(Path::new("relative/work")).is_err());
    }
    #[test]
    fn bridge_output_requires_result_object() {
        assert!(parse_json_stdout(b"warning\n{\"status\":\"succeeded\"}\n").is_ok());
        assert!(parse_json_stdout(b"something failed\n").is_err());
    }
}
