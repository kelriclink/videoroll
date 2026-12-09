//! Spawn FFmpeg in a separate OS process. No native FFmpeg pointers cross Rust lifetimes.
use crate::media::{render_optimization as render_opt, render_devices as devices};
use crate::{AppError, AppResult, Config, Database, domain::WorkItem, storage::AssetRegistry};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    path::{Path, PathBuf},
    process::Stdio,
    time::Instant,
};
use tempfile::Builder;
use tokio::{fs, process::Command, io::{AsyncBufReadExt, BufReader, AsyncReadExt}};

// Per-task scope isolates telemetry for simultaneous native renders.
tokio::task_local! {
    static RENDER_TELEMETRY: RenderTelemetryOwned;
    static RENDER_ASSIGNMENT: RenderAssignment;
}
#[derive(Clone, Debug)]
struct RenderAssignment {
    id: String,
    backend: &'static str,
    codec: String,
    encoder: String,
    nvidia_uuid: Option<String>,
}
async fn assignment_progress(label:&str){
    if let Ok(t)=RENDER_TELEMETRY.try_with(|t|RenderTelemetryOwned{db:t.db.clone(),job_id:t.job_id,lease_token:t.lease_token,duration:t.duration}){
        write_render_progress(&t,0,0.0,0.0,0.0,label).await;
    }
}
struct RenderTelemetryOwned {
    db: Database,
    job_id: Uuid,
    lease_token: Uuid,
    duration: f64,
}
async fn write_render_progress(telemetry: &RenderTelemetryOwned, frame: i64, fps: f64, speed: f64, seconds: f64, label: &str) {
    let percent=if telemetry.duration>0.0 {(seconds/telemetry.duration*100.0).clamp(0.0,99.0)}else{0.0};
    let eta=if speed>0.0 && telemetry.duration>0.0 {Some(((telemetry.duration-seconds).max(0.0)/speed).round() as u64)}else{None};
    let mut report=json!({"frame":frame,"fps":fps,"speed":speed,"encoded_seconds":seconds,"duration_seconds":telemetry.duration,"progress":percent,"eta_seconds":eta,"operation":label,"observed_at":chrono::Utc::now()});
    if let Ok(a)=RENDER_ASSIGNMENT.try_with(Clone::clone) {
        report["device_id"]=json!(a.id);
        report["backend"]=json!(a.backend);
        report["codec"]=json!(a.codec);
        report["encoder"]=json!(a.encoder);
    }
    let result=tokio::time::timeout(std::time::Duration::from_secs(2),sqlx::query(
        "UPDATE operation_inbox SET result_json=COALESCE(result_json,'{}'::jsonb)||jsonb_build_object('render_progress',$3::jsonb) WHERE id=$1 AND lease_token=$2 AND status='running' AND lease_until>now()"
    ).bind(telemetry.job_id).bind(telemetry.lease_token).bind(report).execute(&telemetry.db.pool)).await;
    if !matches!(result,Ok(Ok(_))){tracing::debug!("render telemetry write deferred");}
}
pub(crate) async fn with_render_progress<T>(db:&Database,job:&WorkItem,duration:f64,future:impl std::future::Future<Output=AppResult<T>>)->AppResult<T>{
    let t=RenderTelemetryOwned{db:db.clone(),job_id:job.id,lease_token:job.lease_token,duration};
    RENDER_TELEMETRY.scope(t,future).await
}
use uuid::Uuid;

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(default)]
pub struct RenderProfile {
    pub burn_in: bool,
    pub soft_sub: bool,
    pub video_codec: String,
    pub use_intel_gpu: bool,
    pub video_crf: Option<u8>,
    pub video_preset: Option<String>,
    pub rate_control: Option<String>,
    pub bitrate_kbps: Option<u32>,
    pub ass_style: String,
}
impl Default for RenderProfile {
    fn default() -> Self {
        Self {
            burn_in: true,
            soft_sub: false,
            video_codec: "h264".into(),
            use_intel_gpu: false,
            video_crf: None,
            video_preset: None,
            rate_control: None,
            bitrate_kbps: None,
            ass_style: "clean_white".into(),
        }
    }
}
pub async fn profile(db: &Database, job: &WorkItem) -> AppResult<RenderProfile> {
    let runtime = crate::settings::effective(db, "subtitle.auto_profile").await?;
    let settings: Option<Value> =
        sqlx::query_scalar("SELECT configuration FROM vr2_workflows WHERE id=$1")
            .bind(job.workflow_id)
            .fetch_optional(&db.pool)
            .await?;
    // Explicit runtime-profile requests use the original UI defaults as well
    // as the current settings; ordinary existing workflows are unchanged.
    let runtime = if settings
        .as_ref()
        .is_some_and(|v| v["standalone_subtitle_runtime_profile"].as_bool()==Some(true)
            || v["legacy_auto_runtime_profile"].as_bool()==Some(true))
    {
        crate::subtitle_management_v1::normalized_profile(&runtime)
    } else {
        runtime
    };
    let mut p = serde_json::from_value::<RenderProfile>(runtime).unwrap_or_default();
    if let Some(overrides) = settings.and_then(|v| v.get("render").cloned()) {
        let override_values = serde_json::to_value(&p).unwrap_or_default();
        let mut combined = override_values;
        if let (Some(root), Some(ov)) = (combined.as_object_mut(), overrides.as_object()) {
            for (k, v) in ov {
                root.insert(k.clone(), v.clone());
            }
        }
        p = serde_json::from_value(combined)
            .map_err(|e| AppError::Invalid(format!("invalid render profile: {e}")))?;
    }
    Ok(p)
}
pub async fn latest_asset_key(
    db: &Database,
    task_id: Uuid,
    kind: &str,
) -> AppResult<Option<String>> {
    Ok(sqlx::query_scalar(
        "SELECT storage_key FROM assets WHERE task_id=$1 AND kind::text=$2 ORDER BY created_at DESC,id DESC LIMIT 1"
    ).bind(task_id).bind(kind).fetch_optional(&db.pool).await?)
}
pub(crate) fn ass_dimensions(media: &Value) -> (u32,u32) {
    let stream = media["streams"].as_array().and_then(|s|s.iter().find(|v|v["codec_type"]=="video"));
    let dim = |key: &str, fallback: u32| stream.and_then(|s|s[key].as_u64()).filter(|&v|v>0).and_then(|v|u32::try_from(v).ok()).unwrap_or(fallback);
    (dim("width",1920),dim("height",1080))
}

pub async fn probe_video(binary: &Path, path: &Path) -> AppResult<Value> {
    let output = Command::new(binary)
        .arg("-v")
        .arg("error")
        .arg("-show_entries")
        .arg("format=duration,format_name,bit_rate:stream=codec_type,codec_name,width,height,pix_fmt,bits_per_raw_sample,avg_frame_rate,r_frame_rate,bit_rate")
        .arg("-of")
        .arg("json")
        .arg(path)
        .stdin(Stdio::null())
        .kill_on_drop(true)
        .output()
        .await?;
    if !output.status.success() {
        return Err(AppError::Unavailable(
            "ffprobe cannot parse the rendered media".into(),
        ));
    }
    let json: Value = serde_json::from_slice(&output.stdout)
        .map_err(|_| AppError::Unavailable("invalid ffprobe output".into()))?;
    let duration = json
        .get("format")
        .and_then(|v| v.get("duration"))
        .and_then(Value::as_str)
        .and_then(|s| s.parse::<f64>().ok())
        .unwrap_or(0.0);
    let video = json
        .get("streams")
        .and_then(Value::as_array)
        .is_some_and(|v| {
            v.iter()
                .any(|x| x.get("codec_type").and_then(Value::as_str) == Some("video"))
        });
    if !video || !duration.is_finite() || duration < 0.1 {
        return Err(AppError::Unavailable(
            "media missing a valid video stream or duration".into(),
        ));
    }
    Ok(json)
}
/// ffmpeg has its own filter syntax even when argv bypasses a shell. Use a
/// temporary path with a fixed UUID basename and no user-controlled quotes.
fn ffmpeg_subtitle_filter(path: &Path) -> AppResult<String> {
    let s = path
        .to_str()
        .ok_or_else(|| AppError::Invalid("non-UTF8 subtitle path".into()))?;
    if s.chars().any(|c| {
        matches!(
            c,
            '\'' | ':' | '[' | ']' | ',' | ';' | '\\' | '\n' | '\r' | '='
        )
    }) {
        return Err(AppError::Invalid(
            "subtitle path contains FFmpeg filter syntax".into(),
        ));
    }
    Ok(format!("subtitles={s}"))
}
/// Pure command-argument generation; the input never passes through a shell.
pub fn encode_args(
    source: &Path,
    output: &Path,
    subtitle_path: Option<&Path>,
    profile: &RenderProfile,
    device: Option<&str>,
) -> AppResult<Vec<String>> {
    let allowed_preset = profile
        .video_preset
        .as_deref()
        .filter(|s| {
            matches!(
                *s,
                "ultrafast"
                    | "superfast"
                    | "veryfast"
                    | "faster"
                    | "fast"
                    | "medium"
                    | "slow"
                    | "slower"
                    | "veryslow"
                    | "placebo"
            )
        })
        .unwrap_or("medium");
    let codec = match profile.video_codec.as_str() {
        "h264" | "avc" => "h264",
        "hevc" | "h265" => "hevc",
        "av1" => "av1",
        _ => {
            return Err(AppError::Invalid(
                "unsupported requested video codec".into(),
            ));
        }
    };
    let crf = profile.video_crf.unwrap_or(if codec=="av1"{24}else{23}).min(if codec=="av1"{63}else{51});
    let mut args = vec!["-hide_banner", "-nostdin", "-y", "-v", "warning", "-i"]
        .into_iter()
        .map(str::to_owned)
        .collect::<Vec<_>>();
    args.push(source.to_string_lossy().to_string());
    if let Some(sub) = subtitle_path {
        args.push("-vf".into());
        args.push(ffmpeg_subtitle_filter(sub)?);
    }
    let gpu = profile.use_intel_gpu && device.is_some();
    let encoder = if gpu {
        match codec {
            "h264" => "h264_vaapi",
            "hevc" => "hevc_vaapi",
            _ => "av1_vaapi",
        }
    } else {
        match codec {
            "h264" => "libx264",
            "hevc" => "libx265",
            _ => "libsvtav1",
        }
    };
    if gpu {
        // Render ASS/subtitles on CPU first; upload only the finished NV12 frames.
        let vf = if let Some(sub) = subtitle_path {
            format!("{},format=nv12,hwupload", ffmpeg_subtitle_filter(sub)?)
        } else {
            "format=nv12,hwupload".to_string()
        };
        if let Some(index) = args.iter().position(|v| v == "-vf") {
            args[index + 1] = vf
        } else {
            args.push("-vf".into());
            args.push(vf);
        }
        args.push("-vaapi_device".into());
        args.push(device.unwrap().to_owned());
    }
    if gpu {
        args.extend(vaapi_encoder_args(profile, codec, None));
    } else if codec == "av1" {
        args.extend(["-c:v".into(), encoder.into()]);
        args.push("-crf".into());
        args.push(crf.to_string());
        args.push("-preset".into());
        // Preserve the native default but honor the saved numeric SVT preset.
        let preset=profile.video_preset.as_deref().and_then(|s|s.trim().parse::<i32>().ok())
            .map(|n|n.clamp(0,13)).unwrap_or(4);
        args.push(preset.to_string());
    } else {
        args.extend(["-c:v".into(),encoder.into()]);
        args.push("-crf".into());
        args.push(crf.to_string());
        args.push("-preset".into());
        args.push(allowed_preset.into());
    }
    args.extend(
        [
            "-map",
            "0:v:0",
            "-fps_mode",
            "passthrough",
            "-map",
            "0:a?",
            "-c:a",
            "copy",
            "-movflags",
            "+faststart",
        ]
        .into_iter()
        .map(str::to_owned),
    );
    args.push(output.to_string_lossy().to_string());
    Ok(args)
}
#[derive(Debug, Clone)]
struct RenderInfo {
    width: u32,
    height: u32,
    duration_seconds: f64,
    frame_rate: String,
    pixel_format: String,
    bit_depth: u32,
}
fn render_info(probe: &Value) -> AppResult<RenderInfo> {
    let streams = probe
        .get("streams")
        .and_then(Value::as_array)
        .ok_or_else(|| AppError::Unavailable("ffprobe video stream missing".into()))?;
    let stream = streams
        .iter()
        .find(|row| row.get("codec_type").and_then(Value::as_str) == Some("video"))
        .ok_or_else(|| AppError::Unavailable("ffprobe video stream missing".into()))?;
    let number = |key: &str| {
        stream
            .get(key)
            .and_then(Value::as_u64)
            .unwrap_or(0)
            .min(u32::MAX as u64) as u32
    };
    let duration = probe
        .get("format")
        .and_then(|v| v.get("duration"))
        .and_then(|v| {
            v.as_str()
                .and_then(|s| s.parse::<f64>().ok())
                .or_else(|| v.as_f64())
        })
        .filter(|v| v.is_finite() && *v > 0.0)
        .ok_or_else(|| AppError::Unavailable("ffprobe video duration missing".into()))?;
    let pixel_format = stream
        .get("pix_fmt")
        .and_then(Value::as_str)
        .unwrap_or("yuv420p")
        .to_owned();
    let raw_depth = stream.get("bits_per_raw_sample").and_then(|v| {
        v.as_str()
            .and_then(|s| s.parse::<u32>().ok())
            .or_else(|| v.as_u64().map(|n| n as u32))
    });
    let bit_depth = render_opt::pixel_format_bit_depth(&pixel_format, raw_depth);
    let frame_rate = ["avg_frame_rate", "r_frame_rate"]
        .iter()
        .filter_map(|key| stream.get(*key).and_then(Value::as_str))
        .find(|rate| render_opt::parse_rational(rate).is_some())
        .unwrap_or("30/1")
        .to_owned();
    let width = number("width");
    let height = number("height");
    if width == 0 || height == 0 {
        return Err(AppError::Unavailable(
            "ffprobe video dimensions invalid".into(),
        ));
    }
    Ok(RenderInfo {
        width,
        height,
        duration_seconds: duration,
        frame_rate,
        pixel_format,
        bit_depth,
    })
}
fn vaapi_device_args(device: &str) -> Vec<String> {
    vec![
        "-init_hw_device".into(),
        format!("vaapi=va:{device}"),
        "-filter_hw_device".into(),
        "va".into(),
    ]
}
fn vaapi_decode_args() -> Vec<String> {
    vec![
        "-hwaccel".into(),
        "vaapi".into(),
        "-hwaccel_device".into(),
        "va".into(),
        "-hwaccel_output_format".into(),
        "vaapi".into(),
    ]
}
fn ffmpeg_ass_filter(path: &Path) -> AppResult<String> {
    let filter = ffmpeg_subtitle_filter(path)?;
    let path = filter
        .strip_prefix("subtitles=")
        .ok_or_else(|| AppError::Invalid("invalid ASS filter path".into()))?;
    Ok(format!("ass={path}:alpha=1"))
}
async fn ffmpeg_filter_available(config: &Config, name: &str) -> bool {
    let output = Command::new(&config.ffmpeg_binary)
        .args(["-hide_banner", "-filters"])
        .stdin(Stdio::null())
        .kill_on_drop(true)
        .output()
        .await;
    let Ok(output) = output else { return false };
    let text = format!(
        "{}{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    text.lines()
        .any(|line| line.split_whitespace().nth(1) == Some(name))
}
async fn run_ffmpeg(config: &Config, args: &[String], label: &str) -> AppResult<()> {
    let telemetry=RENDER_TELEMETRY.try_with(|t|RenderTelemetryOwned{db:t.db.clone(),job_id:t.job_id,lease_token:t.lease_token,duration:t.duration}).ok();
    let encode=matches!(label,"VAAPI subtitle overlay"|"VAAPI legacy subtitle render"|"NVENC subtitle overlay"|"NVENC legacy subtitle render"|"software render"|"soft subtitle mux");
    let mut command=Command::new(&config.ffmpeg_binary);
    if label.starts_with("NVENC") {
        if let Ok(Some(uuid))=RENDER_ASSIGNMENT.try_with(|a|a.nvidia_uuid.clone()){
            command.env("CUDA_VISIBLE_DEVICES",uuid);
        }
    }
    let (status,stderr_bytes)=if let Some(t)=telemetry.filter(|_|encode){
        let mut child=command
            .args(["-progress","pipe:1","-nostats","-stats_period","10"])
            .args(args).stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::piped())
            .kill_on_drop(true).spawn()?;
        let stdout=child.stdout.take().ok_or_else(||AppError::Unavailable("FFmpeg progress pipe absent".into()))?;
        let mut stderr=child.stderr.take().ok_or_else(||AppError::Unavailable("FFmpeg error pipe absent".into()))?;
        let progress=async {
            let mut lines=BufReader::new(stdout).lines();
            let (mut frame,mut fps,mut speed,mut seconds)=(0i64,0.0f64,0.0f64,0.0f64);
            while let Some(line)=lines.next_line().await?{
                if let Some((key,value))=line.split_once('='){
                    match key {
                        "frame"=>frame=value.trim().parse().unwrap_or(0),
                        "fps"=>fps=value.trim().parse().unwrap_or(0.0),
                        "speed"=>speed=value.trim().trim_end_matches('x').parse().unwrap_or(0.0),
                        "out_time_us"=>seconds=value.trim().parse::<f64>().unwrap_or(0.0)/1_000_000.0,
                        "progress"=>{write_render_progress(&t,frame,fps,speed,seconds.max(0.0),label).await;},
                        _=>{}
                    }
                }
            }
            Ok::<(),std::io::Error>(())
        };
        let errors=async {
            let mut tail=Vec::new();let mut chunk=[0u8;8192];
            loop {let n=stderr.read(&mut chunk).await?;if n==0{break;}tail.extend_from_slice(&chunk[..n]);if tail.len()>8192{tail.drain(..tail.len()-8192);}}
            Ok::<Vec<u8>,std::io::Error>(tail)
        };
        let (_,stderr_bytes,status)=tokio::try_join!(progress,errors,child.wait())?;
        (status,stderr_bytes)
    }else{
        let output=command.args(args).stdin(Stdio::null()).kill_on_drop(true).output().await?;
        (output.status,output.stderr)
    };
    if status.success() { return Ok(()); }
    let stderr = String::from_utf8_lossy(&stderr_bytes);
    let detail = stderr
        .chars()
        .rev()
        .take(1600)
        .collect::<String>()
        .chars()
        .rev()
        .collect::<String>();
    tracing::warn!(operation=label,status=%status,stderr=%detail,"FFmpeg media operation failed");
    Err(AppError::Unavailable(format!("FFmpeg {label} failed with {status}")))
}
async fn vaapi_decode_preflight(
    config: &Config,
    source: &Path,
    device: &str,
    vaapi_format: &str,
    software_format: &str,
) -> bool {
    let mut args = vec![
        "-hide_banner".into(),
        "-nostdin".into(),
        "-v".into(),
        "error".into(),
    ];
    args.extend(vaapi_device_args(device));
    args.extend(vaapi_decode_args());
    args.extend([
        "-i".into(),
        source.to_string_lossy().to_string(),
        "-map".into(),
        "0:v:0".into(),
        "-frames:v".into(),
        "1".into(),
        "-an".into(),
        "-sn".into(),
        "-dn".into(),
        "-vf".into(),
        format!("scale_vaapi=format={vaapi_format},hwdownload,format={software_format}"),
        "-f".into(),
        "null".into(),
        "-".into(),
    ]);
    match run_ffmpeg(config, &args, "VAAPI decode preflight").await {
        Ok(()) => true,
        Err(error) => {
            tracing::warn!(error=%error,"VAAPI decode unavailable; using software decode and GPU upload");
            false
        }
    }
}
fn intel_h264_preset_quality(preset: Option<&str>) -> Option<u8> {
    match preset?.trim().to_ascii_lowercase().as_str() {
        "placebo" | "veryslow" => Some(1),
        "slower" => Some(2),
        "slow" => Some(3),
        "medium" => Some(4),
        "fast" => Some(5),
        "faster" => Some(6),
        "veryfast" => Some(7),
        "superfast" | "ultrafast" => Some(8),
        _ => None,
    }
}
fn intel_av1_preset_quality(preset: Option<&str>) -> Option<u8> {
    if let Some(value) = intel_h264_preset_quality(preset) {
        return Some(value);
    }
    let number = preset?.trim().parse::<i32>().ok()?.clamp(0, 13);
    Some(1 + ((number as f64 * 7.0 / 13.0).round() as u8))
}
// Null quality selects automatic bitrate. Explicit quality retains CQP.
// Container bitrate is not a substitute for the selected video stream rate.
fn adaptive_av1_bitrate(profile: &RenderProfile, probe: &Value) -> Option<u64> {
    if profile.video_codec != "av1" || profile.video_crf.is_some()
        || profile.rate_control.as_deref().is_some_and(|v|v!="auto") {
        return None;
    }
    adaptive_source_bitrate(probe,0.016)
}
// NVIDIA auto mode uses the device QP only as a fallback; fixed modes
// retain their explicit settings. HEVC/H.264 use a higher pixel-rate floor
// than AV1, since they are less efficient at equivalent quality.
fn adaptive_nvenc_bitrate(profile:&RenderProfile,probe:&Value)->Option<u64>{
    if profile.rate_control.as_deref()!=Some("auto"){return None;}
    let floor=match devices::normalized_codec(&profile.video_codec)? {
        "hevc"=>0.024,
        "h264"=>0.032,
        _=>return None,
    };
    adaptive_source_bitrate(probe,floor)
}
fn adaptive_source_bitrate(probe:&Value,bits_per_pixel_frame:f64)->Option<u64>{
    let info = render_info(probe).ok()?;
    let value = &probe["streams"].as_array()?.iter().find(|s| s["codec_type"] == "video")?["bit_rate"];
    let source = value.as_u64().or_else(|| value.as_str()?.parse().ok())?;
    if source == 0 || source > 120_000_000 { return None; }
    let fps = render_opt::parse_rational(&info.frame_rate)?;
    if !fps.is_finite() || fps <= 0.0 || fps > 240.0 { return None; }
    // 50% generational/subtitle headroom, with a pixel-rate floor.
    let floor = (info.width as f64 * info.height as f64 * fps * bits_per_pixel_frame).ceil() as u64;
    let target = source.saturating_mul(3).div_ceil(2).max(floor).clamp(250_000,120_000_000);
    Some(target.div_ceil(1000)*1000)
}
fn vaapi_encoder_args(profile: &RenderProfile, codec: &str, target: Option<u64>) -> Vec<String> {
    let quality = profile.video_crf.unwrap_or(if codec=="av1"{24}else{23});
    let (encoder, flag, max_quality) = match codec {
        "h264" => ("h264_vaapi", "-qp", 51),
        "hevc" => ("hevc_vaapi", "-qp", 51),
        _ => ("av1_vaapi", "-global_quality", 63),
    };
    let mut args = vec!["-c:v".into(), encoder.into()];
    let explicit=profile.rate_control.as_deref();
    let rate=profile.bitrate_kbps.filter(|v|(100..=120000).contains(v)).map(|v|u64::from(v)*1000);
    let selected=match explicit {
        Some("cbr")=>rate.map(|v|("CBR",v)),
        Some("vbr")=>rate.map(|v|("VBR",v)),
        Some("cqp")=>None,
        _=>target.filter(|_|codec=="av1" && profile.video_crf.is_none()).map(|v|("VBR",v)),
    };
    if let Some((mode,rate)) = selected {
        args.extend(["-rc_mode".into(),mode.into(),"-b:v".into(),rate.to_string(),
            "-maxrate".into(),rate.saturating_mul(if mode=="CBR"{1}else{2}).to_string(),"-bufsize".into(),rate.saturating_mul(if mode=="CBR"{2}else{4}).to_string()]);
    } else {
        args.extend(["-rc_mode".into(),"CQP".into(),flag.into(),quality.min(max_quality).to_string()]);
    }
    let preset_quality = intel_av1_preset_quality(profile.video_preset.as_deref());
    if let Some(preset) = preset_quality {
        args.extend(["-quality".into(), preset.to_string()]);
    }
    args
}

struct EventCache {
    timeline: PathBuf,
    frame_count: usize,
    unique_textures: usize,
    cache_bytes: u64,
    build_seconds: f64,
    savings_ratio: f64,
}
async fn build_event_cache(
    config: &Config,
    ass_path: &Path,
    ass_text: &str,
    width: u32,
    overlay_height: u32,
    overlay_rate: &str,
    duration: f64,
    work_dir: &Path,
) -> AppResult<Option<EventCache>> {
    let (plan, reason) = render_opt::plan_event_cache(ass_text, overlay_rate, duration);
    let Some(plan) = plan else {
        tracing::info!(reason=%reason,"ASS event cache skipped");
        return Ok(None);
    };
    let started = Instant::now();
    let dir = work_dir.join("ass-event-cache");
    fs::create_dir_all(&dir).await?;
    let blank = dir.join("blank.png");
    let clock = dir.join("clock.ffconcat");
    let blank_args = vec![
        "-hide_banner".into(),
        "-nostdin".into(),
        "-loglevel".into(),
        "error".into(),
        "-y".into(),
        "-f".into(),
        "lavfi".into(),
        "-i".into(),
        format!("color=c=black@0.0:s={width}x{overlay_height}:r=1,format=rgba"),
        "-frames:v".into(),
        "1".into(),
        blank.to_string_lossy().to_string(),
    ];
    run_ffmpeg(config, &blank_args, "ASS event cache blank frame").await?;
    let mut clock_lines = vec!["ffconcat version 1.0".to_owned()];
    for (index, boundary) in plan.boundaries_us.iter().enumerate() {
        clock_lines.push("file blank.png".into());
        clock_lines.push("option framerate 1000".into());
        if let Some(next) = plan.boundaries_us.get(index + 1) {
            let delta = next.saturating_sub(*boundary);
            if delta == 0 {
                return Err(AppError::Invalid(
                    "ASS event timestamps are not strictly increasing".into(),
                ));
            }
            clock_lines.push(format!("duration {:.6}", delta as f64 / 1_000_000.0));
        }
    }
    fs::write(&clock, clock_lines.join("\n") + "\n").await?;
    let ass_filter = ffmpeg_ass_filter(ass_path)?;
    let pattern = dir.join("state_%06d.png");
    let render_args = vec![
        "-hide_banner".into(),
        "-nostdin".into(),
        "-loglevel".into(),
        "error".into(),
        "-y".into(),
        "-f".into(),
        "concat".into(),
        "-safe".into(),
        "0".into(),
        "-i".into(),
        clock.to_string_lossy().to_string(),
        "-vf".into(),
        format!("{ass_filter},format=rgba"),
        "-fps_mode".into(),
        "passthrough".into(),
        pattern.to_string_lossy().to_string(),
    ];
    run_ffmpeg(config, &render_args, "ASS event cache rasterization").await?;
    let mut entries = fs::read_dir(&dir).await?;
    let mut frames = Vec::new();
    while let Some(entry) = entries.next_entry().await? {
        let path = entry.path();
        let name = path.file_name().and_then(|s| s.to_str()).unwrap_or("");
        if name.starts_with("state_") && name.ends_with(".png") {
            frames.push(path)
        }
    }
    frames.sort();
    if frames.len() != plan.boundaries_us.len() {
        return Err(AppError::Unavailable(format!(
            "ASS event cache frame count mismatch: expected={} actual={}",
            plan.boundaries_us.len(),
            frames.len()
        )));
    }
    // Reuse identical rasterized visual states; merge adjacent identical
    // states without changing the timestamps of later texture transitions.
    use sha2::{Digest,Sha256};
    let mut cache_bytes=0_u64;
    let mut textures=std::collections::HashMap::<[u8;32],PathBuf>::new();
    let mut timeline_states=Vec::<(u64,PathBuf)>::new();
    for (index,path) in frames.iter().enumerate(){
        let data=fs::read(path).await?;
        let digest:[u8;32]=Sha256::digest(&data).into();
        let texture=if let Some(existing)=textures.get(&digest){
            fs::remove_file(path).await?;
            existing.clone()
        }else{
            cache_bytes=cache_bytes.saturating_add(data.len() as u64);
            textures.insert(digest,path.clone());
            path.clone()
        };
        if timeline_states.last().is_none_or(|(_,old)|old!=&texture){
            timeline_states.push((plan.boundaries_us[index],texture));
        }
    }
    // PNG cache is disk-backed, not a resident RGBA frame buffer.
    // Bound disk use per render and preserve the fallback on oversized inputs.
    let max_cache_mib=std::env::var("VIDEOROLL_V2_ASS_CACHE_MIB").ok().and_then(|v|v.parse::<u64>().ok()).unwrap_or(512).clamp(64,1024);
    if cache_bytes > max_cache_mib * 1024 * 1024 {
        tracing::warn!(cache_bytes,max_cache_mib,
            "ASS event cache exceeds configured disk budget; using live overlay"
        );
        return Ok(None);
    }
    let mut timeline_lines = vec!["ffconcat version 1.0".to_owned()];
    for (index, (boundary,path)) in timeline_states.iter().enumerate() {
        let name = path
            .file_name()
            .and_then(|s| s.to_str())
            .ok_or_else(|| AppError::Invalid("invalid event cache image filename".into()))?;
        if !name.starts_with("state_") || !name.ends_with(".png") {
            return Err(AppError::Invalid(
                "unsafe event cache image filename".into(),
            ));
        }
        timeline_lines.push(format!("file {name}"));
        timeline_lines.push("option framerate 1000".into());
        if let Some((next,_)) = timeline_states.get(index + 1) {
            timeline_lines.push(format!(
                "duration {:.6}",
                next.saturating_sub(*boundary) as f64 / 1_000_000.0
            ));
        }
    }
    let timeline = dir.join("overlay_events.ffconcat");
    fs::write(&timeline, timeline_lines.join("\n") + "\n").await?;
    Ok(Some(EventCache {
        timeline,
        frame_count: timeline_states.len(),
        unique_textures: textures.len(),
        cache_bytes,
        build_seconds: started.elapsed().as_secs_f64(),
        savings_ratio: timeline_states.len() as f64 / plan.output_frame_count.max(1) as f64,
    }))
}
async fn run_vaapi_overlay(
    config: &Config,
    source: &Path,
    output: &Path,
    device: &str,
    hw_decode: bool,
    vaapi_format: &str,
    software_format: &str,
    profile: &RenderProfile,
    codec: &str,
    target_bitrate: Option<u64>,
    video_width: u32,
    overlay_height: u32,
    overlay_y: u32,
    overlay_rate: &str,
    ass_path: Option<&Path>,
    timeline: Option<&Path>,
) -> AppResult<()> {
    let mut args = vec![
        "-hide_banner".into(),
        "-nostdin".into(),
        "-y".into(),
        "-v".into(),
        "warning".into(),
    ];
    args.extend(vaapi_device_args(device));
    if hw_decode {
        args.extend(vaapi_decode_args())
    }
    args.extend(["-i".into(), source.to_string_lossy().to_string()]);
    if let Some(path) = timeline {
        args.extend([
            "-f".into(),
            "concat".into(),
            "-safe".into(),
            "0".into(),
            "-i".into(),
            path.to_string_lossy().to_string(),
        ]);
    } else {
        args.extend(["-f".into(),"lavfi".into(),"-i".into(),format!("color=c=black@0.0:s={video_width}x{overlay_height}:r={overlay_rate},format=yuva420p")]);
    }
    let main = if hw_decode {
        format!("scale_vaapi=format={vaapi_format}")
    } else {
        format!("format={software_format},hwupload")
    };
    let graph = if timeline.is_some() {
        format!(
            "[0:v]{main}[main];[1:v]format=bgra,hwupload[sub];[main][sub]overlay_vaapi=x=0:y={overlay_y}:shortest=0:repeatlast=1:eof_action=repeat[out]"
        )
    } else {
        let ass = ffmpeg_ass_filter(
            ass_path.ok_or_else(|| AppError::Invalid("live overlay ASS path missing".into()))?,
        )?;
        format!(
            "[0:v]{main}[main];[1:v]{ass},format=bgra,hwupload[sub];[main][sub]overlay_vaapi=x=0:y={overlay_y}:shortest=1[out]"
        )
    };
    args.extend([
        "-filter_complex".into(),
        graph,
        "-map".into(),
        "[out]".into(),
    ]);
    args.extend(vaapi_encoder_args(profile, codec,target_bitrate));
    args.extend([
        "-fps_mode".into(),
        "passthrough".into(),
        "-map".into(),
        "0:a?".into(),
        "-c:a".into(),
        "copy".into(),
        "-movflags".into(),
        "+faststart".into(),
        output.to_string_lossy().to_string(),
    ]);
    run_ffmpeg(config, &args, "VAAPI subtitle overlay").await
}
async fn run_vaapi_legacy(
    config: &Config,
    source: &Path,
    output: &Path,
    subtitle: Option<&Path>,
    device: &str,
    hw_decode: bool,
    vaapi_format: &str,
    software_format: &str,
    profile: &RenderProfile,
    codec: &str,
    target_bitrate: Option<u64>,
) -> AppResult<()> {
    let mut args = vec![
        "-hide_banner".into(),
        "-nostdin".into(),
        "-y".into(),
        "-v".into(),
        "warning".into(),
    ];
    args.extend(vaapi_device_args(device));
    if hw_decode {
        args.extend(vaapi_decode_args())
    }
    args.extend(["-i".into(), source.to_string_lossy().to_string()]);
    let filter = if let Some(sub) = subtitle {
        let sub = ffmpeg_subtitle_filter(sub)?;
        if hw_decode {
            format!(
                "scale_vaapi=format={vaapi_format},hwdownload,format={software_format},{sub},format={software_format},hwupload"
            )
        } else {
            format!("{sub},format={software_format},hwupload")
        }
    } else if hw_decode {
        format!("scale_vaapi=format={vaapi_format}")
    } else {
        format!("format={software_format},hwupload")
    };
    args.extend(["-vf".into(), filter]);
    args.extend(vaapi_encoder_args(profile, codec,target_bitrate));
    args.extend([
        "-fps_mode".into(),
        "passthrough".into(),
        "-map".into(),
        "0:v:0".into(),
        "-map".into(),
        "0:a?".into(),
        "-c:a".into(),
        "copy".into(),
        "-movflags".into(),
        "+faststart".into(),
        output.to_string_lossy().to_string(),
    ]);
    run_ffmpeg(config, &args, "VAAPI legacy subtitle render").await
}
async fn render_intel_gpu(
    config: &Config,
    source: &Path,
    output: &Path,
    subtitle: Option<&Path>,
    profile: &RenderProfile,
    device: &str,
    probe: &Value,
    target_bitrate: Option<u64>,
) -> AppResult<Value> {
    let info = render_info(probe)?;
    let codec = match profile.video_codec.as_str() {
        "h264" | "avc" => "h264",
        "hevc" | "h265" => "hevc",
        "av1" => "av1",
        _ => {
            return Err(AppError::Invalid(
                "unsupported requested video codec".into(),
            ));
        }
    };
    let preserve_10bit = info.bit_depth > 8 && codec == "av1";
    let vaapi_format = if preserve_10bit { "p010" } else { "nv12" };
    let software_format = if preserve_10bit { "p010le" } else { "nv12" };
    let tick=Instant::now();
    let hw_decode =
        vaapi_decode_preflight(config, source, device, vaapi_format, software_format).await;
    let preflight_seconds=tick.elapsed().as_secs_f64();
    let tick=Instant::now();
    let overlay_available = ffmpeg_filter_available(config, "overlay_vaapi").await;
    let filter_probe_seconds=tick.elapsed().as_secs_f64();
    let mut metrics = json!({"encoder":format!("{codec}_vaapi"),"decode_mode":if hw_decode{"vaapi"}else{"software-upload"},"source_bit_depth":info.bit_depth,"output_bit_depth":if preserve_10bit{10}else{8},"source_pixel_format":info.pixel_format,"source_frame_rate":info.frame_rate,"source_duration_seconds":info.duration_seconds,"video_width":info.width,"video_height":info.height,"overlay_vaapi_available":overlay_available});
    metrics["audio_mode"]=json!("copy");
    let explicit_bitrate=profile.bitrate_kbps.filter(|_|matches!(profile.rate_control.as_deref(),Some("vbr"|"cbr"))).map(|v|u64::from(v)*1000);
    let effective_bitrate=explicit_bitrate.or(target_bitrate);
    metrics["video_rate_control"]=json!(if explicit_bitrate.is_some() && profile.rate_control.as_deref()==Some("cbr"){"CBR"}else if effective_bitrate.is_some(){"VBR"}else{"CQP"});
    metrics["target_video_bitrate"]=json!(effective_bitrate);
    metrics["video_quantizer"]=json!(if effective_bitrate.is_some(){None}else{Some(profile.video_crf.unwrap_or(if codec=="av1"{24}else{23}).min(if codec=="av1"{63}else{51}))});
    metrics["vaapi_preflight_seconds"]=json!(preflight_seconds);
    metrics["overlay_filter_probe_seconds"]=json!(filter_probe_seconds);
    if let Some(subtitle) = subtitle.filter(|_| overlay_available) {
        let ass_text = fs::read_to_string(subtitle).await?;
        let parent = output.parent().unwrap_or_else(|| Path::new("."));
        let work = Builder::new()
            .prefix("videoroll-render-")
            .tempdir_in(parent)?;
        let band = render_opt::prepare_overlay_band(&ass_text, info.width, info.height);
        let (overlay_ass, overlay_height, band_used) = if let Some((script, height)) = band {
            let path = work.path().join("subtitle-band.ass");
            fs::write(&path, script).await?;
            (path, height, true)
        } else {
            (subtitle.to_path_buf(), info.height, false)
        };
        let static_overlay = render_opt::ass_is_static(&ass_text);
        // Exact event times for static ASS; the compatibility fallback uses
        // the original video cadence, not a 15fps approximation.
        let overlay_rate = info.frame_rate.clone();
        let overlay_y = info.height.saturating_sub(overlay_height);
        let mut event_cache = None;
        if static_overlay {
            let (cache_plan, cache_reason) =
                render_opt::plan_event_cache(&ass_text, &overlay_rate, info.duration_seconds);
            if cache_plan.is_none() {
                metrics["event_cache_skip_reason"] = json!(cache_reason);
            }
            match build_event_cache(
                config,
                &overlay_ass,
                &ass_text,
                info.width,
                overlay_height,
                &overlay_rate,
                info.duration_seconds,
                work.path(),
            )
            .await
            {
                Ok(cache) => event_cache = cache,
                Err(error) => {
                    metrics["event_cache_build_fallback"] = json!(error.to_string());
                    tracing::warn!(error=%error,"ASS event cache failed; using live VAAPI overlay")
                }
            }
        }
        if let Some(cache) = event_cache.as_ref() {
            let encode_started=Instant::now();
            match run_vaapi_overlay(
                config,
                source,
                output,
                device,
                hw_decode,
                vaapi_format,
                software_format,
                profile,
                codec,
                target_bitrate,
                info.width,
                overlay_height,
                overlay_y,
                &overlay_rate,
                None,
                Some(&cache.timeline),
            )
            .await
            {
                Ok(()) => {
                    metrics["ffmpeg_encode_seconds"]=json!(encode_started.elapsed().as_secs_f64());
                    metrics["subtitle_overlay_mode"] = json!("event-vfr");
                    metrics["subtitle_overlay_fps"] = json!(overlay_rate);
                    metrics["subtitle_event_cache_states"] = json!(cache.frame_count);
                    metrics["subtitle_event_cache_unique_textures"] = json!(cache.unique_textures);
                    metrics["subtitle_event_cache_bytes"] = json!(cache.cache_bytes);
                    metrics["subtitle_event_cache_build_seconds"] = json!(cache.build_seconds);
                    metrics["subtitle_event_cache_savings_ratio"] = json!(cache.savings_ratio);
                    return Ok(metrics);
                }
                Err(error) => {
                    metrics["event_cache_overlay_fallback"] = json!(error.to_string());
                    tracing::warn!(error=%error,"ASS event-cache overlay failed; retrying live overlay");
                    let _ = fs::remove_file(output).await;
                }
            }
        }
        let encode_started=Instant::now();
        match run_vaapi_overlay(
            config,
            source,
            output,
            device,
            hw_decode,
            vaapi_format,
            software_format,
            profile,
            codec,
            target_bitrate,
            info.width,
            overlay_height,
            overlay_y,
            &overlay_rate,
            Some(&overlay_ass),
            None,
        )
        .await
        {
            Ok(()) => {
                metrics["ffmpeg_encode_seconds"]=json!(encode_started.elapsed().as_secs_f64());
                metrics["subtitle_overlay_mode"] = json!(if static_overlay {
                    "live-static"
                } else if band_used {
                    "live-band-dynamic"
                } else {
                    "live-full-frame"
                });
                metrics["subtitle_overlay_fps"] = json!(overlay_rate);
                return Ok(metrics);
            }
            Err(error) => {
                metrics["live_overlay_fallback"] = json!(error.to_string());
                tracing::warn!(error=%error,"live VAAPI overlay failed; retrying legacy CPU ASS composition");
                let _ = fs::remove_file(output).await;
            }
        }
        run_vaapi_legacy(
            config,
            source,
            output,
            Some(subtitle),
            device,
            hw_decode,
            vaapi_format,
            software_format,
            profile,
            codec,
            target_bitrate,
        )
        .await?;
        metrics["subtitle_overlay_mode"] = json!("legacy-full-frame-fallback");
        return Ok(metrics);
    }
    run_vaapi_legacy(
        config,
        source,
        output,
        subtitle,
        device,
        hw_decode,
        vaapi_format,
        software_format,
        profile,
        codec,
        target_bitrate,
    )
    .await?;
    metrics["subtitle_overlay_mode"] = json!(if subtitle.is_some() {
        "legacy-full-frame"
    } else {
        "none"
    });
    Ok(metrics)
}
fn nvenc_encoder_args(profile:&RenderProfile,codec:&str,target:Option<u64>)->Vec<String>{
    let encoder=if codec=="hevc"{"hevc_nvenc"}else{"h264_nvenc"};
    let preset=profile.video_preset.as_deref().filter(|v|matches!(*v,"p1"|"p2"|"p3"|"p4"|"p5"|"p6"|"p7")).unwrap_or("p5");
    let quality=profile.video_crf.unwrap_or(23).min(51);
    let mut args=vec!["-c:v".into(),encoder.into(),"-gpu".into(),"0".into(),"-preset".into(),preset.into()];
    let bitrate=profile.bitrate_kbps.filter(|b|(100..=120000).contains(b)).map(|b|u64::from(b)*1000);
    match (profile.rate_control.as_deref(),bitrate) {
        (Some("auto"),_) if target.is_some() => {
            let rate=target.unwrap();
            args.extend(["-rc".into(),"vbr".into(),"-b:v".into(),rate.to_string(),"-maxrate".into(),rate.saturating_mul(2).to_string(),"-bufsize".into(),rate.saturating_mul(4).to_string()]);
        }
        (Some("cbr"),Some(rate)) => args.extend(["-rc".into(),"cbr".into(),"-b:v".into(),rate.to_string(),"-maxrate".into(),rate.to_string(),"-bufsize".into(),rate.saturating_mul(2).to_string()]),
        (Some("vbr"),Some(rate)) => args.extend(["-rc".into(),"vbr".into(),"-b:v".into(),rate.to_string(),"-maxrate".into(),rate.saturating_mul(2).to_string(),"-bufsize".into(),rate.saturating_mul(4).to_string()]),
        _ => args.extend(["-rc".into(),"constqp".into(),"-qp".into(),quality.to_string()]),
    }
    args
}
async fn run_nvenc_overlay(config:&Config,source:&Path,output:&Path,profile:&RenderProfile,codec:&str,cache:&EventCache,overlay_y:u32,hw_decode:bool,target:Option<u64>)->AppResult<()>{
    let mut args=vec!["-hide_banner".into(),"-nostdin".into(),"-y".into(),"-v".into(),"warning".into(),"-init_hw_device".into(),"cuda=nv:0".into(),"-filter_hw_device".into(),"nv".into()];
    if hw_decode{
        args.extend(["-hwaccel".into(),"cuda".into(),"-hwaccel_device".into(),"nv".into(),"-hwaccel_output_format".into(),"cuda".into()]);
    }
    args.extend(["-i".into(),source.to_string_lossy().into_owned(),"-f".into(),"concat".into(),"-safe".into(),"0".into(),"-i".into(),cache.timeline.to_string_lossy().into_owned()]);
    let main=if hw_decode{"scale_cuda=format=yuv420p"}else{"format=yuv420p,hwupload"};
    let graph=format!("[0:v]{main}[main];[1:v]format=yuva420p,hwupload[sub];[main][sub]overlay_cuda=x=0:y={overlay_y}:shortest=0:repeatlast=1:eof_action=repeat[out]");
    args.extend(["-filter_complex".into(),graph,"-map".into(),"[out]".into()]);
    args.extend(nvenc_encoder_args(profile,codec,target));
    if codec=="hevc" {args.extend(["-profile:v".into(),"main".into(),"-bf".into(),"0".into()]);}
    args.extend(["-fps_mode".into(),"passthrough".into(),"-map".into(),"0:a?".into(),"-c:a".into(),"copy".into(),"-movflags".into(),"+faststart".into(),output.to_string_lossy().into_owned()]);
    run_ffmpeg(config,&args,"NVENC subtitle overlay").await
}
async fn render_nvenc_gpu(config:&Config,source:&Path,output:&Path,subtitle:Option<&Path>,profile:&RenderProfile,probe:&Value,bit_depth:Option<u8>,target:Option<u64>)->AppResult<Value>{
    let info=render_info(probe)?;
    let codec=devices::normalized_codec(&profile.video_codec).filter(|c|*c!="av1")
        .ok_or_else(||AppError::Invalid("NVENC device does not support requested codec".into()))?;
    let preserve_10bit=codec=="hevc" && bit_depth.map_or(info.bit_depth>8, |depth| depth==10);
    let mut metrics=json!({"encoder":format!("{codec}_nvenc"),"decode_mode":"software","audio_mode":"copy","source_frame_rate":info.frame_rate,"source_bit_depth":info.bit_depth,"output_bit_depth":if preserve_10bit{10}else{8},"video_width":info.width,"video_height":info.height});
    let explicit_bitrate=profile.bitrate_kbps.filter(|b|(100..=120000).contains(b) && matches!(profile.rate_control.as_deref(),Some("vbr"|"cbr"))).map(|v|u64::from(v)*1000);
    let effective_bitrate=explicit_bitrate.or(target);
    metrics["video_rate_control"]=json!(if explicit_bitrate.is_some() && profile.rate_control.as_deref()==Some("cbr"){"CBR"}else if effective_bitrate.is_some(){"VBR"}else{"CQP"});
    metrics["target_video_bitrate"]=json!(effective_bitrate);
    metrics["video_quantizer"]=json!(if effective_bitrate.is_some(){None}else{Some(profile.video_crf.unwrap_or(23).min(51))});
    if let Some(path)=subtitle.filter(|_|!preserve_10bit){
        let ass=fs::read_to_string(path).await?;
        if render_opt::ass_is_static(&ass) && ffmpeg_filter_available(config,"overlay_cuda").await{
            let work=Builder::new().prefix("videoroll-nvenc-").tempdir_in(output.parent().unwrap_or_else(||Path::new(".")))?;
            let (overlay_ass,overlay_height)=if let Some((text,height))=render_opt::prepare_overlay_band(&ass,info.width,info.height){
                let path=work.path().join("subtitle-band.ass");
                fs::write(&path,text).await?;
                (path,height)
            }else{(path.to_path_buf(),info.height)};
            match build_event_cache(config,&overlay_ass,&ass,info.width,overlay_height,&info.frame_rate,info.duration_seconds,work.path()).await{
                Ok(Some(cache))=>{
                    let y=info.height.saturating_sub(overlay_height);
                    for hw_decode in [true,false]{
                        match run_nvenc_overlay(config,source,output,profile,codec,&cache,y,hw_decode,target).await{
                            Ok(())=>{
                                metrics["decode_mode"]=json!(if hw_decode{"cuda"}else{"software-upload"});
                                metrics["subtitle_overlay_mode"]=json!("event-vfr-cuda");
                                metrics["subtitle_event_cache_states"]=json!(cache.frame_count);
                                metrics["subtitle_event_cache_unique_textures"]=json!(cache.unique_textures);
                                metrics["subtitle_event_cache_bytes"]=json!(cache.cache_bytes);
                                metrics["subtitle_event_cache_build_seconds"]=json!(cache.build_seconds);
                                return Ok(metrics);
                            }
                            Err(e)=>{metrics["cuda_overlay_fallback"]=json!(e.to_string());let _=fs::remove_file(output).await;}
                        }
                    }
                }
                Ok(None)=>{}
                Err(e)=>{metrics["event_cache_build_fallback"]=json!(e.to_string());}
            }
        }
    }
    // Animated/complex ASS or unsupported CUDA pixel formats: exact
    // source-frame libass composition with hardware encoding.
    let mut args=vec!["-hide_banner".into(),"-nostdin".into(),"-y".into(),"-v".into(),"warning".into(),"-i".into(),source.to_string_lossy().into_owned()];
    if let Some(path)=subtitle{args.extend(["-vf".into(),ffmpeg_subtitle_filter(path)?]);}
    args.extend(["-map".into(),"0:v:0".into(),"-pix_fmt".into(),if preserve_10bit{"p010le".into()}else{"yuv420p".into()}]);
    args.extend(nvenc_encoder_args(profile,codec,target));
    if codec=="hevc" {
        args.extend(["-profile:v".into(),if preserve_10bit{"main10".into()}else{"main".into()},"-bf".into(),"0".into()]);
    }
    args.extend(["-fps_mode".into(),"passthrough".into(),"-map".into(),"0:a?".into(),"-c:a".into(),"copy".into(),"-movflags".into(),"+faststart".into(),output.to_string_lossy().into_owned()]);
    run_ffmpeg(config,&args,"NVENC legacy subtitle render").await?;
    metrics["subtitle_overlay_mode"]=json!(if subtitle.is_some(){"cpu-libass-nvenc"}else{"none"});
    Ok(metrics)
}

fn render_gpu_auto_enabled() -> bool {
    let value = std::env::var("VIDEOROLL_V2_RENDER_GPU_AUTO")
        .ok()
        .map(|value| value.to_ascii_lowercase());
    matches!(value.as_deref(), Some("true" | "1" | "yes" | "on"))
}
fn render_gpu_requested(
    profile_explicit: bool,
    device_available: bool,
    auto_enabled: bool,
) -> bool {
    profile_explicit || (device_available && auto_enabled)
}
// Estimate from the actual source, not the video's duration alone.
pub(crate) fn estimated_render_seconds(probe:&Value,profile:&RenderProfile)->f64{
    let duration=probe["format"]["duration"].as_str().and_then(|s|s.parse::<f64>().ok()).filter(|n|n.is_finite()&&*n>0.).unwrap_or(1800.);
    let stream=probe["streams"].as_array().and_then(|v|v.iter().find(|s|s["codec_type"]=="video"));
    let pixels=stream.map(|s|s["width"].as_f64().unwrap_or(1920.)*s["height"].as_f64().unwrap_or(1080.)).unwrap_or(1920.*1080.);
    let fps=stream.and_then(|s|s["avg_frame_rate"].as_str()).and_then(|s|{let (a,b)=s.split_once('/')?;Some(a.parse::<f64>().ok()?/b.parse::<f64>().ok()?)}).filter(|n|n.is_finite()&&*n>0.).unwrap_or(30.);
    let codec=if profile.video_codec.to_ascii_lowercase().contains("av1"){1.0}else{0.8};
    (duration/2.5*(pixels/(1920.*1080.)).clamp(0.25,16.)*(fps/30.).clamp(0.5,4.)*codec).clamp(1.,86400.)
}
pub async fn transcode(
    config: &Config,
    source: &Path,
    output: &Path,
    subtitles: Option<&Path>,
    profile: &RenderProfile,
) -> AppResult<Value> {
    let transcode_started=Instant::now();
    let device = std::env::var("INTEL_GPU_RENDER_DEVICE")
        .ok()
        .filter(|s| s.starts_with("/dev/dri/renderD") && Path::new(s).exists());
    let gpu_requested = render_gpu_requested(
        profile.use_intel_gpu,
        device.is_some(),
        render_gpu_auto_enabled(),
    );
    let mut gpu_fallback_reason = None;
    let mut admission_wait_seconds=0.0;
    if gpu_requested {
        if let Some(device) = device.as_deref() {
            // P1, P2 and local re-render all enter the same physical-device lane.
            let probe_started=Instant::now();
            let probe=probe_video(&config.ffprobe_binary,source).await?;
            let probe_seconds=probe_started.elapsed().as_secs_f64();
            let estimate=estimated_render_seconds(&probe,profile);
            let wait_started=Instant::now();
            if let Ok(t)=RENDER_TELEMETRY.try_with(|t|RenderTelemetryOwned{db:t.db.clone(),job_id:t.job_id,lease_token:t.lease_token,duration:t.duration}){
                write_render_progress(&t,0,0.0,0.0,0.0,"waiting_hardware_render").await;
            }
            let _lane=super::hardware_admission::acquire_render(&config.storage_root,device,estimate).await?;
            admission_wait_seconds=wait_started.elapsed().as_secs_f64();
            let target=adaptive_av1_bitrate(profile,&probe);
            let mut result=render_intel_gpu(config, source, output, subtitles, profile, device,&probe,target).await;
            if target.is_some() && result.is_err() {
                // Some VAAPI drivers do not support VBR. Preserve the GPU
                // composition path with original CQP before CPU fallback.
                tracing::warn!("adaptive AV1 VBR failed; retrying original CQP on GPU");
                let _=fs::remove_file(output).await;
                result=render_intel_gpu(config,source,output,subtitles,profile,device,&probe,None).await;
                if let Ok(metrics)=&mut result{metrics["rate_control_fallback"]=json!("VBR failed; original CQP");}
            }
            match result {
                Ok(mut metrics) => {
                    metrics["gpu_requested"] = json!(gpu_requested);
                    metrics["gpu_device"] = json!(device);
                    metrics["gpu_auto_enabled"] = json!(render_gpu_auto_enabled());
                    metrics["input_probe_seconds"]=json!(probe_seconds);
                    metrics["hardware_admission_wait_seconds"]=json!(admission_wait_seconds);
                    metrics["estimated_render_seconds"]=json!(estimate);
                    metrics["hardware_queue_policy"]=json!("bounded_cost_with_aging");
                    let wall=transcode_started.elapsed().as_secs_f64();
                    metrics["transcode_seconds"]=json!((wall-admission_wait_seconds).max(0.0));
                    metrics["transcode_wall_seconds"]=json!(wall);
                    return Ok(metrics);
                }
                Err(error) => {
                    gpu_fallback_reason = Some(error.to_string());
                    tracing::warn!(error=%error,"optimized VAAPI render failed; falling back to software encoding");
                    let _ = fs::remove_file(output).await;
                }
            }
        } else {
            gpu_fallback_reason = Some(
                "INTEL_GPU_RENDER_DEVICE is unset or is not an existing /dev/dri/renderD* node"
                    .into(),
            );
        }
    }
    let mut cpu_profile = profile.clone();
    cpu_profile.use_intel_gpu = false;
    let args = encode_args(source, output, subtitles, &cpu_profile, None)?;
    run_ffmpeg(config, &args, "software render").await?;
    let mut metrics = json!({
        "encoder":match cpu_profile.video_codec.as_str(){"av1"=>"libsvtav1","hevc"|"h265"=>"libx265",_=>"libx264"},
        "pipeline":"cpu-ass-software-encoder-fallback",
        "decode_mode":"software",
        "subtitle_overlay_mode":if subtitles.is_some(){"cpu-libass"}else{"none"},
        "gpu_requested":gpu_requested,
        "audio_mode":"copy",
         "transcode_seconds":(transcode_started.elapsed().as_secs_f64()-admission_wait_seconds).max(0.0),
        "transcode_wall_seconds":transcode_started.elapsed().as_secs_f64(),
        "hardware_admission_wait_seconds":admission_wait_seconds
    });
    if let Some(reason) = gpu_fallback_reason {
        metrics["gpu_fallback_reason"] = json!(reason);
    }
    Ok(metrics)
}
#[derive(Clone)]
enum LocalBackend {Intel(String),Nvidia(String)}
#[derive(Clone)]
struct LocalCandidate {
    backend:LocalBackend,
    assignment:RenderAssignment,
    profile:RenderProfile,
    slots:usize,
}
fn intel_id(device:&str)->Option<String>{
    let name=Path::new(device).file_name()?.to_str()?;
    let sys=Path::new("/sys/class/drm").join(name).join("device");
    if std::fs::read_to_string(sys.join("vendor")).ok()?.trim()!="0x8086"{return None;}
    let pci=std::fs::canonicalize(sys).ok()?.file_name()?.to_str()?.to_owned();
    Some(format!("vaapi:{pci}"))
}
fn device_profile(base:&RenderProfile,p:&devices::DeviceProfile,codec:&str)->RenderProfile{
    let mut out=base.clone();
    out.video_codec=codec.into();
    if p.quality.is_some(){out.video_crf=p.quality;}
    if p.preset.is_some(){out.video_preset=p.preset.clone();}
    out.rate_control=Some(p.rate_control.clone());
    out.bitrate_kbps=p.bitrate_kbps;
    out
}
async fn acquire_candidate(config:&Config,c:&LocalCandidate,estimate:f64,min_free:u64)->AppResult<(std::fs::File,Option<std::fs::File>)>{
    match &c.backend{
        LocalBackend::Intel(device)=>Ok((super::hardware_admission::acquire_render_capacity(&config.storage_root,device,estimate,c.slots).await?,None)),
        LocalBackend::Nvidia(uuid)=>{
            let lease=super::hardware_admission::acquire_nvenc_render(&config.storage_root,uuid,estimate,c.slots).await?;
            let gate=devices::try_ai_gate().ok_or_else(||AppError::Unavailable("CUDA inference owns the GPU gate".into()))?;
            let live=devices::probe_nvidia(Some(uuid)).await.ok_or_else(||AppError::Unavailable("NVIDIA health probe failed".into()))?;
            if live.free_mib<min_free{return Err(AppError::Unavailable("NVIDIA reserved AI memory headroom is insufficient".into()));}
            Ok((lease,Some(gate)))
        }
    }
}
async fn transcode_with_policy(config:&Config,source:&Path,output:&Path,subtitles:Option<&Path>,profile:&RenderProfile,policy:&devices::LocalDeviceProfiles,pinned_codec:bool)->AppResult<Value>{
    let started=Instant::now();
    let probe=probe_video(&config.ffprobe_binary,source).await?;
    let override_allowed=policy.allow_device_codec && !pinned_codec;
    let mut candidates=Vec::new();
    if policy.intel.enabled{
        if let Some(device)=std::env::var("INTEL_GPU_RENDER_DEVICE").ok().filter(|v|v.starts_with("/dev/dri/renderD") && Path::new(v).exists()){
            if let Some(id)=intel_id(&device).filter(|v|!devices::cooling_down(v)){
                if let Some(codec)=devices::choose_codec(&profile.video_codec,&policy.intel,override_allowed,false){
                    candidates.push(LocalCandidate{backend:LocalBackend::Intel(device),assignment:RenderAssignment{id,backend:"vaapi",codec:codec.into(),encoder:format!("{codec}_vaapi"),nvidia_uuid:None},profile:device_profile(profile,&policy.intel,codec),slots:policy.intel.slots});
                }
            }
        }
    }
    if policy.nvidia.enabled{
        if let Some(codec)=devices::choose_codec(&profile.video_codec,&policy.nvidia,override_allowed,true){
            if let Some(gpu)=devices::probe_nvidia(policy.nvidia_uuid.as_deref()).await.filter(|v|v.free_mib>=policy.nvidia_min_free_mib){
                let id=format!("nvidia:{}",gpu.uuid);
                if !devices::cooling_down(&id){
                    candidates.push(LocalCandidate{backend:LocalBackend::Nvidia(gpu.uuid.clone()),assignment:RenderAssignment{id,backend:"nvidia",codec:codec.into(),encoder:format!("{codec}_nvenc"),nvidia_uuid:Some(gpu.uuid)},profile:device_profile(profile,&policy.nvidia,codec),slots:policy.nvidia.slots});
                }
            }
        }
    }
    let mut errors=Vec::new();
    let mut wait_seconds=0.0;
    while !candidates.is_empty(){
        assignment_progress("waiting_hardware_render").await;
        let wait=Instant::now();
        // Cancel-safe tickets: the losing device queue releases its ticket
        // before the selected hardware lease starts a render.
        let (index,lease)=if candidates.len()==2{
            let a=acquire_candidate(config,&candidates[0],estimated_render_seconds(&probe,&candidates[0].profile),policy.nvidia_min_free_mib);
            let b=acquire_candidate(config,&candidates[1],estimated_render_seconds(&probe,&candidates[1].profile),policy.nvidia_min_free_mib);
            tokio::select!{biased; v=a=>(0,v),v=b=>(1,v)}
        }else{(0,acquire_candidate(config,&candidates[0],estimated_render_seconds(&probe,&candidates[0].profile),policy.nvidia_min_free_mib).await)};
        wait_seconds+=wait.elapsed().as_secs_f64();
        let c=candidates.remove(index);
        let (_device_lease,_ai_gate)=match lease{Ok(v)=>v,Err(e)=>{errors.push(format!("{}: {e}",c.assignment.id));continue;}};
        let id=c.assignment.id.clone();
        let codec=c.assignment.codec.clone();
        let backend=c.assignment.backend;
        let result=RENDER_ASSIGNMENT.scope(c.assignment.clone(),async{
            assignment_progress("preparing_subtitle_events").await;
            match &c.backend{
                LocalBackend::Intel(device)=>{
                    let target=adaptive_av1_bitrate(&c.profile,&probe);
                    let mut result=render_intel_gpu(config,source,output,subtitles,&c.profile,device,&probe,target).await;
                    if target.is_some()&&result.is_err(){
                        let _=fs::remove_file(output).await;
                        result=render_intel_gpu(config,source,output,subtitles,&c.profile,device,&probe,None).await;
                        if let Ok(metrics)=&mut result{metrics["rate_control_fallback"]=json!("automatic VBR failed; original CQP");}
                    }
                    result
                }
                LocalBackend::Nvidia(_)=>{
                    let target=adaptive_nvenc_bitrate(&c.profile,&probe);
                    let mut result=render_nvenc_gpu(config,source,output,subtitles,&c.profile,&probe,policy.nvidia.bit_depth,target).await;
                    if target.is_some()&&result.is_err(){
                        let _=fs::remove_file(output).await;
                        result=render_nvenc_gpu(config,source,output,subtitles,&c.profile,&probe,policy.nvidia.bit_depth,None).await;
                        if let Ok(metrics)=&mut result{metrics["rate_control_fallback"]=json!("automatic VBR failed; original CQP");}
                    }
                    result
                }
            }
        }).await;
        match result{
            Ok(mut metrics)=>{
                metrics["device_id"]=json!(id);
                metrics["backend"]=json!(backend);
                metrics["output_codec"]=json!(codec);
                metrics["requested_codec"]=json!(profile.video_codec);
                metrics["hardware_admission_wait_seconds"]=json!(wait_seconds);
                metrics["transcode_wall_seconds"]=json!(started.elapsed().as_secs_f64());
                metrics["transcode_seconds"]=json!((started.elapsed().as_secs_f64()-wait_seconds).max(0.0));
                metrics["estimated_render_seconds"]=json!(estimated_render_seconds(&probe,&c.profile));
                metrics["hardware_queue_policy"]=json!("compatible-device-cost-aging");
                if !errors.is_empty(){metrics["device_fallbacks"]=json!(errors);}
                return Ok(metrics);
            }
            Err(e)=>{
                devices::failed(&id);
                errors.push(format!("{id}: {e}"));
                let _=fs::remove_file(output).await;
            }
        }
    }
    if !policy.software_fallback{
        return Err(AppError::Unavailable(format!("no compatible healthy render device: {}",errors.join("; "))));
    }
    let mut cpu=profile.clone();cpu.use_intel_gpu=false;
    let args=encode_args(source,output,subtitles,&cpu,None)?;
    let codec=devices::normalized_codec(&cpu.video_codec).unwrap_or("h264");
    let encoder=match codec{"av1"=>"libsvtav1","hevc"=>"libx265",_=>"libx264"};
    let assignment=RenderAssignment{id:"software".into(),backend:"software",codec:codec.into(),encoder:encoder.into(),nvidia_uuid:None};
    RENDER_ASSIGNMENT.scope(assignment,async{assignment_progress("preparing_software_render").await;run_ffmpeg(config,&args,"software render").await}).await?;
    Ok(json!({"encoder":encoder,"device_id":"software","backend":"software","requested_codec":profile.video_codec,"output_codec":codec,"subtitle_overlay_mode":if subtitles.is_some(){"cpu-libass"}else{"none"},"device_fallbacks":errors,"hardware_admission_wait_seconds":wait_seconds,"transcode_wall_seconds":started.elapsed().as_secs_f64(),"transcode_seconds":(started.elapsed().as_secs_f64()-wait_seconds).max(0.0)}))
}
pub(crate) async fn ensure_task_asset(
    db: &Database,
    registry: &AssetRegistry,
    task_id: Uuid,
    job: &WorkItem,
    kind: &str,
    key: &str,
) -> AppResult<Value> {
    commit_task_asset(db, registry, task_id, job, kind, key, None).await
}
/// Install a fully written attempt-private file under the same lease and
/// object locks as its ledger entry. A stale attempt never renames over the
/// canonical output. A failed DB commit leaves only recoverable local bytes.
pub(crate) async fn install_task_asset(
    db: &Database,
    registry: &AssetRegistry,
    job: &WorkItem,
    kind: &str,
    key: &str,
    prepared: &Path,
) -> AppResult<Value> {
    commit_task_asset(db, registry, job.task_id, job, kind, key, Some(prepared)).await
}
pub(crate) async fn write_task_asset(
    db: &Database,
    registry: &AssetRegistry,
    job: &WorkItem,
    kind: &str,
    key: &str,
    body: &[u8],
) -> AppResult<Value> {
    use tokio::io::AsyncWriteExt;
    let dest = registry.resolve_existing(key).await?;
    let parent = dest
        .parent()
        .ok_or_else(|| AppError::Invalid("asset parent missing".into()))?;
    fs::create_dir_all(parent).await?;
    let temp = Builder::new()
        .prefix(".asset-attempt-")
        .suffix(".vr2-upload.partial")
        .tempfile_in(parent)?;
    let mut file = fs::OpenOptions::new()
        .write(true)
        .truncate(true)
        .open(temp.path())
        .await?;
    file.write_all(body).await?;
    file.sync_all().await?;
    drop(file);
    install_task_asset(db, registry, job, kind, key, temp.path()).await
}
async fn commit_task_asset(
    db: &Database,
    registry: &AssetRegistry,
    task_id: Uuid,
    job: &WorkItem,
    kind: &str,
    key: &str,
    prepared: Option<&Path>,
) -> AppResult<Value> {
    let key = AssetRegistry::checked_key(key)?;
    let dest = registry.resolve_existing(key).await?;
    let (sha, size) = if let Some(prepared) = prepared {
        if prepared.parent() != dest.parent() || prepared == dest {
            return Err(AppError::Invalid(
                "asset attempt path must be private and colocated".into(),
            ));
        }
        let name = prepared
            .file_name()
            .and_then(|s| s.to_str())
            .ok_or_else(|| AppError::Invalid("asset attempt filename invalid".into()))?;
        let temp_key = Path::new(key).with_file_name(name);
        let temp_key = temp_key
            .to_str()
            .ok_or_else(|| AppError::Invalid("asset attempt key invalid".into()))?;
        if registry.resolve_existing(temp_key).await? != prepared {
            return Err(AppError::Invalid("asset attempt identity mismatch".into()));
        }
        registry.sha256(temp_key).await?
    } else {
        registry.sha256(key).await?
    };
    let mut tx = db.pool.begin().await?;
    // Only the current stage can publish an asset. Match the scheduler's
    // Task -> Workflow -> Job -> storage object lock order.
    if task_id != job.task_id {
        return Err(AppError::Conflict("asset task identity mismatch".into()));
    }
    let active:Option<Uuid>=sqlx::query_scalar("SELECT id FROM tasks WHERE id=$1 AND runtime_owner='rust' AND status<>'canceled'::task_status FOR UPDATE").bind(task_id).fetch_optional(&mut *tx).await?;
    if active.is_none() {
        return Err(AppError::Conflict("asset task stopped".into()));
    }
    let active:Option<Uuid>=sqlx::query_scalar("SELECT id FROM vr2_workflows WHERE id=$1 AND task_id=$2 AND generation=$3 AND (current_stage=$4 OR ($4='dubbing' AND (configuration->'parallel_echo'='true'::jsonb OR configuration->'parallel_youdub'='true'::jsonb))) AND state='running' FOR UPDATE").bind(job.workflow_id).bind(task_id).bind(job.generation).bind(job.stage.as_str()).fetch_optional(&mut *tx).await?;
    if active.is_none() {
        return Err(AppError::Conflict(
            "asset workflow stopped or superseded".into(),
        ));
    }
    let active:Option<Uuid>=sqlx::query_scalar("SELECT id FROM vr2_jobs WHERE id=$1 AND task_id=$2 AND workflow_id=$3 AND generation=$4 AND stage=$5 AND state='running' AND lease_token=$6 AND lease_until>clock_timestamp() FOR UPDATE").bind(job.id).bind(task_id).bind(job.workflow_id).bind(job.generation).bind(job.stage.as_str()).bind(job.lease_token).fetch_optional(&mut *tx).await?;
    if active.is_none() {
        return Err(AppError::Conflict("asset stage lease expired".into()));
    }
    let registered=sqlx::query(
        "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES($1,$2,$3,'live',now()+interval '2 days') ON CONFLICT(storage_key) DO UPDATE SET retain_until=GREATEST(storage_objects.retain_until,now()+interval '2 days') WHERE storage_objects.state='live' AND storage_objects.checksum_sha256=EXCLUDED.checksum_sha256 AND storage_objects.size_bytes=EXCLUDED.size_bytes"
    ).bind(key).bind(&sha).bind(size).execute(&mut *tx).await?;
    if registered.rows_affected() != 1 {
        return Err(AppError::Conflict(
            "asset storage identity mismatch or GC fenced".into(),
        ));
    }
    let mismatch:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM assets WHERE storage_key=$1 AND ((sha256 IS NOT NULL AND sha256<>$2) OR (size_bytes IS NOT NULL AND size_bytes<>$3)))").bind(key).bind(&sha).bind(size).fetch_one(&mut *tx).await?;
    if mismatch {
        return Err(AppError::Conflict(
            "original asset checksum or size mismatch".into(),
        ));
    }
    let active:bool=sqlx::query_scalar("SELECT COALESCE(lease_until>clock_timestamp(),false) FROM vr2_jobs WHERE id=$1 AND lease_token=$2 AND state='running'").bind(job.id).bind(job.lease_token).fetch_one(&mut *tx).await?;
    if !active {
        return Err(AppError::Conflict(
            "asset lease expired before commit".into(),
        ));
    }
    if let Some(prepared) = prepared {
        // Do not dispatch an asynchronous rename that could outlive the
        // transaction on cancellation. The only potentially long IO (copy,
        // encode, hash, fsync of the file) already happened outside the lock.
        std::fs::rename(prepared, &dest)?;
        if let Some(parent) = dest.parent() {
            std::fs::File::open(parent)?.sync_all()?;
        }
    }
    sqlx::query(
        "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES($1,'workflow',$2,$3) ON CONFLICT DO NOTHING"
    ).bind(key).bind(job.workflow_id).bind(kind).execute(&mut *tx).await?;
    let existing:Option<Uuid>=sqlx::query_scalar(
        "SELECT id FROM assets WHERE task_id=$1 AND storage_key=$2 AND kind::text=$3 ORDER BY created_at DESC LIMIT 1"
    ).bind(task_id).bind(key).bind(kind).fetch_optional(&mut *tx).await?;
    if existing.is_none() {
        sqlx::query(
            "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES($1,$2,$3::asset_kind,$4,$5,$6)"
        ).bind(Uuid::new_v4()).bind(task_id).bind(kind).bind(key).bind(&sha).bind(size)
            .execute(&mut *tx).await?;
    }
    if matches!(kind, "subtitle_srt" | "subtitle_ass") {
        let format = if kind == "subtitle_srt" { "srt" } else { "ass" };
        sqlx::query(
            "INSERT INTO subtitles(id,task_id,version,format,language,storage_key) SELECT $1,$2,$3,$4::subtitle_format,'zh',$5 WHERE NOT EXISTS(SELECT 1 FROM subtitles WHERE task_id=$2 AND version=$3 AND format::text=$4 AND storage_key=$5)"
        ).bind(Uuid::new_v4()).bind(task_id).bind(job.generation).bind(format).bind(key)
            .execute(&mut *tx).await?;
        sqlx::query("UPDATE tasks SET status='subtitle_ready'::task_status,updated_at=now() WHERE id=$1 AND status IN ('created'::task_status,'ingested'::task_status,'downloaded'::task_status,'audio_extracted'::task_status,'asr_done'::task_status,'translated'::task_status)")
            .bind(task_id).execute(&mut *tx).await?;
    }
    if kind == "video_final" {
        sqlx::query(
            "UPDATE tasks SET status='rendered'::task_status,updated_at=now() WHERE id=$1 AND status IN ('created'::task_status,'ingested'::task_status,'downloaded'::task_status,'audio_extracted'::task_status,'asr_done'::task_status,'translated'::task_status,'subtitle_ready'::task_status)"
        ).bind(task_id).execute(&mut *tx).await?;
    }
    tx.commit().await?;
    Ok(json!({"storage_key":key,"sha256":sha,"size_bytes":size}))
}
/// Video rendering is native Rust orchestration; FFmpeg remains an external codec.
pub(crate) fn is_soft_sub_media(probe:&Value)->bool{
    probe["format"]["format_name"].as_str().is_some_and(|s|s.split(',').any(|f|f=="matroska"))
        && probe["streams"].as_array().is_some_and(|s|s.iter().any(|v|v["codec_type"]=="subtitle" && v["codec_name"]=="subrip"))
}
pub(crate) async fn mux_soft_sub(config:&Config,input:&Path,srt:&Path,output:&Path)->AppResult<Value>{
    let args=vec!["-hide_banner".into(),"-nostdin".into(),"-y".into(),"-v".into(),"error".into(),
        "-i".into(),input.to_string_lossy().into_owned(),"-i".into(),srt.to_string_lossy().into_owned(),
        "-map".into(),"0:v:0".into(),"-map".into(),"0:a?".into(),"-map".into(),"1:0".into(),
        "-c:v".into(),"copy".into(),"-c:a".into(),"copy".into(),"-c:s".into(),"srt".into(),
        "-metadata:s:s:0".into(),"language=chi".into(),"-f".into(),"matroska".into(),output.to_string_lossy().into_owned()];
    run_ffmpeg(config,&args,"soft subtitle mux").await?;
    let probe=probe_video(&config.ffprobe_binary,output).await?;
    if !is_soft_sub_media(&probe){return Err(AppError::Conflict("soft subtitle output lacks MKV/SRT track".into()))}
    Ok(json!({"encoder":"copy","pipeline":"soft_sub_mkv","subtitle_overlay_mode":"soft_sub"}))
}
/// Replace only the audio stream. Keeping the original video packet stream
/// also preserves its codec, frame rate, dimensions and adaptive bitrate input.
pub(crate) async fn mux_dubbing_audio(config:&Config,video:&Path,audio:&Path,output:&Path)->AppResult<()>{
    let args=vec!["-hide_banner".into(),"-nostdin".into(),"-y".into(),"-v".into(),"error".into(),
        "-i".into(),video.to_string_lossy().into_owned(),"-i".into(),audio.to_string_lossy().into_owned(),
        "-map".into(),"0:v:0".into(),"-map".into(),"1:a:0".into(),
        "-c:v".into(),"copy".into(),"-c:a".into(),"copy".into(),"-movflags".into(),"+faststart".into(),
        "-f".into(),"mp4".into(),output.to_string_lossy().into_owned()];
    run_ffmpeg(config,&args,"dubbing audio stream replacement").await
}
// Current native subtitle receipts, including no-speech and SRT-only,
// outrank task-wide asset history. Historical/reused inputs without a
// current native receipt retain their established fallback.
pub(crate) async fn current_render_subtitles(db:&Database,registry:&AssetRegistry,task:Uuid,flow:Uuid)->AppResult<Option<(Option<String>,Option<String>)>>{
    let row:Option<(Uuid,Value)>=sqlx::query_as("SELECT id,result FROM vr2_jobs WHERE task_id=$1 AND workflow_id=$2 AND stage='subtitle' AND state='succeeded'")
        .bind(task).bind(flow).fetch_optional(&db.pool).await?;
    let Some((id,result))=row else{return Ok(None)};
    if result["no_speech"]==true{return Ok(Some((None,None)))}
    let srt=format!("v2/sub/{task}/{id}/subtitle.srt");
    if result["srt_key"].as_str()!=Some(srt.as_str()){return Ok(None)}
    crate::subtitle_resume_v1::asset_digest(db,registry,task,"subtitle_srt",&srt).await?;
    let ass=if result["ass_key"].is_null(){None}else{
        let ass=format!("v2/sub/{task}/{id}/subtitle.ass");
        if result["ass_key"].as_str()!=Some(ass.as_str()){return Err(AppError::Conflict("subtitle receipt ASS identity changed".into()))}
        crate::subtitle_resume_v1::asset_digest(db,registry,task,"subtitle_ass",&ass).await?;
        Some(ass)
    };
    Ok(Some((ass,Some(srt))))
}
// Generate an execution-scoped ASS from the immutable display snapshot.
// This runs while the render job owns its lease, before remote dispatch.
pub(crate) async fn prepare_render_ass(config:&Config,db:&Database,registry:&AssetRegistry,job:&WorkItem,render_profile:&RenderProfile)->AppResult<Option<String>>{
    if !render_profile.burn_in{return Ok(None)}
    if let Some(key)=prepared_render_ass(db,registry,job.task_id,job.id).await?{
        ensure_task_asset(db,registry,job.task_id,job,"subtitle_ass",&key).await?;
        return Ok(Some(key))
    }
    let receipt:Option<(Uuid,Value)>=sqlx::query_as("SELECT id,result FROM vr2_jobs WHERE workflow_id=$1 AND task_id=$2 AND generation=$3 AND stage='subtitle' AND state='succeeded'")
        .bind(job.workflow_id).bind(job.task_id).bind(job.generation).fetch_optional(&db.pool).await?;
    if receipt.as_ref().is_some_and(|(_,result)|result["no_speech"]==true){return Ok(None)}
    let mut native_display=None;
    if let Some((subtitle_id,result))=receipt {
        let key=format!("v2/sub/{}/{subtitle_id}/segments.json",job.task_id);
        if result["segments_key"].as_str()==Some(key.as_str()) {
            crate::subtitle_resume_v1::asset_digest(db,registry,job.task_id,"segments_json",&key).await?;
            current_render_subtitles(db,registry,job.task_id,job.workflow_id).await?.ok_or_else(||AppError::Conflict("render subtitle receipt incomplete".into()))?;
            let path=registry.resolve_existing(&key).await?;
            if fs::metadata(&path).await?.len()>32*1024*1024{return Err(AppError::Invalid("subtitle snapshot too large".into()))}
            let snapshot:Value=serde_json::from_slice(&fs::read(path).await?).map_err(|_|AppError::Conflict("render snapshot invalid".into()))?;
            if let Some(display)=snapshot.get("render_display") {
                let cues:Vec<crate::subtitles::SubtitleCue>=serde_json::from_value(display.clone()).map_err(|_|AppError::Conflict("render display snapshot invalid".into()))?;
                native_display=Some((cues,snapshot["render_bilingual"]==true));
            }
        }
    }
    let explicit=crate::social_publish::explicit_render_inputs(db,registry,job.task_id,job.workflow_id).await?;
    let pinned=crate::subtitle_resume_v1::render_inputs(db,registry,job.task_id,job.workflow_id).await?;
    let (raw,existing_ass,srt)=if let Some(inputs)=explicit {inputs}
        else if let Some((raw,ass,srt))=pinned {(raw,ass,Some(srt))}
        else {
            let (ass,srt)=if let Some(pair)=current_render_subtitles(db,registry,job.task_id,job.workflow_id).await? {pair}
                else {(latest_asset_key(db,job.task_id,"subtitle_ass").await?,latest_asset_key(db,job.task_id,"subtitle_srt").await?)};
            if native_display.is_none() && ass.is_none() && srt.is_none(){return Ok(None)}
            let raw=latest_asset_key(db,job.task_id,"video_raw").await?.ok_or_else(||AppError::NotFound("render source missing".into()))?;
            (raw,ass,srt)
        };
    let (cues,bilingual)=if let Some(display)=native_display {display} else {
        // Preserve externally supplied ASS and Python-generated legacy ASS.
        // Only rebuild our own generated scripts or missing scripts from SRT.
        if existing_ass.as_ref().is_some_and(|key|!key.starts_with(&format!("v2/sub/{}/",job.task_id)) && !key.starts_with(&format!("v2/render/{}/",job.task_id))){return Ok(None)}
        let Some(srt)=srt else{return Ok(None)};
        let path=registry.resolve_existing(&srt).await?;
        if fs::metadata(&path).await?.len()>32*1024*1024{return Err(AppError::Invalid("render SRT too large".into()))}
        (crate::subtitles::parse_srt(&fs::read_to_string(path).await?)?,false)
    };
    let p=super::asr::settings(db,job).await?;
    let media=probe_video(&config.ffprobe_binary,&registry.resolve_existing(&raw).await?).await?;
    let (w,h)=ass_dimensions(&media);
    let ass=crate::subtitles::video_ass(&cues,w,h,bilingual,p.primary_font_scale_percent,p.secondary_font_scale_percent)?;
    let out=format!("v2/render/{}/{}/subtitle-layout-v2.ass",job.task_id,job.id);
    write_task_asset(db,registry,job,"subtitle_ass",&out,ass.as_bytes()).await?;
    Ok(Some(out))
}
pub(crate) async fn prepared_render_ass(db:&Database,registry:&AssetRegistry,task:Uuid,job:Uuid)->AppResult<Option<String>>{
    let key=format!("v2/render/{task}/{job}/subtitle-layout-v2.ass");
    let exists:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1 AND kind::text='subtitle_ass' AND storage_key=$2)").bind(task).bind(&key).fetch_one(&db.pool).await?;
    if !exists{return Ok(None)}
    crate::subtitle_resume_v1::asset_digest(db,registry,task,"subtitle_ass",&key).await?;
    Ok(Some(key))
}
// Old, already queued remote dispatches may still reference the previous
// immutable layout. Never use this fallback when preparing a new render.
pub(crate) async fn legacy_prepared_render_ass(db:&Database,registry:&AssetRegistry,task:Uuid,job:Uuid)->AppResult<Option<String>>{
    let key=format!("v2/render/{task}/{job}/subtitle.ass");
    let exists:bool=sqlx::query_scalar("SELECT EXISTS(SELECT 1 FROM assets WHERE task_id=$1 AND kind::text='subtitle_ass' AND storage_key=$2)").bind(task).bind(&key).fetch_one(&db.pool).await?;
    if !exists{return Ok(None)}
    crate::subtitle_resume_v1::asset_digest(db,registry,task,"subtitle_ass",&key).await?;
    Ok(Some(key))
}
pub async fn render(
    config: &Config,
    db: &Database,
    registry: &AssetRegistry,
    job: &WorkItem,
) -> AppResult<Value> {
    let stage_started=Instant::now();
    // A new selective subtitle version invalidates the previously burned-in
    // video; never reuse a video_final from an earlier subtitle generation.
    let selective: bool = sqlx::query_scalar(
        "SELECT configuration ? 'selective_retranslate' OR configuration ? 'subtitle_resume_plan' OR configuration ? 'after_render_publish'
        FROM vr2_workflows WHERE id=$1",
    )
    .bind(job.workflow_id)
    .fetch_one(&db.pool)
    .await?;
    let cfg = profile(db, job).await?;
    let generated=prepare_render_ass(config,db,registry,job,&cfg).await?;
    let current=current_render_subtitles(db,registry,job.task_id,job.workflow_id).await?;
    let existing = if selective || cfg.soft_sub || generated.is_some() || current.is_some() {
        None
    } else {
        latest_asset_key(db, job.task_id, "video_final").await?
    };
    if let Some(key) = existing
        && let Ok(path) = registry.resolve_existing(&key).await
        && probe_video(&config.ffprobe_binary, &path).await.is_ok()
    {
        let mut result =
            ensure_task_asset(db, registry, job.task_id, job, "video_final", &key).await?;
        result["reused"] = json!(true);
        return Ok(result);
    }
    let pinned =
        crate::subtitle_resume_v1::render_inputs(db, registry, job.task_id, job.workflow_id)
            .await?;
    let explicit =
        crate::social_publish::explicit_render_inputs(db, registry, job.task_id, job.workflow_id)
            .await?;
    let source_key = if let Some((raw, _, _)) = &explicit {
        raw.clone()
    } else if let Some((raw, _, _)) = &pinned {
        raw.clone()
    } else {
        latest_asset_key(db, job.task_id, "video_raw")
            .await?
            .ok_or_else(|| AppError::NotFound("render input video_raw asset missing".into()))?
    };
    let input = registry.resolve_existing(&source_key).await?;
    let input_probe=probe_video(&config.ffprobe_binary, &input).await?;
    let duration=input_probe["format"]["duration"].as_str().and_then(|v|v.parse::<f64>().ok()).unwrap_or(0.0);
    let (ass,srt)=if let Some((_,ass,srt))=explicit{(ass,srt)}
        else if let Some((_,ass,srt))=pinned{(ass,Some(srt))}
        else if let Some(inputs)=current{inputs}
        else{(latest_asset_key(db,job.task_id,"subtitle_ass").await?,
              latest_asset_key(db,job.task_id,"subtitle_srt").await?)};
    // Match the remote worker: hard subtitles take precedence when both
    // switches are on; otherwise mux a separate SRT track.
    let versioned_layout=generated.is_some();
    let ass=generated.or(ass);
    let burn=cfg.burn_in && (ass.is_some() || srt.is_some());
    let soft=!burn && cfg.soft_sub && srt.is_some();
    let subtitle_key=if burn{ass.or(srt)}else if soft{srt}else{None};
    let subtitle = match subtitle_key {
        Some(key) => Some(registry.resolve_existing(&key).await?),
        None => None,
    };
    if !burn && !soft {
        // Reuse v2 original asset, keeping an explicit new reference.
        return ensure_task_asset(db, registry, job.task_id, job, "video_final", &source_key).await;
    }
    let extension=if soft{"mkv"}else{"mp4"};
    let suffix=if versioned_layout && burn {"-layout-v2"} else {""};
    let output_key = format!("v2/render/{}/{}{suffix}.{extension}", job.task_id, job.id);
    let output = registry.resolve_existing(&output_key).await?;
    if let Some(parent) = output.parent() {
        fs::create_dir_all(parent).await?;
    }
    if fs::metadata(&output).await.is_ok()
        && probe_video(&config.ffprobe_binary, &output).await.is_ok_and(|v|!soft || is_soft_sub_media(&v))
    {
        return ensure_task_asset(db, registry, job.task_id, job, "video_final", &output_key).await;
    }
    let temp = Builder::new()
        .prefix(".render-attempt-")
        .suffix(&format!(".partial.{extension}"))
        .tempfile_in(
            output
                .parent()
                .ok_or_else(|| AppError::Invalid("render output parent missing".into()))?,
        )?;
    let policy=if burn{devices::policy(db).await?}else{None};
    let pinned_codec=if policy.is_some(){
        sqlx::query_scalar::<_,bool>("SELECT COALESCE(jsonb_typeof(configuration#>'{render,video_codec}')='string',false) FROM vr2_workflows WHERE id=$1")
            .bind(job.workflow_id).fetch_one(&db.pool).await?
    }else{false};
    let mut render_metrics = with_render_progress(db,job,duration,async {
        if soft{mux_soft_sub(config,&input,subtitle.as_deref().ok_or_else(||AppError::Conflict("soft subtitle input missing".into()))?,temp.path()).await}
        else if let Some(policy)=&policy{transcode_with_policy(config,&input,temp.path(),subtitle.as_deref(),&cfg,policy,pinned_codec).await}
        else{transcode(config, &input, temp.path(), subtitle.as_deref(), &cfg).await}
    }).await?;
    let tick=Instant::now();
    let output_probe=probe_video(&config.ffprobe_binary, temp.path()).await?;
    render_metrics["output_probe_seconds"]=json!(tick.elapsed().as_secs_f64());
    render_metrics["output_video_bitrate"]=output_probe["streams"].as_array().and_then(|s|s.iter().find(|x|x["codec_type"]=="video")).map(|s|s["bit_rate"].clone()).unwrap_or(Value::Null);
    let tick=Instant::now();
    fs::File::open(temp.path()).await?.sync_all().await?;
    render_metrics["output_sync_seconds"]=json!(tick.elapsed().as_secs_f64());
    let tick=Instant::now();
    let mut result =
        install_task_asset(db, registry, job, "video_final", &output_key, temp.path()).await?;
    render_metrics["asset_install_seconds"]=json!(tick.elapsed().as_secs_f64());
    render_metrics["render_stage_seconds"]=json!(stage_started.elapsed().as_secs_f64());
    result["render_metrics"] = render_metrics;
    Ok(result)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[tokio::test]
    async fn local_dual_gpu_policy_smoke() {
        let Ok(root)=std::env::var("VIDEOROLL_DUAL_GPU_TEST_ROOT") else{return;};
        let root=PathBuf::from(root);
        let config=Config::from_env().unwrap();
        let profile=RenderProfile{video_codec:"h264".into(),..RenderProfile::default()};
        for (intel,backend) in [(true,"vaapi"),(false,"nvidia")] {
            let mut policy=devices::LocalDeviceProfiles::default();
            policy.intel.enabled=intel;
            policy.nvidia.enabled=!intel;
            policy.software_fallback=false;
            for (name,expected) in [("static","event"),("dynamic","live")] {
                let output=root.join(format!("{backend}-{name}.mp4"));
                let metrics=transcode_with_policy(&config,&root.join("source.mp4"),&output,Some(&root.join(format!("{name}.ass"))),&profile,&policy,true).await.unwrap();
                assert_eq!(metrics["backend"],backend);
                assert_eq!(metrics["output_codec"],"h264");
                let mode=metrics["subtitle_overlay_mode"].as_str().unwrap_or("");
                if expected=="event"{assert!(mode.contains("event"),"metrics={metrics}");}
                else{assert!(!mode.contains("event"),"metrics={metrics}");}
                let check=Command::new(&config.ffprobe_binary).args(["-v","error","-count_frames","-select_streams","v:0","-show_entries","stream=nb_read_frames,avg_frame_rate","-of","json"]).arg(&output).output().await.unwrap();
                assert!(check.status.success());
                let value:Value=serde_json::from_slice(&check.stdout).unwrap();
                assert_eq!(value["streams"][0]["nb_read_frames"],"180");
                assert_eq!(value["streams"][0]["avg_frame_rate"],"60/1");
                println!("GPU_SMOKE {backend} {name} {metrics}");
            }
        }
    }
    #[test]
    fn configured_intel_render_node_is_used_automatically_unless_disabled() {
        assert!(render_gpu_requested(false, true, true));
        assert!(!render_gpu_requested(false, true, false));
        assert!(!render_gpu_requested(false, false, true));
        assert!(render_gpu_requested(true, false, false));
    }
    #[test]
    fn supported_encoders_and_presets() {
        let src = Path::new("/tmp/source.mp4");
        let dst = Path::new("/tmp/output.mp4");
        let opts = RenderProfile::default();
        let args = encode_args(src, dst, None, &opts, None).unwrap();
        assert!(args.iter().any(|s| s == "libx264"));
        let mut av1 = opts;
        av1.video_codec = "av1".into();
        av1.use_intel_gpu = true;
        let args = encode_args(src, dst, None, &av1, Some("/dev/dri/renderD128")).unwrap();
        assert!(args.iter().any(|s| s == "av1_vaapi"));
        assert!(args.iter().any(|s| s == "/dev/dri/renderD128"));
        av1.use_intel_gpu=false;
        av1.video_preset=Some("4".into());
        av1.video_crf=Some(60);
        let args=encode_args(src,dst,None,&av1,None).unwrap();
        assert!(args.windows(2).any(|v|v[0]=="-preset" && v[1]=="4"));
        assert!(args.windows(2).any(|v|v[0]=="-crf" && v[1]=="60"));
        let args=vaapi_encoder_args(&av1,"av1",None);
        assert!(args.windows(2).any(|v|v[0]=="-global_quality" && v[1]=="60"));
        av1.video_codec="h264".into();
        av1.video_preset=Some("placebo".into());
        let args=encode_args(src,dst,None,&av1,None).unwrap();
        assert!(args.windows(2).any(|v|v[0]=="-crf" && v[1]=="51"));
        assert!(args.windows(2).any(|v|v[0]=="-preset" && v[1]=="placebo"));
        av1.video_crf=Some(0);
        assert!(encode_args(src,dst,None,&av1,None).unwrap().windows(2).any(|v|v[0]=="-crf" && v[1]=="0"));
        av1.video_codec = "rawvideo".into();
        assert!(encode_args(src, dst, None, &av1, None).is_err());
    }
    #[test]
    fn automatic_av1_rate_uses_source_and_explicit_quality_wins() {
        let mut p=RenderProfile{video_codec:"av1".into(),video_crf:None,..RenderProfile::default()};
        let probe=json!({"format":{"duration":"93.221"},"streams":[{"codec_type":"video","width":1920,"height":1080,"avg_frame_rate":"30000/1001","bit_rate":"653796"}]});
        let target=adaptive_av1_bitrate(&p,&probe).unwrap();
        assert!((980_000..=1_000_000).contains(&target));
        let args=vaapi_encoder_args(&p,"av1",Some(target));
        assert!(args.windows(2).any(|v|v[0]=="-rc_mode" && v[1]=="VBR"));
        assert!(!args.iter().any(|s|s=="-global_quality"));
        let fallback=vaapi_encoder_args(&p,"av1",None);
        assert!(fallback.windows(2).any(|v|v[0]=="-global_quality" && v[1]=="24"));
        p.video_crf=Some(36);
        assert!(adaptive_av1_bitrate(&p,&probe).is_none());
        assert!(vaapi_encoder_args(&p,"av1",Some(target)).windows(2).any(|v|v[0]=="-global_quality" && v[1]=="36"));
        p.video_crf=None;
        assert!(adaptive_av1_bitrate(&p,&json!({"format":{"duration":"10"},"streams":[{"codec_type":"video","width":1920,"height":1080}]})).is_none());
        let args=encode_args(Path::new("/tmp/a.mp4"),Path::new("/tmp/b.mp4"),None,&p,None).unwrap();
        assert!(args.windows(2).any(|v|v[0]=="-c:a" && v[1]=="copy"));
        assert!(args.windows(2).any(|v|v[0]=="-crf" && v[1]=="24"));
    }
    #[test]
    fn automatic_nvenc_rate_and_cqp_fallback(){
        let mut p=RenderProfile{video_codec:"hevc".into(),video_crf:Some(23),rate_control:Some("auto".into()),..RenderProfile::default()};
        let probe=json!({"format":{"duration":"10"},"streams":[{"codec_type":"video","width":1920,"height":1080,"avg_frame_rate":"30/1","bit_rate":"2000000"}]});
        let target=adaptive_nvenc_bitrate(&p,&probe).unwrap();
        assert_eq!(target,3_000_000);
        let args=nvenc_encoder_args(&p,"hevc",Some(target));
        assert!(args.windows(2).any(|v|v[0]=="-rc"&&v[1]=="vbr"));
        assert!(args.windows(2).any(|v|v[0]=="-b:v"&&v[1]=="3000000"));
        let fallback=nvenc_encoder_args(&p,"hevc",None);
        assert!(fallback.windows(2).any(|v|v[0]=="-rc"&&v[1]=="constqp"));
        assert!(fallback.windows(2).any(|v|v[0]=="-qp"&&v[1]=="23"));
        assert!(adaptive_nvenc_bitrate(&p,&json!({})).is_none());
        p.rate_control=Some("cqp".into());
        assert!(adaptive_nvenc_bitrate(&p,&probe).is_none());
        assert!(nvenc_encoder_args(&p,"hevc",Some(target)).windows(2).any(|v|v[0]=="-rc"&&v[1]=="constqp"));
        p.rate_control=Some("cbr".into());p.bitrate_kbps=Some(5000);
        assert!(nvenc_encoder_args(&p,"hevc",None).windows(2).any(|v|v[0]=="-b:v"&&v[1]=="5000000"));
    }
    #[tokio::test]
    async fn original_video_av1_rate_benchmark() {
        let Ok(root)=std::env::var("VIDEOROLL_AV1_RATE_TEST_ROOT") else{return;};
        let root=PathBuf::from(root);
        let config=Config::from_env().unwrap();
        let source=root.join("source.mp4");
        let ass=root.join("subtitle.ass");
        for (label,quality) in [("cqp24",Some(24)),("adaptive",None)] {
            let p=RenderProfile{video_codec:"av1".into(),video_crf:quality,use_intel_gpu:true,..RenderProfile::default()};
            let output=root.join(format!("{label}-rust.mp4"));
            let result=transcode(&config,&source,&output,Some(&ass),&p).await.unwrap();
            let probe=probe_video(&config.ffprobe_binary,&output).await.unwrap();
            assert_eq!(result["encoder"],"av1_vaapi");
            assert_eq!(result["subtitle_overlay_mode"],"event-vfr");
            assert_eq!(result["video_rate_control"],if quality.is_none(){"VBR"}else{"CQP"});
            assert!(probe["streams"].as_array().unwrap().iter().any(|s|s["codec_type"]=="audio" && s["codec_name"]=="opus"));
            println!("BENCH {}",json!({"label":label,"size":fs::metadata(&output).await.unwrap().len(),"metrics":result,"probe":probe}));
        }
    }
    // Opt-in benchmark: no DB connection, no production jobs, identical fixture
    // and encoder quality as the Python reference.
    #[tokio::test]
    async fn vaapi_render_benchmark() {
        let Ok(root) = std::env::var("VIDEOROLL_RENDER_BENCH_ROOT") else {
            return;
        };
        let config = Config::from_env().expect("isolated benchmark config");
        let root = PathBuf::from(root);
        let profile = RenderProfile {
            video_codec: "av1".into(),
            use_intel_gpu: true,
            video_crf: Some(24),
            video_preset: Some("4".into()),
            ..RenderProfile::default()
        };
        for name in ["1080p60", "4k60"] {
            let source = root.join(format!("{name}.mp4"));
            let ass = root.join(format!("{name}.ass"));
            let output = root.join(format!("{name}-rust.mp4"));
            let start = Instant::now();
            let metrics = transcode(&config, &source, &output, Some(&ass), &profile)
                .await
                .unwrap();
            let elapsed = start.elapsed().as_secs_f64();
            assert_eq!(metrics["subtitle_overlay_mode"], "event-vfr", "{metrics}");
            assert_eq!(metrics["decode_mode"], "vaapi", "{metrics}");
            println!(
                "BENCH {}",
                json!({"engine":"rust","fixture":name,"seconds":elapsed,"metrics":metrics})
            );
        }
    }
    #[tokio::test]
    async fn vaapi_two_concurrent_render_benchmark() {
        let Ok(root) = std::env::var("VIDEOROLL_RENDER_BENCH_ROOT") else {
            return;
        };
        let config = Config::from_env().expect("isolated benchmark config");
        let root = PathBuf::from(root);
        let source = root.join("4k60.mp4");
        let ass = root.join("4k60.ass");
        let a = root.join("4k60-concurrent-a.mp4");
        let b = root.join("4k60-concurrent-b.mp4");
        let profile = RenderProfile {
            video_codec: "av1".into(),
            use_intel_gpu: true,
            video_crf: Some(24),
            video_preset: Some("4".into()),
            ..RenderProfile::default()
        };
        let start = Instant::now();
        let (ra, rb) = tokio::join!(
            transcode(&config, &source, &a, Some(&ass), &profile),
            transcode(&config, &source, &b, Some(&ass), &profile)
        );
        let elapsed = start.elapsed().as_secs_f64();
        for result in [ra.unwrap(), rb.unwrap()] {
            assert_eq!(result["subtitle_overlay_mode"], "event-vfr", "{result}");
            assert_eq!(result["decode_mode"], "vaapi", "{result}");
        }
        println!(
            "CONCURRENT_BENCH {}",
            json!({"jobs":2,"fixture":"4k60","seconds":elapsed})
        );
    }
    #[tokio::test]
    async fn vaapi_event_cache_hardware_smoke() {
        if std::env::var_os("VIDEOROLL_RUN_VAAPI_SMOKE").is_none() {
            return;
        }
        let config = Config::from_env().expect("isolated smoke config");
        let source =
            PathBuf::from(std::env::var("VIDEOROLL_RENDER_SMOKE_SOURCE").expect("smoke source"));
        let subtitle =
            PathBuf::from(std::env::var("VIDEOROLL_RENDER_SMOKE_ASS").expect("smoke ASS"));
        let output_dir = Builder::new()
            .prefix("videoroll-vaapi-smoke-")
            .tempdir()
            .unwrap();
        let output = output_dir.path().join("event-cache.mp4");
        let profile = RenderProfile {
            burn_in: true,
            soft_sub: false,
            video_codec: "h264".into(),
            use_intel_gpu: false,
            video_crf: Some(23),
            video_preset: Some("fast".into()),
            rate_control: None,
            bitrate_kbps: None,
            ass_style: "clean_white".into(),
        };
        let metrics = transcode(&config, &source, &output, Some(&subtitle), &profile)
            .await
            .unwrap();
        assert_eq!(
            metrics["subtitle_overlay_mode"], "event-vfr",
            "metrics={metrics}"
        );
        assert_eq!(metrics["decode_mode"], "vaapi");
        assert!(metrics["subtitle_event_cache_states"].as_u64().unwrap_or(0) >= 2);
        let probe = probe_video(&config.ffprobe_binary, &output).await.unwrap();
        assert!(
            probe["streams"]
                .as_array()
                .unwrap()
                .iter()
                .any(|stream| stream["codec_type"] == "video")
        );
        let mut dynamic_text = std::fs::read_to_string(&subtitle).unwrap();
        dynamic_text = dynamic_text.replace(
            "First static subtitle",
            "{\\fad(100,100)}First animated subtitle",
        );
        let dynamic_ass = output_dir.path().join("dynamic.ass");
        std::fs::write(&dynamic_ass, dynamic_text).unwrap();
        let dynamic_output = output_dir.path().join("live-dynamic.mp4");
        let dynamic_metrics = transcode(
            &config,
            &source,
            &dynamic_output,
            Some(&dynamic_ass),
            &profile,
        )
        .await
        .unwrap();
        assert_eq!(
            dynamic_metrics["subtitle_overlay_mode"], "live-band-dynamic",
            "metrics={dynamic_metrics}"
        );
        assert_eq!(dynamic_metrics["subtitle_overlay_fps"], "60/1");
    }
    #[tokio::test]
    async fn vaapi_p010_av1_smoke() {
        if std::env::var_os("VIDEOROLL_RUN_VAAPI_SMOKE").is_none() {
            return;
        }
        let Ok(source) = std::env::var("VIDEOROLL_RENDER_SMOKE_10BIT_SOURCE") else {
            return;
        };
        let config = Config::from_env().expect("isolated smoke config");
        let subtitle =
            PathBuf::from(std::env::var("VIDEOROLL_RENDER_SMOKE_ASS").expect("smoke ASS"));
        let output_dir = Builder::new()
            .prefix("videoroll-vaapi-p010-smoke-")
            .tempdir()
            .unwrap();
        let output = output_dir.path().join("p010-av1.mp4");
        let profile = RenderProfile {
            burn_in: true,
            soft_sub: false,
            video_codec: "av1".into(),
            use_intel_gpu: false,
            video_crf: Some(24),
            video_preset: Some("4".into()),
            rate_control: None,
            bitrate_kbps: None,
            ass_style: "clean_white".into(),
        };
        let metrics = transcode(
            &config,
            Path::new(&source),
            &output,
            Some(&subtitle),
            &profile,
        )
        .await
        .unwrap();
        assert_eq!(metrics["output_bit_depth"], 10, "metrics={metrics}");
        let probe = probe_video(&config.ffprobe_binary, &output).await.unwrap();
        assert!(probe["streams"].as_array().unwrap().iter().any(|stream|stream["codec_type"]=="video"&&stream["pix_fmt"]=="yuv420p10le"));
    }
    #[test]
    fn reject_filter_argument_injection() {
        assert!(ffmpeg_subtitle_filter(Path::new("/tmp/b;unsafe.srt")).is_err());
        assert!(ffmpeg_subtitle_filter(Path::new("/tmp/b'a.srt")).is_err());
        assert!(ffmpeg_subtitle_filter(Path::new("/tmp/b:c.srt")).is_err());
    }
}
