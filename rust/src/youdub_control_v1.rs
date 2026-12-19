//! Read-only original YouDub control-plane DTO from the *actual* native runtime.
//! We do not infer GPU residency from a setting: the Unix resident socket
//! must answer a real ping before gpu_loaded can be true.
use crate::{AppError, AppResult, api::AppState};
use axum::{Json, Router, extract::State, routing::get};
use serde::Deserialize;
use serde_json::{Value, json};
use std::{
    fs::{self, OpenOptions},
    io::{self, Write},
    path::{Path, PathBuf},
    process::{Command as StdCommand, Stdio},
    time::Duration,
};
use tokio::process::Command;

fn runtime_path(state: &AppState) -> PathBuf {
    state
        .config
        .youdub_runtime
        .clone()
        .or_else(|| std::env::var_os("VIDEOROLL_YOUDUB_RUNTIME").map(PathBuf::from))
        .unwrap_or_else(|| PathBuf::from("/DATA/youdub-runtime"))
}
fn model_path(runtime: &Path) -> PathBuf {
    std::env::var_os("VOXCPM_MODEL_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|| runtime.join("models/OpenBMB__VoxCPM2-modelscope"))
}
fn moss_model_path() -> PathBuf {
    std::env::var_os("MOSS_TTS_MODEL_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5"))
}
fn moss_codec_path() -> PathBuf {
    std::env::var_os("MOSS_TTS_CODEC_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|| {
            PathBuf::from("/DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer")
        })
}
fn native_python(state: &AppState, runtime: &Path) -> PathBuf {
    state
        .config
        .youdub_python
        .clone()
        .or_else(|| std::env::var_os("VIDEOROLL_YOUDUB_PYTHON").map(PathBuf::from))
        .unwrap_or_else(|| runtime.join("venv/bin/python"))
}
fn installed(state: &AppState, runtime: &Path) -> bool {
    let model = model_path(runtime);
    runtime.join("backend/app/pipeline.py").is_file()
        && runtime.join("submodule/demucs/demucs/api.py").is_file()
        && native_python(state, runtime).is_file()
        && model
            .join("model.safetensors")
            .metadata()
            .is_ok_and(|m| m.len() > 1_000_000_000)
        && model.join("audiovae.pth").is_file()
}
pub(crate) fn moss_installed(state: &AppState, runtime: &Path) -> bool {
    let model = moss_model_path();
    let codec = moss_codec_path();
    let large_file = |path: PathBuf| path.metadata().is_ok_and(|meta| meta.len() > 1_000_000_000);
    runtime.join("backend/app/pipeline.py").is_file()
        && runtime.join("submodule/demucs/demucs/api.py").is_file()
        && native_python(state, runtime).is_file()
        && model.join("config.json").is_file()
        && model.join("chat_template.jinja").is_file()
        && model.join("model.safetensors.index.json").is_file()
        && (1..=4)
            .all(|index| large_file(model.join(format!("model-{index:05}-of-00004.safetensors"))))
        && codec.join("config.json").is_file()
        && codec.join("model.safetensors.index.json").is_file()
        && (1..=2)
            .all(|index| large_file(codec.join(format!("model-{index:05}-of-00002.safetensors"))))
}
#[derive(Debug, Clone)]
struct ResidentSnapshot {
    provider: Option<String>,
    gpu_loaded: bool,
    idle_released: bool,
}
impl ResidentSnapshot {
    fn matches_provider(&self, provider: &str) -> bool {
        self.gpu_loaded && self.provider.as_deref() == Some(provider)
    }
    fn ready_for_provider(&self, provider: &str) -> bool {
        (self.gpu_loaded || self.idle_released) && self.provider.as_deref() == Some(provider)
    }
}

async fn resident_status(runtime: &Path) -> Option<ResidentSnapshot> {
    #[cfg(unix)]
    {
        use tokio::{
            io::{AsyncBufReadExt, AsyncWriteExt, BufReader},
            net::UnixStream,
        };
        let sock = runtime.join("voxcpm-resident.sock");
        let result = tokio::time::timeout(Duration::from_millis(400), async move {
            let stream = UnixStream::connect(sock).await.ok()?;
            let (read, mut write) = stream.into_split();
            write.write_all(b"{\"command\":\"ping\"}\n").await.ok()?;
            let mut reader = BufReader::new(read);
            let mut line = String::new();
            reader.read_line(&mut line).await.ok()?;
            let value: Value = serde_json::from_str(&line).ok()?;
            let result = value.get("result")?;
            Some(ResidentSnapshot {
                provider: result
                    .get("provider")
                    .and_then(Value::as_str)
                    .map(str::to_owned),
                gpu_loaded: result.get("gpu_loaded").and_then(Value::as_bool) == Some(true),
                idle_released: result.get("idle_released").and_then(Value::as_bool) == Some(true),
            })
        })
        .await;
        result.ok().flatten()
    }
    #[cfg(not(unix))]
    {
        let _ = runtime;
        None
    }
}

pub(crate) async fn resident_loaded(runtime: &Path) -> bool {
    resident_status(runtime)
        .await
        .is_some_and(|snapshot| snapshot.gpu_loaded)
}

pub(crate) async fn resident_ready_for_provider(runtime: &Path, provider: &str) -> bool {
    resident_status(runtime)
        .await
        .is_some_and(|snapshot| snapshot.ready_for_provider(provider))
}

pub(crate) async fn resident_idle_released(runtime: &Path) -> bool {
    resident_status(runtime)
        .await
        .is_some_and(|snapshot| snapshot.idle_released && !snapshot.gpu_loaded)
}

/// Request an idle heavy resident to yield VRAM without killing its process.
/// The Python server serializes this command with inference and the lifetime
/// memory fence remains authoritative if the request times out.
pub(crate) async fn release_idle_moss(runtime: &Path) {
    #[cfg(unix)]
    {
        use tokio::{
            io::{AsyncBufReadExt, AsyncWriteExt, BufReader},
            net::UnixStream,
        };
        if resident_status(runtime)
            .await
            .is_some_and(|s| s.matches_provider("moss-tts"))
        {
            let _ = tokio::time::timeout(Duration::from_secs(2), async {
                let stream = UnixStream::connect(runtime.join("voxcpm-resident.sock")).await?;
                let (read, mut write) = stream.into_split();
                write.write_all(b"{\"command\":\"release_idle\"}\n").await?;
                let mut reply = String::new();
                BufReader::new(read).read_line(&mut reply).await
            })
            .await;
        }
    }
    #[cfg(not(unix))]
    let _ = runtime;
}

fn engine_status_payload(
    ready: bool,
    enabled: bool,
    resident: bool,
    running: i64,
    loaded: Option<bool>,
) -> Value {
    json!({
      "engine":"youdub:voxcpm2","installed":ready,"enabled":enabled,
      "resident":resident,
      "accepting_jobs":ready && enabled,"active_jobs":running,
      "busy":running>0,"mode":if resident{"resident"}else{"on_demand"},
      "gpu_loaded":loaded,
      "message":if loaded==Some(true){"模型已驻留在 GPU，连续任务复用模型"}
         else if resident{"驻留进程正在加载模型；请等待显存状态更新"}
         else if ready && enabled{"模型按任务加载，结束后释放显存"}
         else if ready{"已停止接受新配音任务"}
         else{"YouDub VoxCPM2 模型或运行环境尚未安装"}
    })
}

async fn active_jobs(state: &AppState) -> AppResult<i64> {
    let from_python: i64 = sqlx::query_scalar(
        "SELECT count(*) FROM dubbing_jobs WHERE request_json->>'model_path' IN ('youdub:voxcpm2','youdub:moss-tts')
         AND status IN('queued','preparing','synthesizing','aligning','mixing',
                       'rendering','pause_requested','cancel_requested')",
    )
    .fetch_one(&state.db.pool)
    .await?;
    let from_rust: i64 = sqlx::query_scalar(
        "SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id
          WHERE j.stage='dubbing' AND (j.state='awaiting'
            OR (j.state IN ('running','processing') AND j.lease_until>now())
            OR (w.state IN ('running','paused') AND w.generation=j.generation
                AND j.state IN ('pending','running','processing')))",
    )
    .fetch_one(&state.db.pool)
    .await?;
    Ok(from_python.saturating_add(from_rust))
}
const ECHO_UNIT: &str = "videoroll-index-echo.service";
pub(crate) const ECHO_GATE: &str = "dubbing.index_echo.control";
async fn echo_service_state() -> String {
    let output = tokio::time::timeout(
        Duration::from_secs(3),
        Command::new("/usr/bin/systemctl")
            .args(["show", ECHO_UNIT, "--property=ActiveState", "--value"])
            .kill_on_drop(true)
            .output(),
    )
    .await;
    match output {
        Ok(Ok(out)) if out.status.success() => {
            String::from_utf8_lossy(&out.stdout).trim().to_owned()
        }
        _ => "unknown".into(),
    }
}
async fn status(state: &AppState) -> AppResult<Value> {
    if crate::media::dubbing::echo_selected() {
        let installed = crate::media::dubbing::echo_installed();
        let gate = crate::settings::effective(&state.db, ECHO_GATE).await?;
        let enabled = gate["state"] != "paused";
        let service = echo_service_state().await;
        let health = if installed && service == "active" {
            crate::media::dubbing::echo_health().await
        } else {
            None
        };
        let healthy = enabled && health.is_some();
        let running:i64=sqlx::query_scalar("SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND (j.state='awaiting' OR (j.state IN ('running','processing') AND j.lease_until>now()) OR (w.state IN ('running','paused') AND w.generation=j.generation AND j.state IN ('running','processing')))").fetch_one(&state.db.pool).await?;
        let revision = crate::media::dubbing::echo_revision().unwrap_or_default();
        let model = if revision == "71baf9657268d85049409c857c4a977196ec8bfd" {
            "9B"
        } else if revision == "b06ca93bc5643fbf98b6d4cd3e63e67cf403eeea" {
            "2B"
        } else {
            "未知"
        };
        return Ok(
            json!({"engine":"index-echo:s2st","installed":installed,"enabled":enabled,
            "accepting_jobs":healthy,"active_jobs":running,"busy":running>0,
            "mode":"external_service","resident":health.is_some(),"gpu_loaded":if health.is_some(){Some(true)}else if service=="inactive"||service=="failed"{Some(false)}else{None},
            "service_state":service,"model":model,"model_revision":revision,"running_jobs":running,
            "gpu_reserved_bytes":health.as_ref().and_then(|h|h.get("reserved_bytes")),
            "gpu_allocated_bytes":health.as_ref().and_then(|h|h.get("allocated_bytes")),
            "gpu_peak_bytes":health.as_ref().and_then(|h|h.get("peak_allocated_bytes")),
            "translator_dtype":health.as_ref().and_then(|h|h.get("translator_dtype")),
            "cold_start_seconds":health.as_ref().and_then(|h|h.get("cold_start_seconds")),
            "last_request_seconds":health.as_ref().and_then(|h|h.get("last_request_seconds")),
            "successful_requests":health.as_ref().and_then(|h|h.get("successful_requests")),
            "failed_requests":health.as_ref().and_then(|h|h.get("failed_requests")),
            "message":if !enabled{"配音服务已暂停，新配音任务等待启动"}else if healthy{"Index-Echo S2ST 推理服务在线"}else{"Index-Echo S2ST 正在加载或尚未就绪"}}),
        );
    }
    let runtime = runtime_path(state);
    let config: Value = match tokio::fs::read(runtime.join("videoroll-control.json")).await {
        Ok(bytes) => serde_json::from_slice(&bytes).unwrap_or_else(|_| json!({})),
        Err(_) => json!({}),
    };
    let enabled = config.get("enabled").and_then(Value::as_bool) == Some(true);
    let resident = enabled && config.get("resident").and_then(Value::as_bool) == Some(true);
    let provider = config
        .get("tts_provider")
        .and_then(Value::as_str)
        .unwrap_or("voxcpm2");
    let ready = match provider {
        "moss-tts" => moss_installed(state, &runtime),
        "voxcpm2" => installed(state, &runtime),
        _ => false,
    };
    let active = active_jobs(state).await?;
    let resident_state = if resident && active == 0 {
        resident_status(&runtime).await
    } else {
        None
    };
    let loaded = if resident && active == 0 {
        Some(
            resident_state
                .as_ref()
                .is_some_and(|snapshot| snapshot.matches_provider(provider)),
        )
    } else if active > 0 {
        None
    } else {
        Some(false)
    };
    let mut result = engine_status_payload(ready, enabled, resident, active, loaded);
    result["resident_provider"] = json!(
        resident_state
            .as_ref()
            .and_then(|snapshot| snapshot.provider.clone())
    );
    let idle_released = resident_state
        .as_ref()
        .is_some_and(|s| s.idle_released && s.ready_for_provider(provider) && !s.gpu_loaded);
    result["resident_idle_released"] = json!(idle_released);
    result["moss_idle_seconds"] = json!(
        config["moss_idle_seconds"]
            .as_u64()
            .filter(|n| (15..=600).contains(n))
            .unwrap_or(60)
    );
    result["tts_provider"] = json!(provider);
    result["engine"] = json!(if provider == "moss-tts" {
        "youdub:moss-tts"
    } else {
        "youdub:voxcpm2"
    });
    result["model"] = json!(if provider == "moss-tts" {
        "MOSS-TTS-v1.5 8B"
    } else {
        "VoxCPM2"
    });
    if provider == "moss-tts" {
        result["message"] = json!(if loaded == Some(true) {
            "MOSS 8B 已驻留在 GPU，连续任务复用模型"
        } else if idle_released {
            "MOSS 8B 空闲显存已释放；CPU 参考缓存保留，下次任务自动加载"
        } else if resident {
            "MOSS 8B 正在加载；请等待显存状态更新"
        } else if ready && enabled {
            "MOSS 8B 已就绪，按任务加载并在任务结束后释放显存"
        } else if ready {
            "MOSS 8B 已停止接受新配音任务"
        } else {
            "MOSS 8B 模型、Audio Tokenizer 或 YouDub 运行环境尚未安装"
        });
    }
    if resident && active == 0 {
        if let Some(snapshot) = resident_state.as_ref() {
            if snapshot.gpu_loaded && !snapshot.matches_provider(provider) {
                let loaded_model = match snapshot.provider.as_deref() {
                    Some("moss-tts") => "MOSS 8B",
                    Some("voxcpm2") => "VoxCPM2",
                    _ => "未知模型",
                };
                let target_model = if provider == "moss-tts" {
                    "MOSS 8B"
                } else {
                    "VoxCPM2"
                };
                result["message"] = json!(format!(
                    "当前驻留进程加载的是 {loaded_model}，需要切换到 {target_model}"
                ));
            }
        }
    }
    result["parallel_phases"] = json!(crate::media::dubbing::parallel_phases_enabled());
    result["tts_auto_batch"] = json!(config["tts_auto_batch"].as_bool().unwrap_or(true));
    result["tts_batch_size"] = json!(
        config["tts_batch_size"]
            .as_u64()
            .filter(|n| (1..=32).contains(n))
            .unwrap_or(32)
    );
    result["moss_auto_batch"] = json!(config["moss_auto_batch"].as_bool().unwrap_or(true));
    result["moss_batch_size"] = json!(
        config["moss_batch_size"]
            .as_u64()
            .filter(|n| (1..=32).contains(n))
            .unwrap_or(16)
    );
    result["moss_installed"] = json!(moss_installed(state, &runtime));
    Ok(result)
}
async fn get_native(State(state): State<AppState>) -> AppResult<Json<Value>> {
    Ok(Json(status(&state).await?))
}
async fn get_settings(State(state): State<AppState>) -> AppResult<Json<Value>> {
    let native = status(&state).await?;
    // Rust scheduler and its internal worker are in this process; reporting
    // a deprecated Python systemd unit as inactive would mislead after cutover.
    let available = state.config.worker_count > 0;
    Ok(Json(json!({"native":native,"worker":{
      "state":if available{"active"}else{"inactive"},
      "available":available
    }})))
}

#[derive(Debug, Deserialize)]
struct EngineControl {
    enabled: bool,
    #[serde(default)]
    resident: Option<bool>,
    #[serde(default)]
    restart: bool,
    #[serde(default)]
    model: Option<String>,
}
fn bridge_path(state: &AppState) -> PathBuf {
    if let Some(path) = state
        .config
        .youdub_bridge
        .clone()
        .or_else(|| std::env::var_os("VIDEOROLL_V2_YOUDUB_BRIDGE").map(PathBuf::from))
    {
        return path;
    }
    // The service may be started from the repository root or from rust/.
    // Explicit deployment overrides still take precedence.
    for path in [
        "scripts/native/youdub_bridge.py",
        "../scripts/native/youdub_bridge.py",
    ] {
        let candidate = PathBuf::from(path);
        if candidate.is_file() {
            return candidate;
        }
    }
    PathBuf::from("scripts/native/youdub_bridge.py")
}
fn control_config(runtime: &Path) -> Value {
    fs::read(runtime.join("videoroll-control.json"))
        .ok()
        .and_then(|b| serde_json::from_slice(&b).ok())
        .unwrap_or_else(|| json!({}))
}
fn checked_runtime(runtime: &Path) -> AppResult<()> {
    fs::create_dir_all(runtime)?;
    let meta = fs::symlink_metadata(runtime)?;
    if !meta.is_dir() || meta.file_type().is_symlink() {
        return Err(AppError::Conflict(
            "YouDub runtime is not a normal directory".into(),
        ));
    }
    Ok(())
}
fn write_control(runtime: &Path, enabled: bool, resident: bool) -> AppResult<()> {
    let mut config = control_config(runtime);
    if !config.is_object() {
        config = json!({});
    }
    config["enabled"] = json!(enabled);
    config["resident"] = json!(resident);
    persist_control(runtime, &config)
}
fn persist_control(runtime: &Path, config: &Value) -> AppResult<()> {
    let path = runtime.join("videoroll-control.json");
    let mut tmp = tempfile::NamedTempFile::new_in(runtime)?;
    serde_json::to_writer(&mut tmp, config)
        .map_err(|e| AppError::Invalid(format!("invalid YouDub control JSON: {e}")))?;
    tmp.write_all(b"\n")?;
    tmp.as_file().sync_all()?;
    tmp.persist(&path).map_err(|err| AppError::Io(err.error))?;
    Ok(())
}
fn resident_pid(runtime: &Path) -> AppResult<Option<u32>> {
    match fs::read_to_string(runtime.join("voxcpm-resident.pid")) {
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(None),
        Err(e) => Err(e.into()),
        Ok(text) => {
            let pid: u32 = text
                .trim()
                .parse()
                .map_err(|_| AppError::Conflict("invalid resident PID file".into()))?;
            if pid < 2 {
                return Err(AppError::Conflict("unsafe resident PID".into()));
            }
            Ok(Some(pid))
        }
    }
}
// An immutable release switch must not invalidate an existing resident.
#[cfg(target_os = "linux")]
fn managed_bridge_release(path: &Path) -> Option<&Path> {
    use std::os::unix::fs::MetadataExt;
    let release = path.parent()?.parent()?.parent()?;
    if path != release.join("scripts/native/youdub_bridge.py") { return None; }
    let name = release.file_name()?.to_str()?.strip_prefix("rust-")?;
    if name.len() != 7 || !name.bytes().all(|c| c.is_ascii_hexdigit()) { return None; }
    let revision = fs::read_to_string(release.join("SOURCE_REVISION")).ok()?;
    if revision.trim().len() != 40 || !revision.trim().starts_with(name)
        || !revision.trim().bytes().all(|c| c.is_ascii_hexdigit()) { return None; }
    let tree = release.parent()?;
    if tree.file_name()?.to_str()? != "releases" { return None; }
    for entry in [tree.to_path_buf(), release.to_path_buf(), release.join("scripts"),
        release.join("scripts/native"), path.to_path_buf(), release.join("SOURCE_REVISION")] {
        let meta = fs::symlink_metadata(entry).ok()?;
        if meta.file_type().is_symlink() || meta.uid() != 0 || meta.mode() & 0o022 != 0 {
            return None;
        }
    }
    Some(tree)
}
#[cfg(target_os = "linux")]
fn same_bridge_installation(actual: &Path, expected: &Path) -> bool {
    actual == expected || managed_bridge_release(actual)
        .zip(managed_bridge_release(expected)).is_some_and(|(a,b)| a==b)
}
#[cfg(target_os = "linux")]
pub(crate) fn pid_matches(pid: u32, runtime: &Path, bridge: &Path) -> AppResult<bool> {
    use std::os::unix::{ffi::OsStrExt, fs::MetadataExt};
    if pid < 2 { return Ok(false); }
    let proc = PathBuf::from(format!("/proc/{pid}"));
    let meta = match fs::metadata(&proc) {
        Ok(m) => m,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(false),
        Err(e) => return Err(e.into()),
    };
    if meta.uid() != unsafe { libc::geteuid() } { return Ok(false); }
    let bytes = match fs::read(proc.join("cmdline")) {
        Ok(b) => b,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(false),
        Err(e) => return Err(e.into()),
    };
    let args: Vec<_> = bytes.split(|b| *b == 0).filter(|v| !v.is_empty()).collect();
    if !args.contains(&b"--serve".as_slice()) { return Ok(false); }
    let expected = fs::canonicalize(bridge)?;
    let Some(actual) = args.get(1).and_then(|v| {
        let path = Path::new(std::ffi::OsStr::from_bytes(v));
        if !path.is_absolute() { return None; }
        fs::canonicalize(path).ok()
    }) else { return Ok(false); };
    if !same_bridge_installation(&actual, &expected) { return Ok(false); }
    let root = fs::canonicalize(runtime)?;
    let environment = match fs::read(proc.join("environ")) {
        Ok(v) => v,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(false),
        Err(e) => return Err(e.into()),
    };
    Ok(environment.split(|c| *c == 0)
        .filter_map(|v| v.strip_prefix(b"VIDEOROLL_YOUDUB_RUNTIME="))
        .any(|v| fs::canonicalize(std::ffi::OsStr::from_bytes(v)).is_ok_and(|p| p == root)))
}
#[cfg(not(target_os = "linux"))]
pub(crate) fn pid_matches(_pid: u32, _runtime: &Path, _bridge: &Path) -> AppResult<bool> {
    Err(AppError::Conflict("resident process management requires Linux".into()))
}
async fn gpu_free_megabytes() -> AppResult<i64> {
    // NVIDIA driver/device initialization can briefly fail after a reboot.
    // Retry the probe, not the inference job, and never bypass the VRAM gate.
    let mut result = probe_gpu_free_megabytes().await;
    for _ in 0..2 {
        if result.is_ok() {
            break;
        }
        tokio::time::sleep(Duration::from_secs(2)).await;
        result = probe_gpu_free_megabytes().await;
    }
    result
}
async fn probe_gpu_free_megabytes() -> AppResult<i64> {
    let mut command = Command::new("nvidia-smi");
    command
        .args(["--query-gpu=memory.free", "--format=csv,noheader,nounits"])
        .kill_on_drop(true);
    let output = tokio::time::timeout(Duration::from_secs(8), command.output())
        .await
        .map_err(|_| AppError::Conflict("nvidia-smi GPU memory query timed out".into()))?
        .map_err(|e| AppError::Conflict(format!("nvidia-smi unavailable: {e}")))?;
    if !output.status.success() {
        tracing::warn!(status=%output.status,stderr=%String::from_utf8_lossy(&output.stderr).chars().take(250).collect::<String>(),"NVIDIA readiness probe failed");
        return Err(AppError::Conflict(
            "nvidia-smi GPU memory query failed".into(),
        ));
    }
    String::from_utf8_lossy(&output.stdout)
        .lines()
        .next()
        .and_then(|text| text.trim().parse().ok())
        .ok_or_else(|| AppError::Conflict("invalid GPU memory query result".into()))
}
async fn check_resident_process(runtime: &Path, bridge: &Path) -> AppResult<bool> {
    let Some(pid) = resident_pid(runtime)? else {
        // A live unowned socket must never be overwritten.
        if resident_loaded(runtime).await {
            return Err(AppError::Conflict(
                "unowned YouDub resident socket is active".into(),
            ));
        }
        return Ok(false);
    };
    if pid_matches(pid, runtime, bridge)? {
        return Ok(true);
    }
    if Path::new(&format!("/proc/{pid}")).exists() {
        let state = fs::read_to_string(format!("/proc/{pid}/stat"))
            .ok()
            .and_then(|v| v.rsplit_once(") ").map(|(_, rest)| rest.starts_with('Z')))
            .unwrap_or(false);
        if !state {
            return Err(AppError::Conflict(
                "resident PID belongs to another process".into(),
            ));
        }
    }
    Ok(false)
}
/// Only classify a dead startup using a receipt for that exact launch and
/// a structured marker written after its log offset. Old logs cannot make
/// an unrelated crash look like a transient CUDA fault.
pub(crate) async fn resident_startup_error(runtime: &Path, bridge: &Path) -> AppResult<Option<AppError>> {
    if check_resident_process(runtime, bridge).await? { return Ok(None); }
    let pid = resident_pid(runtime)?;
    let typed = (|| -> Option<bool> {
        use std::io::{Read, Seek, SeekFrom};
        let receipt: Value = serde_json::from_slice(&fs::read(runtime.join("voxcpm-resident.launch.json")).ok()?).ok()?;
        let pid = pid?;
        if receipt["pid"].as_u64()? != u64::from(pid) { return None; }
        let offset = receipt["log_start"].as_u64()?;
        let mut log = fs::File::open(runtime.join("voxcpm-resident.log")).ok()?;
        let end = log.metadata().ok()?.len();
        if end < offset { return None; }
        log.seek(SeekFrom::Start(offset.max(end.saturating_sub(8192)))).ok()?;
        let mut bytes = Vec::new();
        log.take(8192).read_to_end(&mut bytes).ok()?;
        let tail = String::from_utf8_lossy(&bytes);
        tracing::warn!(pid, detail=%tail, "YouDub resident startup failed");
        Some(crate::media::dubbing::typed_cuda_error(&tail, Some(pid)))
    })().unwrap_or(false);
    Ok(Some(AppError::Unavailable(if typed {
        "cuda_gpu_not_ready".into()
    } else {
        "YouDub resident exited during startup; see voxcpm-resident.log".into()
    })))
}
fn remove_stale_files(runtime: &Path) -> AppResult<()> {
    for name in ["voxcpm-resident.pid", "voxcpm-resident.sock", "voxcpm-resident.launch.json"] {
        let p = runtime.join(name);
        match fs::remove_file(p) {
            Ok(()) => (),
            Err(e) if e.kind() == io::ErrorKind::NotFound => (),
            Err(e) => return Err(e.into()),
        }
    }
    Ok(())
}
async fn stop_resident(runtime: &Path, bridge: &Path) -> AppResult<()> {
    let owned = check_resident_process(runtime, bridge).await?;
    if owned {
        let pid = resident_pid(runtime)?
            .ok_or_else(|| AppError::Conflict("resident PID vanished".into()))?;
        // A numeric PID can be reused; signal only the pinned kernel identity.
        use std::os::fd::{AsRawFd, FromRawFd};
        let raw = unsafe { libc::syscall(libc::SYS_pidfd_open, pid, 0) };
        if raw < 0 { return Err(io::Error::last_os_error().into()); }
        let fd = unsafe { std::os::fd::OwnedFd::from_raw_fd(raw as i32) };
        if !pid_matches(pid, runtime, bridge)? {
            return Err(AppError::Conflict("resident identity changed before stop".into()));
        }
        let exited = || {
            let mut p = libc::pollfd { fd: fd.as_raw_fd(), events: libc::POLLIN, revents: 0 };
            unsafe { libc::poll(&mut p, 1, 0) > 0 }
        };
        for signal in [libc::SIGTERM, libc::SIGKILL] {
            if exited() { break; }
            let rc = unsafe { libc::syscall(libc::SYS_pidfd_send_signal, fd.as_raw_fd(),
                signal, std::ptr::null::<libc::siginfo_t>(), 0) };
            if rc != 0 && !exited() { return Err(io::Error::last_os_error().into()); }
            for _ in 0..50 {
                if exited() { break; }
                tokio::time::sleep(Duration::from_millis(100)).await;
            }
        }
        if !exited() {
            return Err(AppError::Conflict("YouDub resident did not stop".into()));
        }
    }
    if !resident_loaded(runtime).await {
        remove_stale_files(runtime)?;
    } else {
        return Err(AppError::Conflict("resident socket still active".into()));
    }
    Ok(())
}
pub(crate) async fn start_resident(
    state: &AppState,
    runtime: &Path,
    provider_override: Option<&str>,
) -> AppResult<bool> {
    // All callers (API control and worker preload/TTS) serialize process
    // creation. No duplicate model can race between PID check and spawn.
    let launch_lock = OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(runtime.join(".videoroll-resident-start.lock"))?;
    use std::os::fd::AsRawFd;
    let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
    loop {
        if unsafe { libc::flock(launch_lock.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } == 0 {
            break;
        }
        let error = io::Error::last_os_error();
        if error.kind() != io::ErrorKind::WouldBlock {
            return Err(error.into());
        }
        if tokio::time::Instant::now() >= deadline {
            return Err(AppError::Conflict("resident startup lock busy".into()));
        }
        tokio::time::sleep(Duration::from_millis(100)).await;
    }
    let bridge = fs::canonicalize(bridge_path(state))
        .map_err(|_| AppError::Conflict("YouDub bridge is missing".into()))?;
    if !bridge.is_file() {
        return Err(AppError::Conflict("YouDub bridge is not a file".into()));
    }
    let configured = control_config(runtime);
    let provider = provider_override
        .or_else(|| configured["tts_provider"].as_str())
        .unwrap_or("voxcpm2");
    if !matches!(provider, "voxcpm2" | "moss-tts") {
        return Err(AppError::Invalid("unknown YouDub TTS provider".into()));
    }
    if provider == "moss-tts" && !moss_installed(state, runtime) {
        return Err(AppError::Conflict(
            "MOSS-TTS-v1.5 or its Audio Tokenizer is not installed".into(),
        ));
    }
    if check_resident_process(runtime, &bridge).await? {
        // MOSS may need to wait for an in-flight Demucs allocation to drain
        // before its 8B weights and audio tokenizer can be admitted.
        let ready_seconds = if provider == "moss-tts" { 1_800 } else { 180 };
        let ready_deadline = tokio::time::Instant::now() + Duration::from_secs(ready_seconds);
        loop {
            if let Some(snapshot) = resident_status(runtime).await {
                if snapshot.ready_for_provider(provider) {
                    // An idle-released resident is still ready to accept work.
                    // Python reloads weights under the exclusive GPU gate.
                    return Ok(false);
                }
                tracing::info!(provider = %provider, "replacing idle YouDub resident for pinned provider");
                stop_resident(runtime, &bridge).await?;
                break;
            }
            if let Some(error) = resident_startup_error(runtime, &bridge).await? {
                return Err(error);
            }
            if tokio::time::Instant::now() >= ready_deadline {
                return Err(AppError::Unavailable(format!(
                    "YouDub resident process did not become responsive within {ready_seconds} seconds"
                )));
            }
            // A resident PID is written before model loading starts. A missing
            // socket during that window means warm-up, not a dead process.
            tokio::time::sleep(Duration::from_millis(500)).await;
        }
    }
    let minimum_free = if provider == "moss-tts" {
        24_000
    } else {
        12_000
    };
    let free = gpu_free_megabytes().await?;
    if free < minimum_free {
        return Err(AppError::Conflict(format!(
            "GPU free VRAM is only {free} MiB; {provider} residency needs >={minimum_free} MiB"
        )));
    }
    remove_stale_files(runtime)?;
    let python = native_python(state, runtime);
    if !python.is_file() {
        return Err(AppError::Conflict("YouDub native Python is missing".into()));
    }
    let log = OpenOptions::new()
        .create(true)
        .append(true)
        .open(runtime.join("voxcpm-resident.log"))?;
    let log_start = log.metadata()?.len();
    let mut command = StdCommand::new(python);
    command
        .arg(&bridge)
        .arg("--serve")
        .env("VOXCPM_OPTIMIZE", "false")
        .env("VOXCPM_MODEL_DIR", model_path(runtime))
        .env("MOSS_TTS_MODEL_DIR", moss_model_path())
        .env("MOSS_TTS_CODEC_DIR", moss_codec_path())
        .env("VIDEOROLL_RESIDENT_TTS_PROVIDER", provider)
        .env("VIDEOROLL_YOUDUB_STATUS_PROTOCOL", "2")
        .env("VIDEOROLL_YOUDUB_RUNTIME", runtime)
        .stdin(Stdio::null())
        .stdout(Stdio::from(log.try_clone()?))
        .stderr(Stdio::from(log));
    // Match the Python original start_new_session=True: the heavy resident
    // must not inherit the Rust API's terminal/session lifecycle.
    #[cfg(unix)]
    unsafe {
        use std::os::unix::process::CommandExt;
        command.pre_exec(|| {
            if libc::setsid() == -1 {
                Err(io::Error::last_os_error())
            } else {
                Ok(())
            }
        });
    }
    let mut child = command
        .spawn()
        .map_err(|e| AppError::Conflict(format!("failed to start YouDub resident: {e}")))?;
    // Persist ownership before yielding; a canceled HTTP future must not
    // silently orphan an active GPU-resident child without a PID file.
    if let Err(err) = fs::write(runtime.join("voxcpm-resident.launch.json"),
        json!({"pid":child.id(),"log_start":log_start}).to_string()) {
        let _ = child.kill();
        let _ = child.wait();
        return Err(err.into());
    }
    if let Err(err) = fs::write(
        runtime.join("voxcpm-resident.pid"),
        format!("{}\n", child.id()),
    ) {
        let _ = child.kill();
        let _ = child.wait();
        return Err(err.into());
    }
    tokio::time::sleep(Duration::from_millis(80)).await;
    if let Some(exit) = child.try_wait()? {
        let error = resident_startup_error(runtime, &bridge).await?.unwrap_or_else(||
            AppError::Conflict(format!("YouDub resident exited during startup: {exit}")));
        remove_stale_files(runtime)?;
        return Err(error);
    }
    Ok(true)
}
async fn configure_native(
    State(state): State<AppState>,
    Json(body): Json<EngineControl>,
) -> AppResult<Json<Value>> {
    if crate::media::dubbing::echo_selected() {
        if body.resident.is_some() || ((body.restart || body.model.is_some()) && !body.enabled) {
            return Err(AppError::Invalid(
                "invalid Index-Echo service control".into(),
            ));
        }
        if body.enabled && !crate::media::dubbing::echo_installed() {
            return Err(AppError::Conflict(
                "Index-Echo runtime not installed".into(),
            ));
        }
        let runtime = std::env::var_os("VIDEOROLL_V2_INDEX_ECHO_RUNTIME")
            .map(PathBuf::from)
            .ok_or_else(|| AppError::Unavailable("Index-Echo runtime missing".into()))?;
        if !runtime.is_absolute() || runtime == Path::new("/") {
            return Err(AppError::Invalid("invalid Index-Echo runtime".into()));
        }
        tokio::fs::create_dir_all(&runtime).await?;
        let control = OpenOptions::new()
            .create(true)
            .read(true)
            .write(true)
            .truncate(false)
            .open(runtime.join(".videoroll-index-echo-control.lock"))?;
        use std::os::fd::AsRawFd;
        if unsafe { libc::flock(control.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } != 0 {
            return Err(AppError::Conflict(
                "Index-Echo service control is busy".into(),
            ));
        }
        let switching = if let Some(model) = body.model.as_deref() {
            let revision = crate::media::dubbing::echo_model_revision(model)
                .ok_or_else(|| AppError::Invalid("invalid Index-Echo model".into()))?;
            let path = PathBuf::from("/4t/ai-models").join(format!("Index-Echo-S2ST-{model}"));
            if !path.join("modeling_dubbing.py").is_file()
                || !path.join("config.json").is_file()
                || !path.join("stlm_llm").is_dir()
                || !path.join("stlm_ckpt").is_dir()
                || !path.join("cosyvoice3").is_dir()
                || (model == "9B" && !path.join("SHA256SUMS.txt").is_file())
            {
                return Err(AppError::Conflict(
                    "selected Index-Echo export not installed".into(),
                ));
            }
            crate::media::dubbing::echo_revision()? != revision
        } else {
            false
        };
        let mut tx = state.db.pool.begin().await?;
        sqlx::query("SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))")
            .execute(&mut *tx)
            .await?;
        let active:i64=sqlx::query_scalar("SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND (j.state='awaiting' OR (j.state IN ('running','processing') AND j.lease_until>now()) OR (w.state IN ('running','paused') AND w.generation=j.generation AND j.state IN ('running','processing')))").fetch_one(&mut *tx).await?;
        let claimed:i64=sqlx::query_scalar("SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND (j.state='awaiting' OR (j.state='running' AND j.lease_until>now()) OR (w.state IN ('running','paused') AND w.generation=j.generation AND (j.state='running' OR ($1 AND j.state='pending' AND j.attempts>0))))")
            .bind(switching).fetch_one(&mut *tx).await?;
        if (!body.enabled || body.restart || switching) && (active > 0 || claimed > 0) {
            return Err(AppError::Conflict(
                "配音任务正在执行或存在待恢复任务，禁止停止、重启或切换模型".into(),
            ));
        }
        // Close admission before changing a process. An interrupted request
        // leaves queued jobs waiting, never consuming attempts against a stopped model.
        sqlx::query("INSERT INTO app_settings(key,value_json,version) VALUES($1,$2,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()")
            .bind(ECHO_GATE).bind(json!({"state":"paused"})).execute(&mut *tx).await?;
        tx.commit().await?;
        // A restart must stop the old listener before publishing a new
        // starting generation: otherwise an old health response could
        // re-open admission while systemd is about to stop the process.
        let verbs = if body.restart || switching {
            vec!["stop", "start"]
        } else if body.enabled {
            vec!["start"]
        } else {
            vec!["stop"]
        };
        for verb in verbs {
            if verb == "start" && switching {
                let selected = body.model.as_deref().expect("validated model");
                let tmp = runtime.join(format!(".model-selection-{}", uuid::Uuid::new_v4()));
                tokio::fs::write(&tmp, selected).await?;
                tokio::fs::File::open(&tmp).await?.sync_all().await?;
                tokio::fs::rename(&tmp, runtime.join("model-selection")).await?;
                tokio::fs::File::open(&runtime).await?.sync_all().await?;
            }
            let mut command = Command::new("/usr/bin/systemctl");
            command.arg("--no-ask-password");
            if verb == "start" {
                command.arg("--no-block");
            }
            let output = tokio::time::timeout(
                Duration::from_secs(100),
                command.args([verb, ECHO_UNIT]).kill_on_drop(true).output(),
            )
            .await
            .map_err(|_| AppError::Unavailable("Index-Echo systemd control timed out".into()))??;
            if !output.status.success() {
                return Err(AppError::Unavailable(format!(
                    "Index-Echo systemd control rejected: {}",
                    String::from_utf8_lossy(&output.stderr)
                        .chars()
                        .take(300)
                        .collect::<String>()
                )));
            }
        }
        if body.enabled {
            sqlx::query("UPDATE app_settings SET value_json=$2,updated_at=now() WHERE key=$1")
                .bind(ECHO_GATE)
                .bind(json!({"state":"starting","generation":uuid::Uuid::new_v4()}))
                .execute(&state.db.pool)
                .await?;
        }
        drop(control);
        return Ok(Json(status(&state).await?));
    }
    if body.model.is_some() {
        return Err(AppError::Invalid(
            "model selection requires Index-Echo".into(),
        ));
    }
    let runtime = runtime_path(&state);
    // Python uses flock on this exact same file. The file guard is held
    // across model validation, busy check and process/config updates.
    let root = runtime.clone();
    let guard = tokio::task::spawn_blocking(move || {
        checked_runtime(&root)?;
        let file = OpenOptions::new()
            .create(true)
            .truncate(false)
            .read(true)
            .write(true)
            .open(root.join(".videoroll-control.lock"))?;
        file.lock()?;
        Ok::<_, AppError>(file)
    })
    .await
    .map_err(|e| AppError::Unavailable(format!("YouDub lock task crashed: {e}")))??;
    let original = control_config(&runtime);
    let old_resident = original.get("resident").and_then(Value::as_bool) == Some(true);
    let requested_resident = body.resident.unwrap_or(old_resident) && body.enabled;
    let provider = original["tts_provider"].as_str().unwrap_or("voxcpm2");
    let provider_ready = if provider == "moss-tts" {
        moss_installed(&state, &runtime)
    } else {
        installed(&state, &runtime)
    };
    if body.enabled && !provider_ready {
        return Err(AppError::Conflict(format!(
            "YouDub {provider} runtime/model is not ready"
        )));
    }
    if (!body.enabled || requested_resident != old_resident) && active_jobs(&state).await? > 0 {
        return Err(AppError::Conflict(
            "queued/running YouDub jobs must finish before disabling or changing model residency"
                .into(),
        ));
    }
    let mut started = false;
    if requested_resident {
        started = start_resident(&state, &runtime, Some(provider)).await?;
    } else {
        let source = bridge_path(&state);
        let bridge = fs::canonicalize(&source).unwrap_or(source);
        // Disabling needs the exact existing bridge identity so the PID guard
        // can never accidentally kill another process.
        stop_resident(&runtime, &bridge).await?;
    }
    if let Err(e) = write_control(&runtime, body.enabled, requested_resident) {
        if started {
            let source = bridge_path(&state);
            let bridge = fs::canonicalize(&source).unwrap_or(source);
            let _ = stop_resident(&runtime, &bridge).await;
        }
        return Err(e);
    }
    drop(guard);
    Ok(Json(status(&state).await?))
}
#[derive(Debug, Deserialize)]
struct ProviderControl {
    provider: String,
}
async fn configure_provider(
    State(state): State<AppState>,
    Json(body): Json<ProviderControl>,
) -> AppResult<Json<Value>> {
    if crate::media::dubbing::echo_selected() {
        return Err(AppError::Invalid(
            "YouDub TTS provider selection is unavailable while Index-Echo is selected".into(),
        ));
    }
    if !matches!(body.provider.as_str(), "voxcpm2" | "moss-tts") {
        return Err(AppError::Invalid(
            "provider must be voxcpm2 or moss-tts".into(),
        ));
    }
    let runtime = runtime_path(&state);
    let root = runtime.clone();
    let guard = tokio::task::spawn_blocking(move || {
        checked_runtime(&root)?;
        let file = OpenOptions::new()
            .create(true)
            .truncate(false)
            .read(true)
            .write(true)
            .open(root.join(".videoroll-control.lock"))?;
        file.lock()?;
        Ok::<_, AppError>(file)
    })
    .await
    .map_err(|e| AppError::Unavailable(format!("YouDub provider lock failed: {e}")))??;
    // Read the selected provider only after taking the same lock used by
    // resident toggles and batch updates; otherwise a stale read can restart
    // the wrong model or leave the resident process on the previous provider.
    let original = control_config(&runtime);
    let old_provider = original["tts_provider"]
        .as_str()
        .unwrap_or("voxcpm2")
        .to_owned();
    if old_provider == body.provider {
        drop(guard);
        return Ok(Json(status(&state).await?));
    }
    let ready = if body.provider == "moss-tts" {
        moss_installed(&state, &runtime)
    } else {
        installed(&state, &runtime)
    };
    if !ready {
        return Err(AppError::Conflict(format!(
            "{} model/runtime is not installed",
            body.provider
        )));
    }
    if active_jobs(&state).await? > 0 {
        return Err(AppError::Conflict(
            "queued/running dubbing jobs must finish before switching TTS provider".into(),
        ));
    }
    let was_resident =
        original["enabled"].as_bool() == Some(true) && original["resident"].as_bool() == Some(true);
    let bridge_source = bridge_path(&state);
    let bridge = fs::canonicalize(&bridge_source).unwrap_or(bridge_source);
    if was_resident {
        stop_resident(&runtime, &bridge).await?;
    }
    let mut updated = original.clone();
    if !updated.is_object() {
        updated = json!({});
    }
    updated["tts_provider"] = json!(body.provider);
    if let Err(error) = persist_control(&runtime, &updated) {
        if was_resident {
            let _ = start_resident(&state, &runtime, Some(&old_provider)).await;
        }
        return Err(error);
    }
    if was_resident {
        if let Err(error) = start_resident(&state, &runtime, Some(&body.provider)).await {
            let _ = persist_control(&runtime, &original);
            let _ = start_resident(&state, &runtime, Some(&old_provider)).await;
            return Err(error);
        }
    }
    drop(guard);
    Ok(Json(status(&state).await?))
}

#[derive(Debug, Deserialize)]
struct BatchControl {
    tts_auto_batch: bool,
    tts_batch_size: usize,
}
async fn configure_batch(
    State(state): State<AppState>,
    Json(body): Json<BatchControl>,
) -> AppResult<Json<Value>> {
    if !(1..=32).contains(&body.tts_batch_size) {
        return Err(AppError::Invalid("VoxCPM2 batch size must be 1–32".into()));
    }
    if crate::media::dubbing::echo_selected() {
        return Err(AppError::Invalid("batch settings require VoxCPM2".into()));
    }
    let runtime = runtime_path(&state);
    let root = runtime.clone();
    tokio::task::spawn_blocking(move || {
        checked_runtime(&root)?;
        let lock = OpenOptions::new()
            .create(true)
            .truncate(false)
            .read(true)
            .write(true)
            .open(root.join(".videoroll-control.lock"))?;
        lock.lock()?;
        let mut config = control_config(&root);
        if !config.is_object() {
            config = json!({});
        }
        config["tts_auto_batch"] = json!(body.tts_auto_batch);
        config["tts_batch_size"] = json!(body.tts_batch_size);
        persist_control(&root, &config)
    })
    .await
    .map_err(|e| AppError::Unavailable(format!("YouDub batch settings lock failed: {e}")))??;
    Ok(Json(status(&state).await?))
}
#[derive(Debug, Deserialize)]
struct MossBatchControl {
    moss_auto_batch: bool,
    moss_batch_size: usize,
    #[serde(default)]
    moss_idle_seconds: Option<u64>,
}
async fn configure_moss_batch(
    State(state): State<AppState>,
    Json(body): Json<MossBatchControl>,
) -> AppResult<Json<Value>> {
    if !(1..=32).contains(&body.moss_batch_size) {
        return Err(AppError::Invalid("MOSS batch size must be 1–32".into()));
    }
    if body
        .moss_idle_seconds
        .is_some_and(|n| !(15..=600).contains(&n))
    {
        return Err(AppError::Invalid(
            "MOSS idle timeout must be 15–600 seconds".into(),
        ));
    }
    if crate::media::dubbing::echo_selected() {
        return Err(AppError::Invalid(
            "MOSS batch settings require the YouDub backend".into(),
        ));
    }
    let runtime = runtime_path(&state);
    let root = runtime.clone();
    tokio::task::spawn_blocking(move || {
        checked_runtime(&root)?;
        let lock = OpenOptions::new()
            .create(true)
            .truncate(false)
            .read(true)
            .write(true)
            .open(root.join(".videoroll-control.lock"))?;
        lock.lock()?;
        let mut config = control_config(&root);
        if !config.is_object() {
            config = json!({});
        }
        config["moss_auto_batch"] = json!(body.moss_auto_batch);
        config["moss_batch_size"] = json!(body.moss_batch_size);
        if let Some(seconds) = body.moss_idle_seconds {
            config["moss_idle_seconds"] = json!(seconds);
        }
        persist_control(&root, &config)
    })
    .await
    .map_err(|e| AppError::Unavailable(format!("MOSS batch settings lock failed: {e}")))??;
    Ok(Json(status(&state).await?))
}
pub fn router() -> Router<AppState> {
    Router::new()
        .route("/settings/dubbing", get(get_settings))
        .route(
            "/settings/dubbing/batch",
            axum::routing::put(configure_batch),
        )
        .route(
            "/settings/dubbing/moss-batch",
            axum::routing::put(configure_moss_batch),
        )
        .route(
            "/settings/dubbing/provider",
            axum::routing::put(configure_provider),
        )
        .route(
            "/settings/dubbing/native",
            get(get_native).put(configure_native),
        )
}
#[cfg(test)]
mod tests {
    use super::*;
    #[cfg(target_os = "linux")]
    #[test]
    fn resident_bridge_rejects_unmanaged_sibling_and_foreign_installation() {
        let a=Path::new("/opt/videoroll/releases/rust-1234567/scripts/native/youdub_bridge.py");
        assert!(same_bridge_installation(a,a));
        assert!(!same_bridge_installation(a,Path::new("/tmp/rust-1234567/scripts/native/youdub_bridge.py")));
        assert!(!same_bridge_installation(a,Path::new("/opt/videoroll/releases/rust-1234568/scripts/native/other.py")));
        assert!(!pid_matches(0,Path::new("/tmp"),a).unwrap());
    }
    #[cfg(target_os = "linux")]
    #[test]
    fn managed_sibling_releases_accept_only_trusted_paths() {
        // Release staging is root-owned; don't simulate trust under a
        // non-root test account.
        if unsafe { libc::geteuid() } != 0 { return; }
        let temp=tempfile::tempdir().unwrap();
        let tree=temp.path().join("releases");
        let make=|name:&str| {
            let dir=tree.join(format!("rust-{name}"));
            let path=dir.join("scripts/native/youdub_bridge.py");
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(&path,b"# fixture").unwrap();
            fs::write(dir.join("SOURCE_REVISION"),format!("{name}{}\n","0".repeat(33))).unwrap();
            path
        };
        let old=make("1234567");
        let new=make("1234568");
        assert!(same_bridge_installation(&old,&new));
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(&old,fs::Permissions::from_mode(0o666)).unwrap();
        assert!(!same_bridge_installation(&old,&new));
    }
    #[test]
    fn busy_is_not_a_successful_gpu_ping() {
        let v = engine_status_payload(true, true, true, 2, None);
        assert_eq!(v["active_jobs"], 2);
        assert_eq!(v["gpu_loaded"], Value::Null);
        assert_eq!(v["accepting_jobs"], true);
    }
    #[test]
    fn disabled_runtime_never_claims_gpu_loaded() {
        let v = engine_status_payload(true, false, false, 0, Some(false));
        assert_eq!(v["accepting_jobs"], false);
        assert_eq!(v["resident"], false);
    }
    #[test]
    fn original_control_requires_enabled_but_preserves_unspecified_resident() {
        let v: EngineControl = serde_json::from_value(json!({"enabled":true})).unwrap();
        assert!(v.enabled);
        assert_eq!(v.resident, None);
        let v: EngineControl =
            serde_json::from_value(json!({"enabled":false,"resident":true})).unwrap();
        assert!(!v.enabled);
        assert_eq!(v.resident, Some(true));
    }
    #[test]
    fn resident_snapshot_matches_only_the_loaded_provider() {
        let moss = ResidentSnapshot {
            provider: Some("moss-tts".into()),
            gpu_loaded: true,
            idle_released: false,
        };
        assert!(moss.matches_provider("moss-tts"));
        assert!(!moss.matches_provider("voxcpm2"));
        let unknown = ResidentSnapshot {
            provider: None,
            gpu_loaded: true,
            idle_released: false,
        };
        assert!(!unknown.matches_provider("moss-tts"));
        let unloaded = ResidentSnapshot {
            provider: Some("moss-tts".into()),
            gpu_loaded: false,
            idle_released: true,
        };
        assert!(!unloaded.matches_provider("moss-tts"));
        assert!(unloaded.ready_for_provider("moss-tts"));
        assert!(!unloaded.ready_for_provider("voxcpm2"));
    }
    #[test]
    fn original_control_rejects_missing_or_nonboolean_enabled() {
        assert!(serde_json::from_value::<EngineControl>(json!({"resident":true})).is_err());
        assert!(serde_json::from_value::<EngineControl>(json!({"enabled":"yes"})).is_err());
    }
}
