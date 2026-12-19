//! A single Rust child-owned ASR broker. Private local framed IPC; no HTTP,
//! database or workflow ownership. A connection is one cancellable request.
use crate::{AppError, AppResult};
use serde_json::{Value, json};
use std::{
    fs::{File, OpenOptions},
    os::unix::{
        fs::{DirBuilderExt, FileTypeExt, MetadataExt, PermissionsExt},
        io::AsRawFd,
    },
    path::{Path, PathBuf},
    process::Stdio,
    sync::{Arc, Mutex as StdMutex},
    time::{Duration, Instant},
};
use tokio::{
    io::{AsyncReadExt, AsyncWriteExt},
    net::{UnixListener, UnixStream},
    process::{Child, ChildStdin, Command},
    sync::{Mutex, Semaphore},
};

const MAX_REQUEST: usize = 256 * 1024;
const MAX_RESPONSE: usize = 12 * 1024 * 1024;
static OWNER: Mutex<Option<(Child, ChildStdin)>> = Mutex::const_new(None);
const ADMISSION_TIMEOUT: Duration = Duration::from_secs(1800);
pub(crate) const ADMISSION_EXPIRED: &str = "ASR GPU admission wait expired";
fn unavailable(s: &str) -> AppError {
    AppError::Unavailable(s.into())
}
fn endpoint(root: &Path) -> PathBuf {
    root.join(".asr-broker-v1").join("ipc.sock")
}
fn root() -> AppResult<PathBuf> {
    let p = std::env::var_os("VIDEOROLL_V2_STORAGE_ROOT")
        .map(PathBuf::from)
        .ok_or_else(|| unavailable("ASR broker storage root missing"))?;
    if !p.is_absolute() {
        return Err(unavailable("ASR broker root must be absolute"));
    }
    Ok(p)
}
fn private_dir(path: &Path) -> AppResult<()> {
    match std::fs::DirBuilder::new().mode(0o700).create(path) {
        Ok(()) => {}
        Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {}
        Err(e) => return Err(e.into()),
    }
    let m = std::fs::symlink_metadata(path)?;
    if !m.is_dir() || m.uid() != unsafe { libc::geteuid() } || m.mode() & 0o077 != 0 {
        return Err(unavailable("ASR broker directory is not private"));
    }
    Ok(())
}
async fn connect(path: &Path) -> AppResult<UnixStream> {
    Ok(
        tokio::time::timeout(Duration::from_secs(2), UnixStream::connect(path))
            .await
            .map_err(|_| unavailable("ASR broker connect timeout"))??,
    )
}
async fn write_frame(stream: &mut UnixStream, v: &Value, max: usize) -> AppResult<()> {
    let bytes =
        serde_json::to_vec(v).map_err(|_| unavailable("ASR broker serialization failed"))?;
    if bytes.is_empty() || bytes.len() > max {
        return Err(AppError::Invalid("ASR broker frame too large".into()));
    }
    stream.write_u32(bytes.len() as u32).await?;
    stream.write_all(&bytes).await?;
    Ok(())
}
async fn read_frame(stream: &mut UnixStream, max: usize) -> AppResult<Value> {
    let len = stream.read_u32().await? as usize;
    if len == 0 || len > max {
        return Err(AppError::Invalid("ASR broker frame length invalid".into()));
    }
    let mut bytes = vec![0; len];
    stream.read_exact(&mut bytes).await?;
    serde_json::from_slice(&bytes).map_err(|_| AppError::Invalid("ASR broker JSON invalid".into()))
}
fn lock(path: &Path) -> AppResult<File> {
    let f = OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(path)?;
    if unsafe { libc::flock(f.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } != 0 {
        return Err(unavailable("ASR broker ownership already held"));
    }
    Ok(f)
}
async fn ensure(root: &Path) -> AppResult<UnixStream> {
    let path = endpoint(root);
    if let Ok(s) = connect(&path).await {
        return Ok(s);
    }
    let mut owner = OWNER.lock().await;
    if let Ok(s) = connect(&path).await {
        return Ok(s);
    }
    // A separate scoped worker can use the same already-running broker.
    // Only one broker may own the socket; the child itself holds owner.lock.
    private_dir(path.parent().unwrap())?;
    if owner
        .as_mut()
        .is_some_and(|(c, _)| matches!(c.try_wait(), Ok(None)))
    {
        for _ in 0..40 {
            if let Ok(s) = connect(&path).await {
                return Ok(s);
            }
            tokio::time::sleep(Duration::from_millis(100)).await;
        }
        return Err(unavailable("ASR broker not ready"));
    }
    *owner = None;
    let mut cmd = Command::new(std::env::current_exe()?);
    cmd.arg("asr-broker")
        .arg("--root")
        .arg(root)
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .stderr(Stdio::inherit())
        .kill_on_drop(true);
    // Broker never needs DB credentials, API tokens, or platform cookies.
    cmd.env_clear();
    for (k, v) in std::env::vars_os() {
        let name = k.to_string_lossy();
        if matches!(
            name.as_ref(),
            "PATH"
                | "HOME"
                | "LANG"
                | "LC_ALL"
                | "LD_LIBRARY_PATH"
                | "CUDA_VISIBLE_DEVICES"
                | "ONEAPI_DEVICE_SELECTOR"
                | "ZE_AFFINITY_MASK"
                | "INTEL_GPU_RENDER_DEVICE"
                | "SUBTITLE_WHISPER_MODEL_DIR"
                | "VIDEOROLL_V2_STORAGE_ROOT"
                | "VIDEOROLL_V2_YOUDUB_RUNTIME"
                | "VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL"
                | "VIDEOROLL_V2_DUBBING_BACKEND"
                | "VIDEOROLL_V2_OPENVINO_RUNTIME"
                | "VIDEOROLL_V2_OPENVINO_CONCURRENCY"
                | "VIDEOROLL_V2_SILERO_RUNTIME"
        ) || name.starts_with("VIDEOROLL_V2_LOCAL_INFERENCE_")
            || name.starts_with("VIDEOROLL_V2_CUDA_")
            || name.starts_with("VIDEOROLL_V2_ASR_RENDER_DEVICE")
        {
            cmd.env(k, v);
        }
    }
    cmd.env("VIDEOROLL_V2_STORAGE_ROOT", root);
    let mut child = cmd.spawn()?;
    let stdin = child
        .stdin
        .take()
        .ok_or_else(|| unavailable("ASR broker lifetime pipe missing"))?;
    *owner = Some((child, stdin));
    for _ in 0..80 {
        if let Ok(s) = connect(&path).await {
            return Ok(s);
        }
        // Another caller might win the owner lock; allow its socket to appear.
        tokio::time::sleep(Duration::from_millis(100)).await;
    }
    Err(unavailable("ASR broker failed to start"))
}
pub async fn warm_start() -> AppResult<()> {
    drop(ensure(&root()?).await?);
    Ok(())
}
pub async fn invoke(request: &Value, timeout: Duration) -> AppResult<Value> {
    let timeout = timeout.clamp(Duration::from_secs(1), Duration::from_secs(1800));
    // Admission and execution each have their own bounded deadline.
    // Transport must outlive both; cancellation still closes the socket.
    tokio::time::timeout(ADMISSION_TIMEOUT + timeout + Duration::from_secs(15), async {
        let mut stream = ensure(&root()?).await?;
        write_frame(
            &mut stream,
            &json!({"op":"infer","timeout_ms":timeout.as_millis() as u64,"request":request}),
            MAX_REQUEST,
        )
        .await?;
        let response = read_frame(&mut stream, MAX_RESPONSE).await?;
        if response["ok"] == true {
            Ok(response["result"].clone())
        } else {
            let message = response["error"]
                .as_str()
                .unwrap_or("ASR broker inference failed")
                .to_owned();
            Err(match response["error_kind"].as_str() {
                Some("invalid") => AppError::Invalid(message),
                Some("conflict") => AppError::Conflict(message),
                _ => AppError::Unavailable(message),
            })
        }
    })
    .await
    .map_err(|_| unavailable("ASR broker transport deadline exceeded"))?
}
/// Selection is advisory; the Worker durably fences and records the
/// chosen backend before any audio is submitted.
pub async fn select_backend(
    ov: bool,
    cuda: bool,
    ov_jobs: u64,
    cuda_jobs: u64,
) -> AppResult<Value> {
    tokio::time::timeout(Duration::from_secs(8),async{
        let mut stream=ensure(&root()?).await?;
        write_frame(&mut stream,&json!({"op":"select","openvino":ov,"cuda":cuda,"ov_jobs":ov_jobs,"cuda_jobs":cuda_jobs}),MAX_REQUEST).await?;
        let v=read_frame(&mut stream,MAX_RESPONSE).await?;
        if v["ok"]==true{Ok(v["result"].clone())}else{Err(unavailable("ASR broker has no eligible backend"))}
    }).await.map_err(|_|unavailable("ASR backend selection timed out"))?
}
fn choose_backend(
    ov: bool,
    cuda: bool,
    ov_jobs: u64,
    cuda_jobs: u64,
    cuda_available: bool,
) -> Option<(&'static str, &'static str)> {
    match (ov, cuda) {
        (false, false) => None,
        (true, false) => Some(("openvino", "only_openvino")),
        (false, true) => Some(("cuda-whisper", "only_cuda")),
        (true, true) if !cuda_available => Some(("openvino", "cuda_busy_or_memory")),
        (true, true) if cuda_jobs == 0 => Some(("cuda-whisper", "cuda_idle")),
        (true, true) if ov_jobs == 0 => Some(("openvino", "openvino_idle")),
        (true, true) if cuda_jobs <= ov_jobs => Some(("cuda-whisper", "cuda_preferred_queue")),
        _ => Some(("openvino", "openvino_shorter_queue")),
    }
}
// Opt-in only: the fixed envelopes sum to 30 GiB. A non-phased or
// alternate dubbing backend must keep the original exclusive fence.
pub(crate) fn cuda_overlap_enabled() -> bool {
    std::env::var("VIDEOROLL_V2_CUDA_ASR_OVERLAP").as_deref() == Ok("1")
        && std::env::var("VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL").as_deref() == Ok("1")
        && std::env::var("VIDEOROLL_V2_DUBBING_BACKEND").as_deref() != Ok("index-echo")
}
pub(crate) fn cuda_adaptive_enabled() -> bool {
    cuda_overlap_enabled() && std::env::var("VIDEOROLL_V2_CUDA_ASR_ADAPTIVE").as_deref() == Ok("1")
}

const BURST_MAX_WINDOWS: u8 = 4;
const BURST_BUDGET: Duration = Duration::from_secs(15);
const BURST_COOLDOWN: Duration = Duration::from_secs(20);
const BURST_IDLE_GAP: Duration = Duration::from_secs(3);
const BURST_WAIT_THRESHOLD: Duration = Duration::from_secs(5);

#[derive(Default)]
struct BurstState {
    started: Option<Instant>,
    last_finished: Option<Instant>,
    cooldown_until: Option<Instant>,
    attempts: u8,
    requested: u64,
    granted: u64,
    fallback: u64,
    other: u64,
}
impl BurstState {
    fn reset_group(&mut self) {
        self.started = None;
        self.attempts = 0;
    }
    fn cool_down(&mut self, now: Instant) {
        self.reset_group();
        self.cooldown_until = Some(now + BURST_COOLDOWN);
    }
    fn reserve(&mut self, now: Instant, pressure: bool) -> bool {
        if self.cooldown_until.is_some_and(|t| now < t) {
            return false;
        }
        if self
            .started
            .is_some_and(|t| now.saturating_duration_since(t) >= BURST_BUDGET)
            || self.attempts >= BURST_MAX_WINDOWS
        {
            self.cool_down(now);
            return false;
        }
        if self
            .last_finished
            .is_some_and(|t| now.saturating_duration_since(t) >= BURST_IDLE_GAP)
        {
            self.reset_group();
        }
        if !pressure {
            return false;
        }
        if self.started.is_none() {
            self.started = Some(now);
        }
        self.attempts += 1;
        self.requested += 1;
        true
    }
    fn finish(&mut self, now: Instant, mode: &str) {
        self.last_finished = Some(now);
        match mode {
            "burst" => self.granted += 1,
            "parallel_fallback" => self.fallback += 1,
            _ => self.other += 1,
        }
        // Never terminate a kernel at the deadline. Cooldown begins after
        // completion/cancellation of the last admitted window.
        if self.attempts >= BURST_MAX_WINDOWS
            || self
                .started
                .is_some_and(|t| now.saturating_duration_since(t) >= BURST_BUDGET)
        {
            self.cool_down(now);
        }
    }
    fn snapshot(&self) -> Value {
        json!({"enabled":cuda_adaptive_enabled(),"max_windows":BURST_MAX_WINDOWS,
            "budget_ms":BURST_BUDGET.as_millis(),"cooldown_ms":BURST_COOLDOWN.as_millis(),
            "drain_ms":2000,"wait_threshold_ms":BURST_WAIT_THRESHOLD.as_millis(),
            "requested":self.requested,"granted":self.granted,"fallback":self.fallback,"other":self.other,
            "group_attempts":self.attempts,
            "cooldown_remaining_ms":self.cooldown_until.map(|t|t.saturating_duration_since(Instant::now()).as_millis()).unwrap_or(0)})
    }
}
struct BurstAttempt<'a> {
    state: &'a StdMutex<BurstState>,
    mode: String,
}
impl Drop for BurstAttempt<'_> {
    fn drop(&mut self) {
        self.state
            .lock()
            .unwrap()
            .finish(Instant::now(), &self.mode);
    }
}

async fn cuda_available() -> bool {
    let runtime = std::env::var_os("VIDEOROLL_V2_YOUDUB_RUNTIME")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/DATA/videoroll-rust-youdub"));
    // This is a nonblocking observation only, not a replacement for
    // the backend's exclusive GPU admission fence.
    let Ok(gate) = OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(runtime.join(".videoroll-native-gpu.lock"))
    else {
        return false;
    };
    let mode = if cuda_overlap_enabled() {
        libc::LOCK_SH
    } else {
        libc::LOCK_EX
    };
    if unsafe { libc::flock(gate.as_raw_fd(), mode | libc::LOCK_NB) } != 0 {
        return false;
    }
    if cuda_overlap_enabled() {
        let Ok(lane) = lock(&runtime.join(".videoroll-cuda-asr-slot.lock")) else {
            return false;
        };
        drop(lane);
    }
    drop(gate);
    let mut cmd = Command::new("nvidia-smi");
    let query = if cuda_overlap_enabled() {
        "--query-gpu=memory.total,memory.free"
    } else {
        "--query-gpu=memory.free"
    };
    cmd.args([query, "--format=csv,noheader,nounits"])
        .kill_on_drop(true);
    let Ok(Ok(output)) = tokio::time::timeout(Duration::from_secs(2), cmd.output()).await else {
        return false;
    };
    if !output.status.success() {
        return false;
    }
    let text = String::from_utf8_lossy(&output.stdout);
    let mut rows = text.lines();
    let first = rows.next().unwrap_or("");
    if rows.next().is_some() {
        return false;
    }
    if cuda_overlap_enabled() {
        let vals = first
            .split(',')
            .map(|v| v.trim().parse::<u64>())
            .collect::<Result<Vec<_>, _>>();
        return vals.is_ok_and(|v| v.len() == 2 && v[0] >= 30720 && v[1] >= 10000);
    }
    first.trim().parse::<u64>().is_ok_and(|free| free >= 10000)
}
pub async fn status(root: &Path) -> Value {
    let result = tokio::time::timeout(Duration::from_secs(2), async {
        let mut stream = connect(&endpoint(root)).await?;
        write_frame(&mut stream, &json!({"op":"status"}), MAX_REQUEST).await?;
        read_frame(&mut stream, MAX_RESPONSE).await
    })
    .await;
    match result {
        Ok(Ok(v)) if v["ok"] == true => v["result"].clone(),
        _ => json!({"state":"offline","transport":"unix-framed-json","backends":[]}),
    }
}
#[derive(Default)]
struct Stats {
    queued: u64,
    running: u64,
    completed: u64,
    failed: u64,
    canceled: u64,
    last_ms: u64,
    total_ms: u64,
    admission_expired: u64,
    last_queue_ms: u64,
    total_queue_ms: u64,
    waiting: std::collections::HashMap<uuid::Uuid,(uuid::Uuid,Instant)>,
    model: String,
    device: String,
}
struct Pool {
    gate: Semaphore,
    stats: StdMutex<Stats>,
}
impl Pool {
    fn new() -> Self {
        Self {
            gate: Semaphore::new(2),
            stats: StdMutex::new(Stats::default()),
        }
    }
    fn snapshot(&self, name: &str, configured: bool, residents: Value) -> Value {
        let s = self.stats.lock().unwrap();
        let max_concurrency = crate::local_inference::openvino_model_max_concurrency(&s.model);
        json!({"engine":name,"configured":configured,"queued":s.queued,"running":s.running,
            "max_concurrency":max_concurrency,"available_slots":self.gate.available_permits(),
            "completed":s.completed,"failed":s.failed,"canceled":s.canceled,"last_ms":s.last_ms,
            "mean_ms":if s.completed>0{s.total_ms/s.completed}else{0},
            "admission_expired":s.admission_expired,"last_queue_wait_ms":s.last_queue_ms,"total_queue_wait_ms":s.total_queue_ms,
            "admission_waits":s.waiting.values().map(|(job,start)|json!({"job_id":job,"wait_ms":start.elapsed().as_millis() as u64})).collect::<Vec<_>>(),
            "last_model":s.model,"last_device":s.device,"residents":residents})
    }
}
struct RequestGuard<'a> {
    pool: &'a Pool,
    active: bool,
    finished: bool,
    start: Instant,
    request_id: uuid::Uuid,
}
impl<'a> RequestGuard<'a> {
    fn new(pool: &'a Pool, request: &Value) -> Self {
        let start=Instant::now();
        let request_id=uuid::Uuid::new_v4();
        let mut stats=pool.stats.lock().unwrap();
        stats.queued += 1;
        if let Some(job)=request["job_id"].as_str().and_then(|s|uuid::Uuid::parse_str(s).ok()) {
            stats.waiting.insert(request_id,(job,start));
        }
        Self {pool,active:false,finished:false,start,request_id}
    }
    fn start(&mut self, request: &Value) {
        let mut s = self.pool.stats.lock().unwrap();
        s.queued -= 1;
        s.waiting.remove(&self.request_id);
        s.running += 1;
        self.active = true;
        s.last_queue_ms = self.start.elapsed().as_millis() as u64;
        s.total_queue_ms += s.last_queue_ms;
        self.start = Instant::now();
        if request["kind"] == "asr" {
            s.model = request["model_path"]
                .as_str()
                .and_then(|p| Path::new(p).file_name())
                .and_then(|p| p.to_str())
                .unwrap_or("")
                .into();
            s.device = request["device"].as_str().unwrap_or("").into();
        }
    }
    fn finish(&mut self, ok: bool) {
        let mut s = self.pool.stats.lock().unwrap();
        if ok {
            s.completed += 1;
            s.last_ms = self.start.elapsed().as_millis() as u64;
            s.total_ms += s.last_ms;
        } else {
            s.failed += 1;
        }
        self.finished = true;
    }
}
impl Drop for RequestGuard<'_> {
    fn drop(&mut self) {
        let mut s = self.pool.stats.lock().unwrap();
        if self.active {
            s.running -= 1;
        } else {
            s.queued -= 1;
        }
        s.waiting.remove(&self.request_id);
        if !self.finished {
            s.canceled += 1;
        }
    }
}
struct Broker {
    ov: Pool,
    cuda: Pool,
    slots: Semaphore,
    started: Instant,
    root: PathBuf,
    burst: StdMutex<BurstState>,
}
impl Broker {
    async fn snapshot(&self) -> Value {
        let (ov, cuda) = crate::local_inference::resident_snapshot().await;
        let adaptive = self.burst.lock().unwrap().snapshot();
        json!({"state":"online","pid":std::process::id(),"uptime_seconds":self.started.elapsed().as_secs(),
            "transport":"unix-framed-json","max_inflight":32,"auto_balance":true,
            "cuda_overlap":{"enabled":cuda_overlap_enabled(),"asr_mib":6144,"demucs_mib":8192,"voxcpm_mib":12288,"reserve_mib":4096,"allocator_enforced":false},"cuda_adaptive":adaptive,"cuda_idle_seconds":crate::local_inference::cuda_idle_seconds(),"backends":[
                self.ov.snapshot("openvino",crate::local_inference::configured(),ov),
                self.cuda.snapshot("cuda-whisper",crate::local_inference::cuda_configured(),cuda)]})
    }
    async fn infer(&self, r: &Value) -> AppResult<Value> {
        let _capacity = self
            .slots
            .try_acquire()
            .map_err(|_| unavailable("ASR broker queue full"))?;
        let req = &r["request"];
        let pool = match (req["kind"].as_str(), req["engine"].as_str()) {
            (Some("asr"), Some("cuda-whisper")) => &self.cuda,
            (Some("asr"), Some("openvino")) | (Some("vad"), _) => &self.ov,
            _ => return Err(AppError::Invalid("unsupported ASR broker request".into())),
        };
        let deadline = Duration::from_millis(
            r["timeout_ms"]
                .as_u64()
                .unwrap_or(600000)
                .clamp(1000, 1800000),
        );
        let mut guard = RequestGuard::new(pool,req);
        let admission = tokio::time::timeout(ADMISSION_TIMEOUT, async {
            let permits = crate::local_inference::openvino_gpu_permits(req);
            // Acquire the physical lane before occupying the execution semaphore.
            let device_guard = if req["kind"] == "asr" && req["engine"] == "openvino" {
                if let Some(device) = crate::media::hardware_admission::asr_device(req)? {
                    Some(
                        crate::media::hardware_admission::acquire_asr(
                            &self.root,
                            &device,
                            req["model_path"].as_str().unwrap_or(""),
                        )
                        .await?,
                    )
                } else {
                    None
                }
            } else {
                None
            };
            let permit = if permits > 0 {
                Some(pool.gate.acquire_many(permits).await.map_err(|_| unavailable("ASR pool closed"))?)
            } else { None };
            Ok::<_, AppError>((device_guard, permit))
        }).await;
        let (_device, _permit) = match admission {
            Ok(Ok(guards)) => guards,
            Ok(Err(error)) => { guard.finish(false); return Err(error); }
            Err(_) => {
                pool.stats.lock().unwrap().admission_expired += 1;
                guard.finished = true;
                return Err(unavailable(ADMISSION_EXPIRED));
            }
        };
        let result = async {
            let mut local = req.clone();
            // This flag is internal; a caller cannot grant itself priority.
            let eligible = req["engine"] == "cuda-whisper"
                && req["compute_type"].as_str().unwrap_or("float16") == "float16"
                && req["num_beams"].as_i64().unwrap_or(1) == 1
                && req["model_path"]
                    .as_str()
                    .and_then(|p| Path::new(p).file_name())
                    .and_then(|p| p.to_str())
                    == Some("large-v3");
            let mut attempt = None;
            if eligible && cuda_adaptive_enabled() {
                let pressure = pool.stats.lock().unwrap().queued >= 2
                    || guard.start.elapsed() >= BURST_WAIT_THRESHOLD;
                if self.burst.lock().unwrap().reserve(Instant::now(), pressure) {
                    attempt = Some(BurstAttempt {
                        state: &self.burst,
                        mode: "failed_or_canceled".into(),
                    });
                }
            }
            local["gpu_burst"] = json!(attempt.is_some());
            let queue_wait_ms = guard.start.elapsed().as_millis() as u64;
            guard.start(req);
            let result = crate::local_inference::invoke_direct(&local, deadline).await.map(|mut value| {
                if let Some(diagnostics) = value.get_mut("diagnostics").and_then(Value::as_object_mut) {
                    diagnostics.insert("broker_queue_wait_ms".into(), json!(queue_wait_ms));
                }
                value
            });
            if let (Some(a), Ok(v)) = (&mut attempt, &result) {
                a.mode = v["gpu_admission"].as_str().unwrap_or("unknown").to_owned();
            }
            result
        }.await;
        guard.finish(result.is_ok());
        result
    }
    async fn handle(&self, mut stream: UnixStream) -> AppResult<()> {
        let r = tokio::time::timeout(Duration::from_secs(5), read_frame(&mut stream, MAX_REQUEST))
            .await
            .map_err(|_| unavailable("ASR request read timeout"))??;
        let value = match r["op"].as_str() {
            Some("status") => json!({"ok":true,"result":self.snapshot().await}),
            Some("select") => {
                let ov = r["openvino"] == true && crate::local_inference::configured();
                let cuda = r["cuda"] == true && crate::local_inference::cuda_configured();
                let ov_load = {
                    let s = self.ov.stats.lock().unwrap();
                    s.queued + s.running
                };
                let cuda_load = {
                    let s = self.cuda.stats.lock().unwrap();
                    s.queued + s.running
                };
                let ov_jobs = r["ov_jobs"].as_u64().unwrap_or(0).max(ov_load);
                let cuda_jobs = r["cuda_jobs"].as_u64().unwrap_or(0).max(cuda_load);
                let available = cuda && cuda_available().await;
                match choose_backend(ov, cuda, ov_jobs, cuda_jobs, available) {
                    Some((engine, reason)) => {
                        json!({"ok":true,"result":{"engine":engine,"reason":reason,"cuda_available":available,"openvino_jobs":ov_jobs,"cuda_jobs":cuda_jobs}})
                    }
                    None => json!({"ok":false,"error":"no eligible ASR backend"}),
                }
            }

            Some("infer") => {
                // A canceled Worker request closes the socket. Dropping the
                // checked-out inference future releases its lane and child.
                let mut extra = [0u8; 1];
                let result = tokio::select! {
                    result=self.infer(&r)=>result,
                    _=stream.read(&mut extra)=>return Ok(()),
                };
                match result {
                    Ok(v) => json!({"ok":true,"result":v}),
                    Err(e) => {
                        let (kind, message) = match e {
                            AppError::Invalid(s) => ("invalid", s),
                            AppError::Conflict(s) => ("conflict", s),
                            AppError::Unavailable(s) => ("unavailable", s),
                            other => ("unavailable", other.to_string()),
                        };
                        json!({"ok":false,"error":message,"error_kind":kind})
                    }
                }
            }
            _ => json!({"ok":false,"error":"unsupported ASR broker operation"}),
        };
        tokio::time::timeout(
            Duration::from_secs(5),
            write_frame(&mut stream, &value, MAX_RESPONSE),
        )
        .await
        .map_err(|_| unavailable("ASR response write timeout"))?
    }
}
pub async fn serve(root: PathBuf) -> AppResult<()> {
    let path = endpoint(&root);
    let dir = path.parent().unwrap();
    private_dir(dir)?;
    let _ownership = lock(&dir.join("owner.lock"))?;
    if let Ok(meta) = std::fs::symlink_metadata(&path) {
        if !meta.file_type().is_socket() {
            return Err(unavailable("ASR socket path is not a socket"));
        }
        std::fs::remove_file(&path)?;
    }
    let listener = UnixListener::bind(&path)?;
    std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600))?;
    let broker = Arc::new(Broker {
        ov: Pool::new(),
        cuda: Pool::new(),
        slots: Semaphore::new(32),
        started: Instant::now(),
        root,
        burst: StdMutex::new(BurstState::default()),
    });
    let connections = Arc::new(Semaphore::new(64));
    let mut stdin = tokio::io::stdin();
    let mut byte = [0u8; 1];
    loop {
        tokio::select! {
            _=stdin.read(&mut byte)=>break, // parent lifetime pipe closed
            accepted=listener.accept()=>{
                let (stream,_)=accepted?;
                let Ok(permit)=connections.clone().try_acquire_owned() else{continue;};
                let state=broker.clone();
                tokio::spawn(async move{let _permit=permit;let _=state.handle(stream).await;});
            }
        }
    }
    let _ = std::fs::remove_file(&path);
    Ok(())
}

#[cfg(test)]
mod selection_tests {
    use super::*;
    #[test]
    fn selection_respects_cuda_fence_and_independent_lanes() {
        assert_eq!(
            choose_backend(true, true, 0, 0, true).unwrap().0,
            "cuda-whisper"
        );
        assert_eq!(
            choose_backend(true, true, 0, 1, true).unwrap().0,
            "openvino"
        );
        assert_eq!(
            choose_backend(true, true, 3, 0, false).unwrap().0,
            "openvino"
        );
        assert_eq!(
            choose_backend(true, true, 3, 1, true).unwrap().0,
            "cuda-whisper"
        );
        assert_eq!(
            choose_backend(false, true, 0, 2, false).unwrap().0,
            "cuda-whisper"
        );
        assert!(choose_backend(false, false, 0, 0, true).is_none());
    }
}

#[cfg(test)]
mod burst_tests {
    use super::*;
    #[test]
    fn bounded_attempts_and_cooldown_after_last_completion() {
        let t = Instant::now();
        let mut p = BurstState::default();
        assert!(!p.reserve(t, false));
        for i in 0..4 {
            let start = t + Duration::from_secs(i * 2);
            assert!(p.reserve(start, true));
            p.finish(start + Duration::from_secs(1), "burst");
        }
        assert_eq!(p.granted, 4);
        assert!(!p.reserve(t + Duration::from_secs(26), true));
        assert!(p.reserve(t + Duration::from_secs(27), true));
    }
    #[test]
    fn long_window_and_fallback_consume_budget() {
        let t = Instant::now();
        let mut p = BurstState::default();
        assert!(p.reserve(t, true));
        p.finish(t + Duration::from_secs(16), "parallel_fallback");
        assert_eq!(p.fallback, 1);
        assert!(!p.reserve(t + Duration::from_secs(35), true));
        assert!(p.reserve(t + Duration::from_secs(36), true));
        p.finish(t + Duration::from_secs(37), "failed_or_canceled");
        assert_eq!(p.other, 1);
    }
}
