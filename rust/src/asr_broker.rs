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
                | "VIDEOROLL_V2_OPENVINO_RUNTIME"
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
    tokio::time::timeout(timeout, async {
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
    .map_err(|_| unavailable("ASR broker deadline exceeded"))?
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
            gate: Semaphore::new(1),
            stats: StdMutex::new(Stats::default()),
        }
    }
    fn snapshot(&self, name: &str, configured: bool, residents: Value) -> Value {
        let s = self.stats.lock().unwrap();
        json!({"engine":name,"configured":configured,"queued":s.queued,"running":s.running,
            "completed":s.completed,"failed":s.failed,"canceled":s.canceled,"last_ms":s.last_ms,
            "mean_ms":if s.completed>0{s.total_ms/s.completed}else{0},
            "last_model":s.model,"last_device":s.device,"residents":residents})
    }
}
struct RequestGuard<'a> {
    pool: &'a Pool,
    active: bool,
    finished: bool,
    start: Instant,
}
impl<'a> RequestGuard<'a> {
    fn new(pool: &'a Pool) -> Self {
        pool.stats.lock().unwrap().queued += 1;
        Self {
            pool,
            active: false,
            finished: false,
            start: Instant::now(),
        }
    }
    fn start(&mut self, request: &Value) {
        let mut s = self.pool.stats.lock().unwrap();
        s.queued -= 1;
        s.running += 1;
        self.active = true;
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
}
impl Broker {
    async fn snapshot(&self) -> Value {
        let (ov, cuda) = crate::local_inference::resident_snapshot().await;
        json!({"state":"online","pid":std::process::id(),"uptime_seconds":self.started.elapsed().as_secs(),
            "transport":"unix-framed-json","max_inflight":32,"backends":[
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
        let mut guard = RequestGuard::new(pool);
        let result = tokio::time::timeout(deadline, async {
            let _permit = pool
                .gate
                .acquire()
                .await
                .map_err(|_| unavailable("ASR pool closed"))?;
            let _device = if req["kind"] == "asr" && req["engine"] == "openvino" {
                if let Some(device) = crate::media::hardware_admission::asr_device(req)? {
                    Some(
                        crate::media::hardware_admission::acquire(
                            &self.root,
                            &device,
                            crate::media::hardware_admission::Lane::Asr,
                        )
                        .await?,
                    )
                } else {
                    None
                }
            } else {
                None
            };
            guard.start(req);
            crate::local_inference::invoke_direct(req, deadline).await
        })
        .await
        .unwrap_or_else(|_| Err(unavailable("ASR inference or admission deadline exceeded")));
        guard.finish(result.is_ok());
        result
    }
    async fn handle(&self, mut stream: UnixStream) -> AppResult<()> {
        let r = tokio::time::timeout(Duration::from_secs(5), read_frame(&mut stream, MAX_REQUEST))
            .await
            .map_err(|_| unavailable("ASR request read timeout"))??;
        let value = match r["op"].as_str() {
            Some("status") => json!({"ok":true,"result":self.snapshot().await}),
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
