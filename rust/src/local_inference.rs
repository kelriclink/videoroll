//! Narrow model subprocess boundary. Rust owns all workflow and database state.
use crate::{AppError, AppResult};
use serde_json::{Value, json};
use std::{
    path::{Path, PathBuf},
    process::Stdio,
    sync::atomic::{AtomicU64, Ordering},
    time::Duration,
};
use tokio::{
    io::{AsyncReadExt, AsyncWriteExt},
    process::{Child, ChildStdin, ChildStdout, Command},
    sync::{Mutex, Semaphore},
    time::Instant,
};
const MAX_REQUEST: usize = 256 * 1024;
const MAX_RESPONSE: usize = 12 * 1024 * 1024;
// INT8 OpenVINO can use two resident pipelines on A380. FP16 and all
// other GPU models acquire both permits and remain single-instance.
static EXCHANGE_GATE: Semaphore = Semaphore::const_new(2);
static CPU_EXCHANGE_GATE: Mutex<()> = Mutex::const_new(());
static SESSIONS: Mutex<Vec<Session>> = Mutex::const_new(Vec::new());
static NEXT_ID: AtomicU64 = AtomicU64::new(1);
// CUDA ASR has an independent exchange and resident pool, so it can run
// concurrently with OpenVINO ASR/VAD on another accelerator.
static CUDA_EXCHANGE_GATE: Mutex<()> = Mutex::const_new(());
static CUDA_SESSION: Mutex<Option<Session>> = Mutex::const_new(None);

struct Session {
    key: Value,
    id: u64,
    child: Child,
    stdin: ChildStdin,
    stdout: ChildStdout,
    last_used: Instant,
    idle_task: Option<tokio::task::AbortHandle>,
    idle_generation: u64,
}
fn unavailable(message: &str) -> AppError {
    AppError::Unavailable(message.into())
}
fn parse_idle_timeout(value: Option<&str>) -> u64 {
    value
        .and_then(|value| value.parse::<u64>().ok())
        .unwrap_or(300)
        .clamp(1, 600)
}
fn idle_timeout() -> Duration {
    Duration::from_secs(parse_idle_timeout(
        std::env::var("VIDEOROLL_V2_LOCAL_INFERENCE_IDLE_SECONDS")
            .ok()
            .as_deref(),
    ))
}
fn is_cpu(model: &Value) -> bool {
    let device = model["device"]
        .as_str()
        .unwrap_or("")
        .trim()
        .to_ascii_uppercase();
    matches!(
        device.as_str(),
        "CPU" | "OPENVINO" | "OPENVINO:" | "OPENVINO:CPU"
    )
}
fn is_probe(model: &Value) -> bool {
    model["kind"] == "devices"
}
fn is_vad(model: &Value) -> bool {
    model["kind"] == "vad" && is_cpu(model)
}

fn pool_capacity() -> usize {
    std::env::var("VIDEOROLL_V2_LOCAL_INFERENCE_POOL_SIZE")
        .ok()
        .and_then(|s| s.parse::<usize>().ok())
        .unwrap_or(2)
        .clamp(1, 2)
}
fn session_idle_timeout(model: &Value) -> Duration {
    if is_vad(model) {
        return Duration::from_secs(60);
    }
    if is_cpu(model) {
        return idle_timeout();
    }
    Duration::from_secs(
        std::env::var("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_IDLE_SECONDS")
            .ok()
            .and_then(|s| s.parse::<u64>().ok())
            .unwrap_or(idle_timeout().as_secs().min(30))
            .clamp(1, 600),
    )
}
fn conflicts(old: &Value, new: &Value) -> bool {
    // Two independent children may hold the same model identity. Different
    // accelerator models still conflict so they cannot evict/wait on each
    // other's device admission slots.
    old != new && (old["kind"] == new["kind"] || (!is_cpu(old) && !is_cpu(new)))
}
fn openvino_parallel_concurrency() -> u32 {
    std::env::var("VIDEOROLL_V2_OPENVINO_CONCURRENCY")
        .ok()
        .and_then(|s| s.parse::<u32>().ok())
        .unwrap_or(1)
        .clamp(1, 2)
}
fn is_int8_openvino_request(request: &Value) -> bool {
    request["kind"] == "asr"
        && request["engine"] == "openvino"
        && request["model_path"]
            .as_str()
            .and_then(|p| Path::new(p).file_name())
            .and_then(|p| p.to_str())
            .is_some_and(|name| name.to_ascii_lowercase().contains("int8"))
}
fn openvino_gpu_permits_with(request: &Value, concurrency: u32) -> u32 {
    if request["kind"] == "vad" {
        0
    } else if concurrency >= 2 && is_int8_openvino_request(request) {
        1
    } else {
        2
    }
}
pub(crate) fn openvino_gpu_permits(request: &Value) -> u32 {
    openvino_gpu_permits_with(request, openvino_parallel_concurrency())
}
pub(crate) fn openvino_model_max_concurrency(model_path: &str) -> u32 {
    if openvino_parallel_concurrency() >= 2
        && Path::new(model_path)
            .file_name()
            .and_then(|p| p.to_str())
            .is_some_and(|name| name.to_ascii_lowercase().contains("int8"))
    {
        2
    } else {
        1
    }
}
fn should_retain_session(already_idle_same: bool, idle_role_count: usize, capacity: usize) -> bool {
    // Keep a warm child even while a sibling is executing or waiting.
    // One idle child per identity bounds memory, including during a burst.
    !already_idle_same && idle_role_count < capacity
}
fn parse_gpu_lock_slots(value: Option<&str>) -> u8 {
    value
        .and_then(|value| value.parse::<u8>().ok())
        .unwrap_or(1)
        .clamp(1, 8)
}
fn gpu_lock_slots() -> u8 {
    parse_gpu_lock_slots(
        std::env::var("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_SLOTS")
            .ok()
            .as_deref(),
    )
}
fn gpu_lock_path() -> AppResult<PathBuf> {
    let path = std::env::var_os("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_LOCK")
        .map(PathBuf::from)
        .or_else(|| {
            std::env::var_os("VIDEOROLL_V2_STORAGE_ROOT")
                .map(|p| PathBuf::from(p).join(".local-inference-gpu.lock"))
        })
        .ok_or_else(|| unavailable("local inference GPU lock path is not configured"))?;
    if !path.is_absolute() {
        return Err(AppError::Invalid(
            "GPU lock must use an absolute path".into(),
        ));
    }
    Ok(path)
}
async fn model_identity(request: &Value) -> AppResult<Value> {
    let mut key = json!({});
    for field in [
        "kind",
        "engine",
        "model_path",
        "device",
        "compute_type",
        "device_index",
        "bridge_revision",
        "model_revision",
        "cpu_threads",
        "num_workers",
    ] {
        key[field] = request[field].clone();
    }
    if let Some(path) = request["model_path"].as_str() {
        let meta = tokio::fs::metadata(path).await?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::MetadataExt;
            // Atomic model replacement changes the directory inode. Changes to
            // files inside a live model are not supported during inference.
            key["directory_revision"] =
                json!([meta.dev(), meta.ino(), meta.mtime(), meta.mtime_nsec()]);
        }
    }
    Ok(key)
}
impl Session {
    fn spawn(key: Value, executable: &Path, lock: &Path) -> AppResult<Self> {
        let mut cmd = Command::new(executable);
        cmd.env_clear();
        let cuda = key["model"]["engine"] == "cuda-whisper";
        if cuda {
            let script = native_runtime_root(
                "VIDEOROLL_V2_CUDA_ASR_BRIDGE",
                "/opt/videoroll/current/scripts/native/cuda_asr.py",
            )?;
            cmd.arg("-u").arg(script);
        }
        cmd.arg("--serve");

        for name in [
            "PATH",
            "LD_LIBRARY_PATH",
            "HOME",
            "LANG",
            "LC_ALL",
            "CUDA_VISIBLE_DEVICES",
            "ONEAPI_DEVICE_SELECTOR",
            "ZE_AFFINITY_MASK",
        ] {
            if let Some(v) = std::env::var_os(name) {
                cmd.env(name, v);
            }
        }
        if cuda {
            let libroot = native_runtime_root(
                "VIDEOROLL_V2_CUDA_LIBRARY_ROOT",
                "/DATA/youdub-runtime/venv/lib/python3.12/site-packages/nvidia",
            )?;
            let libraries = std::env::join_paths([
                libroot.join("cublas/lib"),
                libroot.join("cudnn/lib"),
                libroot.join("cuda_runtime/lib"),
                libroot.join("nvjitlink/lib"),
            ])
            .map_err(|_| AppError::Invalid("invalid CUDA library path".into()))?;
            let root = native_runtime_root("SUBTITLE_WHISPER_MODEL_DIR", "/models/whisper")?;
            cmd.env("LD_LIBRARY_PATH", libraries)
                .env("VIDEOROLL_CUDA_ASR_MODEL_ROOT", root)
                .env("VIDEOROLL_CUDA_ASR_GPU_LOCK", lock)
                .env(
                    "VIDEOROLL_CUDA_ASR_OVERLAP",
                    if crate::asr_broker::cuda_overlap_enabled() {
                        "1"
                    } else {
                        "0"
                    },
                )
                .env(
                    "VIDEOROLL_CUDA_ASR_ADAPTIVE",
                    if crate::asr_broker::cuda_adaptive_enabled() {
                        "1"
                    } else {
                        "0"
                    },
                )
                .env("OMP_NUM_THREADS", "4")
                .env("OPENBLAS_NUM_THREADS", "1")
                .env("PYTHONNOUSERSITE", "1");
        } else {
            let ov = native_runtime_root(
                "VIDEOROLL_V2_OPENVINO_RUNTIME",
                "/opt/videoroll/runtime/openvino-2026.4.1",
            )?;
            let vad = native_runtime_root(
                "VIDEOROLL_V2_SILERO_RUNTIME",
                "/opt/videoroll/runtime/silero-v6-ort-1.30.0",
            )?;
            let libraries = std::env::join_paths([
                ov.join("runtime/3rdparty/tbb/lib"),
                ov.join("runtime/lib/intel64"),
            ])
            .map_err(|_| AppError::Invalid("invalid native inference library path".into()))?;
            cmd.env("OPENVINO_INSTALL_DIR", &ov)
                .env("VIDEOROLL_OPENVINO_RUNTIME", &ov)
                .env("VIDEOROLL_SILERO_RUNTIME", &vad)
                .env("LD_LIBRARY_PATH", libraries);
            if let Some(cache) = std::env::var_os("VIDEOROLL_V2_LOCAL_INFERENCE_CACHE_DIR") {
                cmd.env("VIDEOROLL_OPENVINO_CACHE_DIR", cache);
            }
            if let Some(bridge) = std::env::var_os("VIDEOROLL_V2_LOCAL_INFERENCE_METRICS_BRIDGE") {
                cmd.env("VIDEOROLL_OPENVINO_METRICS_BRIDGE", bridge);
            }
        }
        cmd.env("HF_HUB_OFFLINE", "1")
            .env("TRANSFORMERS_OFFLINE", "1")
            .env("VIDEOROLL_LOCAL_GPU_LOCK", lock)
            .env("VIDEOROLL_LOCAL_GPU_SLOTS", gpu_lock_slots().to_string())
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(if cuda {
                Stdio::inherit()
            } else {
                Stdio::null()
            })
            .kill_on_drop(true);
        #[cfg(target_os = "linux")]
        unsafe {
            let parent = libc::getpid();
            cmd.pre_exec(move || {
                if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL) != 0 {
                    return Err(std::io::Error::last_os_error());
                }
                if libc::getppid() != parent {
                    return Err(std::io::Error::other("inference parent exited"));
                }
                Ok(())
            });
        }
        let mut child = cmd.spawn()?;
        let stdin = child
            .stdin
            .take()
            .ok_or_else(|| unavailable("local inference stdin absent"))?;
        let stdout = child
            .stdout
            .take()
            .ok_or_else(|| unavailable("local inference stdout absent"))?;
        Ok(Self {
            key,
            id: NEXT_ID.fetch_add(1, Ordering::Relaxed),
            child,
            stdin,
            stdout,
            last_used: Instant::now(),
            idle_task: None,
            idle_generation: 0,
        })
    }
    async fn exchange(&mut self, input: &[u8]) -> AppResult<Value> {
        self.stdin.write_u32(input.len() as u32).await?;
        self.stdin.write_all(input).await?;
        self.stdin.flush().await?;
        let n = self.stdout.read_u32().await? as usize;
        if n == 0 || n > MAX_RESPONSE {
            return Err(unavailable("local inference output frame invalid"));
        }
        let mut data = vec![0; n];
        self.stdout.read_exact(&mut data).await?;
        let envelope: Value = serde_json::from_slice(&data)
            .map_err(|_| unavailable("local inference output schema invalid"))?;
        if envelope["ok"] != json!(true) {
            if self.key["model"]["engine"] == "cuda-whisper"
                && envelope["error"] == "cuda_gpu_not_ready"
            {
                return Err(unavailable("cuda_gpu_not_ready"));
            }
            return Err(unavailable(
                "local model inference failed (check runtime, model and device)",
            ));
        }
        envelope
            .get("result")
            .cloned()
            .ok_or_else(|| unavailable("local inference response missing result"))
    }
}
fn monitor_idle(id: u64, generation: u64, idle: Duration) -> tokio::task::AbortHandle {
    tokio::spawn(async move {
        tokio::time::sleep(idle).await;
        let mut pool = SESSIONS.lock().await;
        if let Some(index) = pool
            .iter()
            .position(|s| s.id == id && s.idle_generation == generation)
        {
            let mut expired = pool.remove(index);
            let _ = expired.child.kill().await;
        }
    })
    .abort_handle()
}
async fn evict(mut session: Session) {
    if let Some(task) = session.idle_task.take() {
        task.abort();
    }
    let _ = session.child.kill().await;
}
fn env(key: &str, default: &str) -> String {
    std::env::var(key)
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| default.into())
}
fn native_runtime_root(key: &str, default: &str) -> AppResult<PathBuf> {
    let p = std::env::var_os(key)
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(default));
    if !p.is_absolute() {
        return Err(AppError::Invalid(
            "native inference runtime must use absolute paths".into(),
        ));
    }
    Ok(p)
}
fn native_supported(request: &Value) -> bool {
    match request["kind"].as_str() {
        Some("vad" | "devices") => true,
        Some("asr") => request["engine"] == "openvino",
        Some("embedding") => request["device"]
            .as_str()
            .is_some_and(|s| s.to_ascii_lowercase().starts_with("openvino")),
        _ => false,
    }
}
pub fn runtime_revision() -> Value {
    if let Some(executable) = std::env::var_os("VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE") {
        json!({"backend":"native-openvino-v1","executable":PathBuf::from(executable),
            "openvino":std::env::var("VIDEOROLL_V2_OPENVINO_RUNTIME").unwrap_or_else(|_| "/opt/videoroll/runtime/openvino-2026.4.1".into()),
            "silero":std::env::var("VIDEOROLL_V2_SILERO_RUNTIME").unwrap_or_else(|_| "/opt/videoroll/runtime/silero-v6-ort-1.30.0".into())})
    } else {
        Value::Null
    }
}
pub fn configured() -> bool {
    std::env::var_os("VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE").is_some()
}
pub async fn model_path(root: &Path, model: &str, embedding: bool) -> AppResult<PathBuf> {
    let root = tokio::fs::canonicalize(root)
        .await
        .map_err(|_| AppError::Unavailable("local model directory missing".into()))?;
    if !root.is_dir() || !root.is_absolute() {
        return Err(AppError::Invalid("invalid model root".into()));
    }
    let candidate = if embedding {
        let name: String = model
            .replace(['/', '\\'], "--")
            .chars()
            .map(|c| {
                if c.is_alphanumeric() || "._-".contains(c) {
                    c
                } else {
                    '-'
                }
            })
            .take(96)
            .collect();
        if name.is_empty() || name == "." || name == ".." {
            return Err(AppError::Invalid("invalid embedding model name".into()));
        }
        root.join(name)
    } else if Path::new(model).is_absolute() {
        PathBuf::from(model)
    } else {
        let name = model.replace(['/', '\\'], "--");
        if name == "." || name == ".." || name.is_empty() {
            return Err(AppError::Invalid("invalid ASR model name".into()));
        }
        root.join(name)
    };
    let path = tokio::fs::canonicalize(candidate)
        .await
        .map_err(|_| AppError::Unavailable("local model not downloaded".into()))?;
    if !path.is_dir() || !path.starts_with(&root) || path == root {
        return Err(AppError::Invalid(
            "local model outside configured root".into(),
        ));
    }
    Ok(path)
}
pub fn cuda_configured() -> bool {
    Path::new(&env(
        "VIDEOROLL_V2_CUDA_ASR_PYTHON",
        "/DATA/videoroll-cuda-asr/venv/bin/python",
    ))
    .is_file()
        && Path::new(&env(
            "VIDEOROLL_V2_CUDA_ASR_BRIDGE",
            "/opt/videoroll/current/scripts/native/cuda_asr.py",
        ))
        .is_file()
}
pub async fn asr_settings(engine: &str, model: &str, settings: &Value) -> AppResult<Value> {
    if engine == "cuda-whisper" {
        let executable = native_runtime_root(
            "VIDEOROLL_V2_CUDA_ASR_PYTHON",
            "/DATA/videoroll-cuda-asr/venv/bin/python",
        )?;
        let bridge = native_runtime_root(
            "VIDEOROLL_V2_CUDA_ASR_BRIDGE",
            "/opt/videoroll/current/scripts/native/cuda_asr.py",
        )?;
        if !executable.is_file() || !bridge.is_file() {
            return Err(unavailable("CUDA Whisper runtime not installed"));
        }
        let root = PathBuf::from(env("SUBTITLE_WHISPER_MODEL_DIR", "/models/whisper"));
        let path = model_path(&root, model, false).await?;
        if !path.join("model.bin").is_file() || !path.join("config.json").is_file() {
            return Err(AppError::Invalid(
                "CUDA Whisper requires a CTranslate2 model directory".into(),
            ));
        }
        let device_index = settings["cuda_device_index"].as_i64().unwrap_or(0);
        if device_index != 0 {
            return Err(AppError::Invalid(
                "CUDA Whisper v1 supports device index 0".into(),
            ));
        }
        let precision = settings["cuda_compute_type"].as_str().unwrap_or("float16");
        if !matches!(precision, "float16" | "int8_float16") {
            return Err(AppError::Invalid(
                "unsupported CUDA Whisper compute type".into(),
            ));
        }
        let model_file = tokio::fs::metadata(path.join("model.bin")).await?;
        let bridge_bytes = tokio::fs::read(&bridge).await?;
        use sha2::{Digest, Sha256};
        use std::os::unix::fs::MetadataExt;
        return Ok(
            json!({"kind":"asr","engine":engine,"model_path":path,"device":"cuda","device_index":device_index,
            "model_revision":[model_file.dev(),model_file.ino(),model_file.len(),model_file.mtime(),model_file.mtime_nsec()],
            "bridge_revision":hex::encode(Sha256::digest(bridge_bytes)),
            "compute_type":precision,"num_beams":settings["cuda_num_beams"].as_i64().unwrap_or(1).clamp(1,8),
            "batch_size":settings["cuda_batch_size"].as_i64().unwrap_or(4),
            "auto_batch":settings["cuda_auto_batch"].as_bool().unwrap_or(true),
            "vad_enabled":settings["cuda_vad_enabled"].as_bool().unwrap_or(true),
            "vad_threshold":settings["cuda_vad_threshold"].as_f64().unwrap_or(0.5).clamp(0.1,0.95),
            "vad_min_silence_duration_ms":settings["cuda_vad_min_silence_ms"].as_i64().unwrap_or(400).clamp(50,5000),
            "vad_speech_pad_ms":settings["cuda_vad_speech_pad_ms"].as_i64().unwrap_or(400).clamp(0,2000),
            "vad_min_speech_duration_ms":settings["cuda_vad_min_speech_ms"].as_i64().unwrap_or(0).clamp(0,1000),
            "language_detection_threshold":settings["cuda_language_detection_threshold"].as_f64().unwrap_or(0.5).clamp(0.1,0.99),
            "language_detection_segments":settings["cuda_language_detection_segments"].as_i64().unwrap_or(3).clamp(1,10),
            "hallucination_silence_threshold":settings["cuda_hallucination_silence_threshold"].as_f64().unwrap_or(2.0).clamp(0.5,5.0),
            "batch_checkpoint_enabled":settings["cuda_batch_checkpoint_enabled"].as_bool().unwrap_or(true),
            "multilingual":settings["cuda_multilingual"].as_bool().unwrap_or(false),
            "encoder_retry_enabled":settings["cuda_encoder_retry_enabled"].as_bool().unwrap_or(false),
            "idle_unload_seconds":settings["cuda_idle_unload_seconds"].as_u64().unwrap_or(0).min(300),
            "repetition_penalty":settings["cuda_repetition_penalty"].as_f64().unwrap_or(1.0).clamp(1.0,1.5),
            "no_repeat_ngram_size":settings["cuda_no_repeat_ngram_size"].as_i64().unwrap_or(0).clamp(0,10),
            "hotwords":settings["cuda_hotwords"].as_str().unwrap_or(""),
            "initial_prompt":settings["cuda_initial_prompt"].as_str().unwrap_or(""),
            "retry_low_confidence":settings["cuda_retry_low_confidence"].as_bool().unwrap_or(true),
            "retry_beam_size":settings["cuda_retry_beam_size"].as_i64().unwrap_or(3).clamp(2,5)}),
        );
    }
    if !configured() {
        return Err(AppError::Unavailable(
            "local inference runtime is not configured".into(),
        ));
    }
    let root = PathBuf::from(env("SUBTITLE_WHISPER_MODEL_DIR", "/models/whisper"));
    let path = model_path(&root, model, false).await?;
    let device = if engine == "openvino" {
        settings["openvino_device"]
            .as_str()
            .unwrap_or("GPU")
            .to_owned()
    } else {
        env("SUBTITLE_WHISPER_DEVICE", "cpu")
    };
    let n = |k: &str, default: i64| {
        env(k, &default.to_string())
            .parse::<i64>()
            .unwrap_or(default)
            .clamp(0, 128)
    };
    Ok(
        json!({"kind":"asr","engine":engine,"model_path":path,"device":device,
       "compute_type":env("SUBTITLE_WHISPER_COMPUTE_TYPE","int8"),
       "cpu_threads":n("SUBTITLE_WHISPER_CPU_THREADS",0),"num_workers":n("SUBTITLE_WHISPER_NUM_WORKERS",1).max(1),
       "num_beams":settings["openvino_num_beams"].as_i64().unwrap_or(1).clamp(1,32),
       "max_new_tokens":settings["openvino_max_new_tokens"].as_i64().unwrap_or(448).clamp(1,2048),
       "vad_enabled":settings["openvino_vad_enabled"].as_bool().unwrap_or(true),
       "vad_threshold":settings["openvino_vad_threshold"].as_f64().unwrap_or(0.5).clamp(0.1,0.95)}),
    )
}
pub(crate) async fn resident_snapshot() -> (Value, Value) {
    fn entry(s: &Session) -> Value {
        let model = &s.key["model"];
        json!({"pid":s.child.id(),"model":model["model_path"].as_str().and_then(|p|Path::new(p).file_name()).and_then(|p|p.to_str()),
            "kind":model["kind"],"device":model["device"],"idle_seconds":s.last_used.elapsed().as_secs()})
    }
    let ov = match SESSIONS.try_lock() {
        Ok(mut pool) => json!(
            pool.iter_mut()
                .filter_map(|s| if matches!(s.child.try_wait(), Ok(None)) {
                    Some(entry(s))
                } else {
                    None
                })
                .collect::<Vec<_>>()
        ),
        Err(_) => Value::Null,
    };
    let cuda = match CUDA_SESSION.try_lock() {
        Ok(mut pool) => json!(
            pool.as_mut()
                .and_then(|s| if matches!(s.child.try_wait(), Ok(None)) {
                    Some(entry(s))
                } else {
                    None
                })
                .into_iter()
                .collect::<Vec<_>>()
        ),
        Err(_) => Value::Null,
    };
    (ov, cuda)
}
pub(crate) fn cuda_idle_seconds() -> u64 {
    std::env::var("VIDEOROLL_V2_CUDA_ASR_IDLE_SECONDS")
        .ok()
        .and_then(|v| v.parse::<u64>().ok())
        .unwrap_or(300)
        .clamp(30, 900)
}
async fn invoke_cuda(request: &Value, timeout: Duration) -> AppResult<Value> {
    let executable = native_runtime_root(
        "VIDEOROLL_V2_CUDA_ASR_PYTHON",
        "/DATA/videoroll-cuda-asr/venv/bin/python",
    )?;
    let runtime =
        native_runtime_root("VIDEOROLL_V2_YOUDUB_RUNTIME", "/DATA/videoroll-rust-youdub")?;
    let lock = runtime.join(".videoroll-native-gpu.lock");
    let bridge = native_runtime_root(
        "VIDEOROLL_V2_CUDA_ASR_BRIDGE",
        "/opt/videoroll/current/scripts/native/cuda_asr.py",
    )?;
    let input = serde_json::to_vec(request)
        .map_err(|_| AppError::Invalid("CUDA ASR request invalid".into()))?;
    if input.len() > MAX_REQUEST {
        return Err(AppError::Invalid("CUDA ASR request too large".into()));
    }
    tokio::time::timeout(timeout.clamp(Duration::from_secs(1),Duration::from_secs(1800)),async{
        let _gate=CUDA_EXCHANGE_GATE.lock().await;
        let key=json!({"model":model_identity(request).await?,"executable":executable,"bridge":bridge,"gpu_lock":lock});
        let previous=CUDA_SESSION.lock().await.take();
        let mut session=match previous{
            Some(mut s) if s.key==key => {
                if let Some(t)=s.idle_task.take(){t.abort();}
                if s.child.try_wait()?.is_none(){s}else{Session::spawn(key,&executable,&lock)?}
            }
            Some(s)=>{evict(s).await;Session::spawn(key,&executable,&lock)?}
            None=>Session::spawn(key,&executable,&lock)?,
        };
        let result=session.exchange(&input).await?;
        session.last_used=Instant::now();
        let generation=NEXT_ID.fetch_add(1,Ordering::Relaxed);
        session.idle_generation=generation;
        let unload_seconds = request["idle_unload_seconds"].as_u64().unwrap_or(0);
        session.idle_task=Some(tokio::spawn(async move{
            let seconds=cuda_idle_seconds();
            let deadline=tokio::time::Instant::now()+Duration::from_secs(seconds);
            if (15..=300).contains(&unload_seconds) && unload_seconds < seconds {
                tokio::time::sleep(Duration::from_secs(unload_seconds)).await;
                // Retry deferred unloads until eviction or a new request.
                while tokio::time::Instant::now() < deadline {
                    if let Ok(_gate)=CUDA_EXCHANGE_GATE.try_lock() {
                        let mut pool=CUDA_SESSION.lock().await;
                        let Some(s)=pool.as_mut().filter(|s|s.idle_generation==generation) else { return; };
                        let payload=br#"{"kind":"unload"}"#;
                        match tokio::time::timeout(Duration::from_secs(12),s.exchange(payload)).await {
                            Ok(Ok(status)) if status["loaded"] == false => break,
                            Ok(Ok(_)) => {},
                            _ => {
                                if let Some(mut s)=pool.take(){let _=s.child.kill().await;}
                                return;
                            }
                        }
                    }
                    tokio::time::sleep_until((tokio::time::Instant::now()+Duration::from_secs(5)).min(deadline)).await;
                }
            }
            tokio::time::sleep_until(deadline).await;
            let mut pool=CUDA_SESSION.lock().await;
            if pool.as_ref().is_some_and(|s|s.idle_generation==generation){
                if let Some(mut s)=pool.take(){let _=s.child.kill().await;}
            }
        }).abort_handle());
        *CUDA_SESSION.lock().await=Some(session);
        Ok(result)
    }).await.map_err(|_|unavailable("CUDA ASR deadline exceeded (inference or GPU admission)"))?
}
pub(crate) async fn cuda_runtime_status() -> Value {
    let Ok(_gate) = CUDA_EXCHANGE_GATE.try_lock() else {
        return json!({"available":true,"resident":true,"busy":true});
    };
    let Ok(mut pool) = CUDA_SESSION.try_lock() else {
        return json!({"available":true,"resident":true,"busy":true});
    };
    let Some(session) = pool.as_mut() else {
        return json!({"available":true,"resident":false,"loaded":false});
    };
    match session.child.try_wait() {
        Ok(None) => {}
        _ => return json!({"available":false,"resident":false,"loaded":false}),
    }
    let mut request = session.key["model"].clone();
    request["kind"] = json!("status");
    let Ok(input) = serde_json::to_vec(&request) else {
        return json!({"available":false,"resident":true,"error":"status_request_invalid"});
    };
    match session.exchange(&input).await {
        Ok(status) => status,
        Err(_) => json!({"available":false,"resident":true,"error":"status_unavailable"}),
    }
}

pub async fn invoke(request: &Value, timeout: Duration) -> AppResult<Value> {
    if matches!(request["kind"].as_str(), Some("asr" | "vad")) {
        return crate::asr_broker::invoke(request, timeout).await;
    }
    invoke_direct(request, timeout).await
}
// Only the child broker uses this entry for local ASR/VAD.
pub(crate) async fn invoke_direct(request: &Value, timeout: Duration) -> AppResult<Value> {
    if request["kind"] == "asr" && request["engine"] == "cuda-whisper" {
        return invoke_cuda(request, timeout).await;
    }
    if !native_supported(request) {
        return Err(AppError::Invalid(
            "unsupported local inference backend; use OpenVINO".into(),
        ));
    }
    let executable = PathBuf::from(
        std::env::var_os("VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE")
            .ok_or_else(|| unavailable("native inference executable not configured"))?,
    );
    if !executable.is_absolute() {
        return Err(AppError::Invalid(
            "local inference executable must use absolute path".into(),
        ));
    }
    let input = serde_json::to_vec(request)
        .map_err(|_| AppError::Invalid("local inference request invalid".into()))?;
    if input.len() > MAX_REQUEST {
        return Err(AppError::Invalid(
            "local inference request too large".into(),
        ));
    }
    let lock = gpu_lock_path()?;
    let timeout = timeout.clamp(Duration::from_secs(1), Duration::from_secs(1800));
    tokio::time::timeout(timeout, async {
        let model = model_identity(request).await?;
        let vad = is_vad(&model);
        let _cpu_gate = if vad {
            Some(CPU_EXCHANGE_GATE.lock().await)
        } else {
            None
        };
        let permits = openvino_gpu_permits(request);
        let _gpu_gate = if permits > 0 {
            Some(
                EXCHANGE_GATE
                    .acquire_many(permits)
                    .await
                    .map_err(|_| unavailable("local inference gate closed"))?,
            )
        } else {
            None
        };
        let key = json!({"model":model,"executable":executable,"runtime":runtime_revision(),"gpu_lock":lock});
        let probe = is_probe(&key["model"]);
        let mut existing = None;
        if !probe {
            let mut pool = SESSIONS.lock().await;
            if let Some(index) = pool.iter().position(|s| s.key == key) {
                let mut session = pool.remove(index);
                if let Some(task) = session.idle_task.take() { task.abort(); }
                if session.child.try_wait()?.is_none() { existing = Some(session); }
            }
            // Evict stale identities and same-role GPU holders before spawning.
            // Hold the pool lock through reaping so a replacement cannot race
            // the old process releasing its resource lock.
            let mut index = 0;
            while index < pool.len() {
                if conflicts(&pool[index].key["model"], &key["model"]) {
                    evict(pool.remove(index)).await;
                } else { index += 1; }
            }
            // Keep one bounded CPU VAD session independently of the two
            // heavyweight ASR/embedding roles. Otherwise every timing pass
            // evicts a warm model and defeats the prior pool optimization.
            let vad=is_vad(&key["model"]);
            let capacity=if vad{1}else{pool_capacity()};
            while pool.iter().filter(|s|is_vad(&s.key["model"])==vad).count()>=capacity{
                let index=pool.iter().enumerate().filter(|(_,s)|is_vad(&s.key["model"])==vad).min_by_key(|(_,s)|s.last_used).unwrap().0;
                evict(pool.remove(index)).await;
            }
        }
        // While the exchange waits for admission or inference, idle siblings
        // can still be reaped. Cancellation drops only the checked-out child.
        let mut session = match existing { Some(s) => s, None => Session::spawn(key, &executable, &lock)? };
        let response = session.exchange(&input).await?;
        if probe { evict(session).await; return Ok(response); }
        session.last_used = Instant::now();
        session.idle_generation = NEXT_ID.fetch_add(1, Ordering::Relaxed);
        let idle = session_idle_timeout(&session.key["model"]);
        let mut pool = SESSIONS.lock().await;
        let already_idle_same=pool.iter().any(|s|s.key==session.key);
        let idle_role_count = pool.iter().filter(|s| is_vad(&s.key["model"]) == vad).count();
        if should_retain_session(already_idle_same, idle_role_count, if vad { 1 } else { pool_capacity() }) {
            session.idle_task = Some(monitor_idle(session.id, session.idle_generation, idle));
            pool.push(session);
        }else{
            // A duplicate idle child is unnecessary; preserve the first
            // warm child rather than evicting both during overlapping work.
            evict(session).await;
        }
        Ok(response)
    }).await.map_err(|_| unavailable("local inference deadline exceeded"))?
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn native_adapter_routes_only_supported_backends() {
        assert!(native_supported(&json!({"kind":"asr","engine":"openvino"})));
        assert!(native_supported(&json!({"kind":"vad","device":"CPU"})));
        assert!(native_supported(&json!({"kind":"devices"})));
        assert!(native_supported(
            &json!({"kind":"embedding","device":"openvino:GPU"})
        ));
        assert!(!native_supported(
            &json!({"kind":"asr","engine":"faster-whisper"})
        ));
        assert!(!native_supported(
            &json!({"kind":"embedding","device":"cuda"})
        ));
    }
    #[test]
    fn local_model_idle_timeout_defaults_to_five_minutes_and_is_bounded() {
        assert_eq!(parse_idle_timeout(None), 300);
        assert_eq!(parse_idle_timeout(Some("0")), 1);
        assert_eq!(parse_idle_timeout(Some("9999")), 600);
        assert_eq!(parse_idle_timeout(Some("bad")), 300);
    }
    #[test]
    fn local_model_gpu_slots_default_to_one_and_are_bounded() {
        assert_eq!(parse_gpu_lock_slots(None), 1);
        assert_eq!(parse_gpu_lock_slots(Some("0")), 1);
        assert_eq!(parse_gpu_lock_slots(Some("99")), 8);
        assert_eq!(parse_gpu_lock_slots(Some("3")), 3);
    }
    #[test]
    fn openvino_parallelism_is_int8_only_and_vad_does_not_consume_gpu_permits() {
        let int8 = json!({"kind":"asr","engine":"openvino","model_path":"/models/whisper-large-v3-int8-ov"});
        let fp16 = json!({"kind":"asr","engine":"openvino","model_path":"/models/whisper-large-v3-fp16-ov"});
        let cuda = json!({"kind":"asr","engine":"cuda-whisper","model_path":"/models/large-v3"});
        let vad = json!({"kind":"vad","device":"CPU"});
        assert_eq!(openvino_gpu_permits_with(&int8, 2), 1);
        assert_eq!(openvino_gpu_permits_with(&int8, 1), 2);
        assert_eq!(openvino_gpu_permits_with(&fp16, 2), 2);
        assert_eq!(openvino_gpu_permits_with(&cuda, 2), 2);
        assert_eq!(openvino_gpu_permits_with(&vad, 2), 0);
        assert_eq!(openvino_model_max_concurrency("/models/whisper-large-v3-fp16-ov"), 1);
        assert!(should_retain_session(false, 0, 2));
        assert!(should_retain_session(false, 0, 1));
        assert!(!should_retain_session(true, 0, 2));
        assert!(!should_retain_session(false, 2, 2));
    }
}
