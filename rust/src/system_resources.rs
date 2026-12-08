//! Original /system/resources envelope, sourced from the actual Rust host.
//! Live host metrics are not confused with worker GPU measurements.
use crate::{AppResult, api::AppState};
use axum::{Json, Router, extract::State, routing::get};
use serde_json::{Value, json};
use std::collections::HashMap;
use std::{
    path::Path,
    time::{Duration, Instant},
};
use tokio::{fs, io::AsyncReadExt, sync::Mutex};

fn parse_meminfo(input: &str) -> Option<(u64, u64, u64)> {
    let fields = input
        .lines()
        .filter_map(|line| {
            let (key, raw) = line.split_once(':')?;
            let kb = raw.split_whitespace().next()?.parse::<u64>().ok()?;
            Some((key.to_string(), kb.saturating_mul(1024)))
        })
        .collect::<HashMap<_, _>>();
    let total = *fields.get("MemTotal")?;
    let available = *fields.get("MemAvailable")?;
    if total == 0 || available > total {
        return None;
    }
    Some((total, total - available, available))
}
fn mem_view(total: u64, used: u64, available: u64) -> Value {
    json!({"total_bytes":total,"used_bytes":used,"available_bytes":available,
        "percent":if total==0{None}else{Some(used as f64*100.0/total as f64)}})
}
fn cgroup_view(max: &str, current: &str, v1: bool) -> Option<Value> {
    let total = max.trim().parse::<u64>().ok()?;
    let used = current.trim().parse::<u64>().ok()?.min(total);
    if total == 0 || (v1 && total >= 1 << 60) {
        return None;
    }
    Some(mem_view(total, used, total - used))
}
async fn cgroup_memory() -> Option<Value> {
    for (max, current, v1) in [
        (
            "/sys/fs/cgroup/memory.max",
            "/sys/fs/cgroup/memory.current",
            false,
        ),
        (
            "/sys/fs/cgroup/memory/memory.limit_in_bytes",
            "/sys/fs/cgroup/memory/memory.usage_in_bytes",
            true,
        ),
    ] {
        if let (Ok(max), Ok(current)) =
            tokio::join!(fs::read_to_string(max), fs::read_to_string(current))
        {
            if let Some(view) = cgroup_view(&max, &current, v1) {
                return Some(view);
            }
        }
    }
    None
}
fn cpu_snapshot(raw: &str) -> Option<(u64, u64)> {
    let mut fields = raw.lines().next()?.split_whitespace();
    if fields.next()? != "cpu" {
        return None;
    }
    let v = fields
        .take(10)
        .map(str::parse::<u64>)
        .collect::<Result<Vec<_>, _>>()
        .ok()?;
    if v.len() < 4 {
        return None;
    }
    // Linux guest counters are already included in user/nice.
    let total = v
        .iter()
        .take(8)
        .try_fold(0u64, |acc, &n| acc.checked_add(n))?;
    Some((total, v[3].checked_add(*v.get(4).unwrap_or(&0))?))
}
fn cpu_percent(a: (u64, u64), b: (u64, u64)) -> Option<f64> {
    let total = b.0.checked_sub(a.0)?;
    let idle = b.1.checked_sub(a.1)?;
    if total == 0 || idle > total {
        return None;
    }
    Some((total - idle) as f64 * 100. / total as f64)
}
async fn cpu_sample() -> Option<f64> {
    let a = cpu_snapshot(&fs::read_to_string("/proc/stat").await.ok()?)?;
    tokio::time::sleep(Duration::from_millis(50)).await;
    let b = cpu_snapshot(&fs::read_to_string("/proc/stat").await.ok()?)?;
    cpu_percent(a, b)
}
async fn cpu_cores() -> usize {
    let cores = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(0);
    let quota = if let Ok(v) = fs::read_to_string("/sys/fs/cgroup/cpu.max").await {
        let mut fields = v.split_whitespace();
        fields
            .next()
            .and_then(|q| q.parse::<u64>().ok())
            .zip(fields.next().and_then(|p| p.parse::<u64>().ok()))
    } else {
        None
    };
    let quota = if quota.is_some() {
        quota
    } else {
        let (q, p) = tokio::join!(
            fs::read_to_string("/sys/fs/cgroup/cpu/cpu.cfs_quota_us"),
            fs::read_to_string("/sys/fs/cgroup/cpu/cpu.cfs_period_us")
        );
        q.ok()
            .and_then(|q| q.trim().parse::<u64>().ok())
            .zip(p.ok().and_then(|p| p.trim().parse::<u64>().ok()))
    };
    match quota {
        Some((q, p)) if q > 0 && p > 0 => (cores.max(1)).min((q / p).max(1) as usize),
        _ => cores,
    }
}
async fn read_trim(path: &Path) -> Option<String> {
    Some(fs::read_to_string(path).await.ok()?.trim().to_owned())
}
fn pmu_engines(sample: &Value) -> Option<Vec<Value>> {
    let mut engines = Vec::new();
    for (name, value) in sample["engines"].as_object()? {
        if value["unit"] != "%" {
            continue;
        }
        if let Some(busy) = value["busy"]
            .as_f64()
            .filter(|v| v.is_finite() && (0.0..=100.0).contains(v))
        {
            engines.push(json!({"name":name,"percent":busy}));
        }
    }
    (!engines.is_empty()).then_some(engines)
}
/// The first intel_gpu_top report may cover only initialization. Decode
/// the second complete object from its streaming JSON array, within a hard
/// byte/time limit. Do not expose per-client names, PIDs or memory details.
async fn pmu_sample(device: &str) -> Option<Vec<Value>> {
    let mut child = tokio::process::Command::new("/usr/bin/intel_gpu_top")
        .args(["-J", "-s", "200", "-d", &format!("drm:{device}"), "-o", "-"])
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::null())
        .kill_on_drop(true)
        .spawn()
        .ok()?;
    let mut stdout = child.stdout.take()?;
    let result = tokio::time::timeout(Duration::from_secs(2), async {
        let mut raw = Vec::new();
        let mut chunk = [0u8; 8192];
        let mut offset = 0;
        let mut seen = 0;
        loop {
            let n = stdout.read(&mut chunk).await.ok()?;
            if n == 0 || raw.len() + n > 512 * 1024 {
                return None;
            }
            raw.extend_from_slice(&chunk[..n]);
            loop {
                while offset < raw.len()
                    && (raw[offset].is_ascii_whitespace() || matches!(raw[offset], b'[' | b','))
                {
                    offset += 1;
                }
                if offset == raw.len() {
                    break;
                }
                let mut parser =
                    serde_json::Deserializer::from_slice(&raw[offset..]).into_iter::<Value>();
                match parser.next() {
                    Some(Ok(sample)) => {
                        offset += parser.byte_offset();
                        seen += 1;
                        if seen >= 2 {
                            return pmu_engines(&sample);
                        }
                    }
                    Some(Err(e)) if e.is_eof() => break,
                    _ => return None,
                }
            }
        }
    })
    .await
    .ok()
    .flatten();
    let _ = child.kill().await;
    let _ = child.wait().await;
    result
}
async fn gpu_sample(device: &str) -> Value {
    let mut out = json!({"enabled":true,"checked":true,"available":false,"render_device":device,
        "model_name":null,"driver":null,"pci_slot":null,"pci_id":null,"usage_supported":false,"usage_percent":null,"engines":[],"detail":""});
    let Some(name) = device
        .strip_prefix("/dev/dri/renderD")
        .filter(|n| !n.is_empty() && n.bytes().all(|b| b.is_ascii_digit()))
    else {
        out["detail"] = json!("渲染设备路径无效");
        return out;
    };
    if fs::metadata(device).await.is_err() {
        out["detail"] = json!("未找到渲染设备");
        return out;
    }
    let sys = std::path::PathBuf::from(format!("/sys/class/drm/renderD{name}/device"));
    let vendor = read_trim(&sys.join("vendor")).await;
    if vendor.as_deref() != Some("0x8086") {
        out["detail"] = json!("不是可识别的 Intel GPU");
        return out;
    }
    let pci = read_trim(&sys.join("device")).await;
    let slot = fs::canonicalize(&sys)
        .await
        .ok()
        .and_then(|p| p.file_name().map(|n| n.to_string_lossy().into_owned()));
    let driver = fs::read_link(sys.join("driver"))
        .await
        .ok()
        .and_then(|p| p.file_name().map(|n| n.to_string_lossy().into_owned()));
    out["available"] = json!(true);
    out["driver"] = json!(driver);
    out["pci_slot"] = json!(slot);
    out["pci_id"] = json!(
        pci.as_ref()
            .map(|s| format!("8086:{}", s.trim_start_matches("0x")))
    );
    out["model_name"] = json!(pci.as_ref().map(|p| format!("Intel GPU ({p})")));
    // PMU is preferred over assuming unspecified sysfs counter units.
    if let Some(engines) = pmu_sample(device).await {
        out["usage_supported"] = json!(true);
        out["usage_percent"] = json!(
            engines
                .iter()
                .filter_map(|v| v["percent"].as_f64())
                .fold(0., f64::max)
        );
        out["engines"] = json!(engines);
        out["detail"] = json!("已检测到 Intel 硬件；PMU 实际引擎采样");
    } else {
        out["detail"] = json!("已检测到 Intel 硬件；PMU 不可用或采样超时");
    }
    out
}
// Bounded, read-only host probes. Missing telemetry is null, never a fabricated zero.
async fn host_command(program: &str, args: &[&str]) -> Option<String> {
    let mut cmd = tokio::process::Command::new(program);
    cmd.args(args).kill_on_drop(true).env("LC_ALL", "C");
    let out = tokio::time::timeout(Duration::from_secs(2), cmd.output()).await.ok()?.ok()?;
    if !out.status.success() || out.stdout.len()>128*1024 { return None; }
    String::from_utf8(out.stdout).ok()
}
fn nvidia_rows(raw: &str) -> Vec<Value> {
    raw.lines().filter_map(|line| {
        let v: Vec<_> = line.split(',').map(str::trim).collect();
        if v.len()!=8 {return None}
        let number=|i:usize| v[i].parse::<f64>().ok().filter(|n|n.is_finite() && *n>=0.);
        Some(json!({"index":v[0].parse::<u32>().ok()?,"name":v[1],"total_mib":number(2),"used_mib":number(3),
            "free_mib":number(4),"percent":number(5),"temperature_c":number(6),"power_w":number(7)}))
    }).collect()
}
// Driver interrogation shares the GPU with inference. Cache this slower
// probe separately to avoid multiplying nvidia-smi calls per browser.
static NVIDIA_CACHE: Mutex<Option<(Instant,Value)>> = Mutex::const_new(None);
async fn nvidia_sample() -> Value {
    let mut cache=NVIDIA_CACHE.lock().await;
    if let Some((time,value))=cache.as_ref(){
        if time.elapsed()<Duration::from_secs(10){return value.clone()}
    }
    let (gpu,procs)=tokio::join!(
        host_command("nvidia-smi",&["--query-gpu=index,name,memory.total,memory.used,memory.free,utilization.gpu,temperature.gpu,power.draw","--format=csv,noheader,nounits"]),
        host_command("nvidia-smi",&["--query-compute-apps=pid,used_memory","--format=csv,noheader,nounits"]));
    let Some(gpu)=gpu else{
        *cache=Some((Instant::now(),Value::Null));
        return Value::Null
    };
    let mut processes=Vec::new();
    if let Some(raw)=procs {
        for line in raw.lines().take(64) {
            let Some((pid,mib))=line.split_once(',') else{continue};
            let Ok(pid)=pid.trim().parse::<u32>() else{continue};
            let Ok(mib)=mib.trim().parse::<u64>() else{continue};
            let command=fs::read(format!("/proc/{pid}/cmdline")).await.unwrap_or_default();
            let command=String::from_utf8_lossy(&command).to_ascii_lowercase();
            let role=if command.contains("cuda_asr") {"CUDA ASR"} else if command.contains("separate") || command.contains("demucs") {"Demucs"} else if command.contains("resident") || command.contains("moss") || command.contains("voxcpm") {"TTS / 常驻进程"} else {"GPU 计算进程"};
            processes.push(json!({"pid":pid,"used_mib":mib,"role":role}));
        }
    }
    let value=json!({"sampled_at":chrono::Utc::now(),"devices":nvidia_rows(&gpu),"processes":processes});
    *cache=Some((Instant::now(),value.clone()));
    value
}
async fn disk_sample(path: &Path) -> Value {
    let Some(path)=path.to_str() else{return Value::Null};
    let Some(raw)=host_command("df",&["-Pk","--",path]).await else{return Value::Null};
    let Some(line)=raw.lines().last() else{return Value::Null};
    let v:Vec<_>=line.split_whitespace().collect();
    if v.len()<6{return Value::Null}
    let bytes=|i:usize|v[i].parse::<u64>().ok().and_then(|n|n.checked_mul(1024));
    json!({"path":path,"total_bytes":bytes(1),"used_bytes":bytes(2),"available_bytes":bytes(3),"percent":v[4].trim_end_matches('%').parse::<u32>().ok()})
}
async fn cuda_readiness() -> Value {
    // Root-owned atomic status produced by the optional GPU repair service.
    let Ok(raw) = fs::read_to_string("/run/videoroll-gpu-readiness.json").await else {
        return json!({"ready":null,"reason":"probe_not_available"});
    };
    if raw.len() > 4096 { return json!({"ready":null,"reason":"invalid_probe"}); }
    let Ok(mut value) = serde_json::from_str::<Value>(&raw) else {
        return json!({"ready":null,"reason":"invalid_probe"});
    };
    let Some(sampled) = value["sampled_at_unix"].as_i64() else {
        return json!({"ready":null,"reason":"invalid_probe"});
    };
    let age = chrono::Utc::now().timestamp().saturating_sub(sampled);
    if !(0..=300).contains(&age) {
        value["ready"] = Value::Null;
        value["reason"] = json!("probe_stale");
    }
    value
}
async fn sample_uncached(device: Option<&str>, storage: &Path) -> AppResult<Value> {
    let (cpu, gpu, nvidia, root_disk, media_disk) = tokio::join!(cpu_sample(), async {
        match device {
            Some(d) => gpu_sample(d).await,
            None => Value::Null,
        }
    }, nvidia_sample(), disk_sample(Path::new("/")), disk_sample(storage));
    let stats = fs::read_to_string("/proc/meminfo")
        .await
        .ok()
        .and_then(|content| parse_meminfo(&content));
    let mem = stats
        .map(|(t, u, a)| mem_view(t, u, a))
        .unwrap_or(mem_view(0, 0, 0));
    let load = fs::read_to_string("/proc/loadavg")
        .await
        .ok()
        .and_then(|content| {
            let values = content
                .split_whitespace()
                .take(3)
                .map(str::parse::<f64>)
                .collect::<Result<Vec<_>, _>>()
                .ok()?;
            if values.len() == 3 {
                Some(values)
            } else {
                None
            }
        });
    let cores = cpu_cores().await;
    Ok(json!({
        "sampled_at":chrono::Utc::now().to_rfc3339(),
        "cpu":{"percent":cpu,"cores":cores,"load_average":load},
        "memory":mem,
        "cgroup_memory":cgroup_memory().await,
        "intel_gpu":gpu,
        "nvidia_gpu":nvidia,
        "cuda_readiness":cuda_readiness().await,
        "disks":[root_disk,media_disk],
    }))
}
// Shared by HTTP and WebSocket. One bounded sample per process every 3s
// even with many dashboard connections. Settings are read from original DB.
static CACHE: Mutex<Option<(Instant, Option<String>, Value)>> = Mutex::const_new(None);
pub async fn sample(state: &AppState) -> AppResult<Value> {
    let profile = crate::settings::effective(&state.db, "subtitle.auto_profile").await?;
    let device = profile["use_intel_gpu"].as_bool().filter(|v| *v).map(|_| {
        std::env::var("INTEL_GPU_RENDER_DEVICE")
            .ok()
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| "/dev/dri/renderD128".into())
    });
    let mut cache = CACHE.lock().await;
    if let Some((time, key, value)) = cache.as_ref() {
        if time.elapsed() < Duration::from_secs(3) && *key == device {
            return Ok(value.clone());
        }
    }
    let value = sample_uncached(device.as_deref(), &state.config.storage_root).await?;
    *cache = Some((Instant::now(), device, value.clone()));
    Ok(value)
}
async fn system_resources(State(state): State<AppState>) -> AppResult<Json<Value>> {
    Ok(Json(sample(&state).await?))
}

// This projection is intentionally separate from the legacy task-list repair path.
const OVERVIEW_SQL: &str = r#"
WITH latest AS (
 SELECT DISTINCT ON(task_id) task_id,id,generation,state,current_stage,updated_at
 FROM vr2_workflows ORDER BY task_id,generation DESC,created_at DESC,id DESC
), classified AS (
 SELECT t.id,t.status::text status,t.created_at,t.updated_at,w.updated_at AS workflow_updated_at,w.state AS workflow_state,
 CASE WHEN t.status::text='canceled' OR w.state IN ('canceled','paused') THEN 'stopped'
 WHEN w.state='unknown' OR w.state='failed' OR t.status::text='failed' THEN 'attention'
 WHEN w.state='running' THEN 'active'
 WHEN t.status::text='published' THEN 'published'
 WHEN w.state='succeeded' THEN 'completed'
 WHEN w.state IS NULL AND t.status::text NOT IN ('ready_for_review','rendered') THEN 'active'
 ELSE 'other' END AS bucket
 FROM tasks t LEFT JOIN latest w ON w.task_id=t.id
), live AS (
 SELECT j.id,j.task_id,
 CASE WHEN j.stage='dubbing' AND j.result->'local_render_ready'='true'::jsonb THEN 'render' ELSE j.stage END stage,
 j.stage original_stage,CASE WHEN j.state='running' AND NOT COALESCE(j.lease_until>now(),false) THEN 'pending' ELSE j.state END state,
 j.started_at,j.created_at,j.updated_at,j.last_error,j.result,j.external_ticket,
 CASE WHEN j.stage='subtitle' THEN s.progress END subtitle_progress,
 CASE WHEN j.stage='download' THEN jsonb_build_object('progress',t.download_stage_percent,'speed',t.download_stage_speed,'eta_seconds',t.download_stage_eta_seconds) END download_progress,
 CASE WHEN j.stage='publish' THEN upload.progress END publish_progress,
 COALESCE(NULLIF(a.value_json->>'translated_title',''),NULLIF(a.value_json->>'source_title',''),NULLIF(t.publish_meta_json->>'title',''),t.source_url,'任务 '||left(t.id::text,8)) title
 FROM vr2_jobs j JOIN latest w ON w.id=j.workflow_id AND w.generation=j.generation
 JOIN tasks t ON t.id=j.task_id LEFT JOIN app_settings a ON a.key='task.title.'||t.id::text
 LEFT JOIN subtitle_jobs s ON s.id=j.id AND s.task_id=j.task_id AND j.stage='subtitle'
 LEFT JOIN LATERAL (SELECT p.upload_progress progress FROM publish_jobs p
  WHERE j.stage='publish' AND p.task_id=t.id AND p.state::text='submitting' AND p.upload_active
  ORDER BY p.updated_at DESC LIMIT 1) upload ON true
 WHERE w.state='running' AND t.runtime_owner='rust' AND t.status::text<>'canceled' AND j.state IN ('pending','running','awaiting')
), stages AS (
 SELECT stage,count(*) FILTER(WHERE state='running') running,count(*) FILTER(WHERE state='pending') pending,
 count(*) FILTER(WHERE state='awaiting') awaiting FROM live GROUP BY stage
), counts AS (
 SELECT count(*) FILTER(WHERE bucket='active') active,count(*) FILTER(WHERE bucket='attention') attention,
 count(*) FILTER(WHERE bucket='stopped') stopped,count(*) FILTER(WHERE status='published') published,
 count(*) FILTER(WHERE bucket='attention' AND workflow_state IS NOT NULL) native_attention,
 count(*) FILTER(WHERE workflow_state='succeeded') completed,count(*) total,
 count(*) FILTER(WHERE workflow_state='succeeded' AND workflow_updated_at>=date_trunc('day',now())) today_completed FROM classified
)
SELECT jsonb_build_object('sampled_at',now(),'counts',(SELECT to_jsonb(counts) FROM counts),
 'stages',COALESCE((SELECT jsonb_agg(to_jsonb(stages)) FROM stages),'[]'::jsonb),
 'attention_tasks',COALESCE((SELECT jsonb_agg(to_jsonb(x)) FROM (
 SELECT t.id,t.source_type::text source_type,t.source_url,t.source_license::text source_license,upper(t.status::text) status,t.priority,t.retry_count,t.error_code,t.error_message,t.created_at,t.updated_at,
 COALESCE(NULLIF(a.value_json->>'translated_title',''),NULLIF(a.value_json->>'source_title',''),t.publish_meta_json->>'title') display_title
 FROM classified c JOIN tasks t ON t.id=c.id LEFT JOIN app_settings a ON a.key='task.title.'||t.id::text
 WHERE c.bucket='attention' ORDER BY c.updated_at DESC LIMIT 6) x),'[]'::jsonb),
 'jobs',COALESCE((SELECT jsonb_agg(to_jsonb(x)) FROM (SELECT id,task_id,title,stage,original_stage,state,started_at,created_at,updated_at,left(last_error,300) error,
 external_ticket IS NOT NULL AS external,subtitle_progress,download_progress,publish_progress,
 result->'render_progress' render_progress,result->'dubbing_progress' dubbing_progress,result->'asr_assignment' asr_assignment
 FROM live ORDER BY (state='running') DESC,updated_at DESC LIMIT 40) x),'[]'::jsonb),
 'local_render',jsonb_build_object(
 'admitted',(SELECT count(*) FROM live WHERE stage='render' AND state='running' AND external_ticket IS NULL),
 'encoding',(SELECT count(*) FROM live WHERE stage='render' AND state='running' AND external_ticket IS NULL AND result#>>'{render_progress,operation}' IS DISTINCT FROM 'waiting_hardware_render' AND result->'render_progress' IS NOT NULL),
 'waiting',(SELECT count(*) FROM live WHERE stage='render' AND external_ticket IS NULL AND (state='pending' OR state='running' AND result#>>'{render_progress,operation}'='waiting_hardware_render')),
 'queued',(SELECT count(*) FROM live WHERE stage='render' AND external_ticket IS NULL AND state='pending'),
 'hardware_waiting',(SELECT count(*) FROM live WHERE stage='render' AND external_ticket IS NULL AND state='running' AND result#>>'{render_progress,operation}'='waiting_hardware_render'),
 'failures_1h',(SELECT count(*) FROM vr2_jobs WHERE (stage='render' OR stage='dubbing' AND result->'local_render_ready'='true'::jsonb) AND state='failed' AND updated_at>now()-interval '1 hour')),
 'gpu_deferred',(SELECT count(*) FROM live WHERE last_error='GPU not ready'),
 'gpu_deferred_at',(SELECT max(updated_at) FROM live WHERE last_error='GPU not ready'),
 'paused',COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false),
 'download_limit',COALESCE((SELECT value_json FROM app_settings WHERE key='workflow.youtube_download_concurrency'),'null'::jsonb))
"#;
fn stage_capacity(key: &str,default:i64)->i64 {
    std::env::var(key).ok().and_then(|v|v.parse().ok()).unwrap_or(default).clamp(1,32)
}
// One read-only snapshot per three seconds regardless of UI client count.
static OVERVIEW_CACHE: Mutex<Option<(Instant,Value)>>=Mutex::const_new(None);
fn unit_online(raw: &str)->Option<bool>{
    let fields:HashMap<_,_>=raw.lines().filter_map(|line|line.split_once('=')).collect();
    if fields.get("LoadState")!=Some(&"loaded"){return None}
    match fields.get("ActiveState").copied(){
        Some("active")=>Some(true),
        Some("inactive"|"failed"|"activating"|"deactivating")=>Some(false),
        _=>None
    }
}
async fn overview(State(state): State<AppState>) -> AppResult<Json<Value>> {
    let mut cache=OVERVIEW_CACHE.lock().await;
    if let Some((time,value))=cache.as_ref(){
        if time.elapsed()<Duration::from_secs(3){return Ok(Json(value.clone()))}
    }
    let mut result:Value=tokio::time::timeout(Duration::from_secs(4),sqlx::query_scalar(OVERVIEW_SQL).fetch_one(&state.db.pool))
        .await.map_err(|_|crate::AppError::Unavailable("overview database query timed out".into()))??;
    let render=crate::media::hardware_admission::render_capacity();
    result["capacities"]=json!({"download":crate::subtitle_queue_v1::read_concurrency(&result["download_limit"]),
        "subtitle":stage_capacity("VIDEOROLL_V2_SUBTITLE_SLOTS",3),"dubbing":stage_capacity("VIDEOROLL_V2_DUBBING_SLOTS",1).min(2)+crate::media::dubbing::cpu_extra_slots(),
        "render":render,"publish":stage_capacity("VIDEOROLL_V2_PUBLISH_SLOTS",1)});
    result.as_object_mut().unwrap().remove("download_limit");
    let (a,b)=tokio::join!(host_command("systemctl",&["show","videoroll-rust-worker.service","-p","LoadState","-p","ActiveState"]),
        host_command("systemctl",&["show","videoroll-rust@worker.service","-p","LoadState","-p","ActiveState"]));
    let states=[a.as_deref().and_then(unit_online),b.as_deref().and_then(unit_online)];
    let online=if states.contains(&Some(true)){Some(true)}else if states.contains(&Some(false)){Some(false)}else{None};
    result["local_render"]["online"]=json!(online);
    result["local_render"]["capacity"]=json!(render);
    result["local_render"]["accepting"]=json!(online.map(|on|on && result["paused"]!=true));
    result["local_render"]["worker_slots"]=json!(state.config.worker_count);
    *cache=Some((Instant::now(),result.clone()));
    Ok(Json(result))
}
pub fn router() -> Router<AppState> {
    Router::new().route("/system/resources", get(system_resources)).route("/system/overview",get(overview))
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn cpu_and_cgroup_samples_match_kernel_counters() {
        let a = cpu_snapshot("cpu 10 1 3 80 6 0 0 0 2 0").unwrap();
        let b = cpu_snapshot("cpu 30 1 3 100 6 0 0 0 12 0").unwrap();
        assert_eq!(cpu_percent(a, b), Some(50.));
        assert_eq!(cpu_percent(b, a), None);
        assert_eq!(cgroup_view("1000", "250", false).unwrap()["percent"], 25.0);
        assert!(cgroup_view("max", "0", false).is_none());
        assert!(cgroup_view("1152921504606846976", "0", true).is_none());
        assert_eq!(pmu_engines(&json!({"engines":{"Video":{"busy":25.5,"unit":"%"},"bad":{"busy":101.,"unit":"%"}}})).unwrap(),vec![json!({"name":"Video","percent":25.5})]);
    }
    #[tokio::test]
    async fn actual_host_resource_sample() {
        if std::env::var("VIDEOROLL_TEST_HOST_RESOURCES").is_err() {
            return;
        }
        let value = sample_uncached(Some("/dev/dri/renderD128"),Path::new("/")).await.unwrap();
        assert!(
            value["cpu"]["percent"]
                .as_f64()
                .is_some_and(|v| (0.0..=100.0).contains(&v))
        );
        assert_eq!(value["intel_gpu"]["available"], true);
        assert_eq!(value["intel_gpu"]["usage_supported"], true);
        assert!(!value["intel_gpu"]["engines"].as_array().unwrap().is_empty());
        println!(
            "PASS real host CPU and Intel PMU: {}",
            json!({"cpu":value["cpu"],"intel_gpu":value["intel_gpu"]})
        );
    }
    #[test]
    fn nvidia_and_worker_probes_do_not_invent_status() {
        let rows=nvidia_rows("0, Tesla V100, 32768, 8192, 24576, 57, 65, 111.2\n1, GPU, 8192, 0, 8192, N/A, N/A, N/A\ninvalid");
        assert_eq!(rows.len(),2);
        assert_eq!(rows[0]["used_mib"],8192.0);
        assert!(rows[1]["percent"].is_null());
        assert_eq!(unit_online("LoadState=loaded\nActiveState=active\n"),Some(true));
        assert_eq!(unit_online("LoadState=loaded\nActiveState=failed\n"),Some(false));
        assert_eq!(unit_online("LoadState=not-found\nActiveState=inactive\n"),None);
    }
    #[test]
    fn linux_meminfo_preserves_units_and_bounds() {
        assert_eq!(
            parse_meminfo("MemTotal: 8192 kB\nMemAvailable: 2048 kB\n"),
            Some((8_388_608, 6_291_456, 2_097_152))
        );
        assert_eq!(parse_meminfo("MemTotal: 12 kB\nMemAvailable: 14 kB"), None);
        assert_eq!(parse_meminfo(""), None);
    }
}
