//! Durable host render policy. The job's explicit codec remains authoritative;
//! optional device preference only applies to unpinned tasks.
use crate::{AppError, AppResult, Database, api::AppState};
use axum::{Json, extract::State};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{collections::HashMap, fs::File, os::fd::AsRawFd, path::PathBuf, sync::{LazyLock, Mutex}, time::{Duration, Instant}};

pub(crate) const KEY: &str = "render.local_devices";

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct DeviceProfile {
    pub enabled: bool,
    pub slots: usize,
    pub codec: String,
    pub quality: Option<u8>,
    pub preset: Option<String>,
    pub rate_control: String,
    pub bitrate_kbps: Option<u32>,
    #[serde(default)]
    pub bit_depth: Option<u8>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct LocalDeviceProfiles {
    pub intel: DeviceProfile,
    pub nvidia: DeviceProfile,
    pub allow_device_codec: bool,
    pub software_fallback: bool,
    pub nvidia_uuid: Option<String>,
    pub nvidia_min_free_mib: u64,
}
impl Default for LocalDeviceProfiles {
    fn default() -> Self {
        Self {
            intel: DeviceProfile {enabled:true, slots:2, codec:"av1".into(), quality:None, preset:None, rate_control:"auto".into(), bitrate_kbps:None, bit_depth:None},
            nvidia: DeviceProfile {enabled:true, slots:1, codec:"h264".into(), quality:Some(23), preset:Some("p5".into()), rate_control:"cqp".into(), bitrate_kbps:None, bit_depth:None},
            allow_device_codec:false, software_fallback:true, nvidia_uuid:None, nvidia_min_free_mib:8192,
        }
    }
}
pub(crate) fn normalized_codec(value: &str) -> Option<&'static str> {
    match value { "h264" | "avc" => Some("h264"), "hevc" | "h265" => Some("hevc"), "av1" => Some("av1"), _ => None }
}
impl LocalDeviceProfiles {
    pub(crate) fn validate(&self) -> AppResult<()> {
        for (name, p) in [("intel", &self.intel), ("nvidia", &self.nvidia)] {
            let codec_ok = p.codec == "task" || normalized_codec(&p.codec).is_some_and(|c| name == "intel" || c != "av1");
            let preset_ok = p.preset.as_ref().is_none_or(|v| {
                if name == "nvidia" {
                    matches!(v.as_str(),"p1"|"p2"|"p3"|"p4"|"p5"|"p6"|"p7")
                } else {
                    matches!(v.as_str(),"ultrafast"|"superfast"|"veryfast"|"faster"|"fast"|"medium"|"slow"|"slower"|"veryslow"|"placebo")
                    || v.parse::<u8>().is_ok_and(|n| n <= 13)
                }
            });
            let depth_ok = p.bit_depth.is_none_or(|depth| name == "nvidia" && (depth == 8 || (depth == 10 && (p.codec == "task" || normalized_codec(&p.codec) == Some("hevc")))));
            if !codec_ok || !depth_ok || !(1..=3).contains(&p.slots)
                || p.quality.is_some_and(|q| q > 63 || (name == "nvidia" && q > 51))
                || !preset_ok || !matches!(p.rate_control.as_str(),"auto"|"cqp"|"vbr"|"cbr")
                || p.bitrate_kbps.is_some_and(|b| !(100..=120000).contains(&b))
                || (matches!(p.rate_control.as_str(),"vbr"|"cbr") && p.bitrate_kbps.is_none())
            {return Err(AppError::Invalid(format!("invalid {name} render profile")));}
        }
        if !(1024..=32768).contains(&self.nvidia_min_free_mib) || self.nvidia_uuid.as_ref().is_some_and(|v| !valid_uuid(v)) {
            return Err(AppError::Invalid("invalid NVIDIA UUID or reserved memory".into()));
        }
        Ok(())
    }
}
fn valid_uuid(v:&str)->bool {
    v.starts_with("GPU-") && v.len() <= 64 && v[4..].bytes().all(|b|b.is_ascii_hexdigit() || b==b'-') && v.len()>4
}
pub(crate) fn choose_codec(task:&str, profile:&DeviceProfile, override_allowed:bool, nvidia:bool)->Option<&'static str>{
    let codec=normalized_codec(if override_allowed && profile.codec!="task" {&profile.codec} else {task})?;
    (!nvidia || codec!="av1").then_some(codec)
}

#[derive(Debug, Serialize)]
pub(crate) struct PolicyView {
    pub version:i32,
    pub configured:bool,
    pub profiles:LocalDeviceProfiles,
    pub node_capacity:i64,
}
async fn load(db:&Database)->AppResult<Option<(LocalDeviceProfiles,i32)>>{
    let row:Option<(Value,i32)>=sqlx::query_as("SELECT value_json,version FROM app_settings WHERE key=$1").bind(KEY).fetch_optional(&db.pool).await?;
    row.map(|(v,version)|{
        let profiles:LocalDeviceProfiles=serde_json::from_value(v).map_err(|_|AppError::Invalid("stored render device policy is invalid".into()))?;
        profiles.validate()?;
        Ok((profiles,version))
    }).transpose()
}
pub(crate) async fn policy(db:&Database)->AppResult<Option<LocalDeviceProfiles>>{
    Ok(load(db).await?.map(|v|v.0))
}
pub(crate) async fn read_policy(State(s):State<AppState>)->AppResult<Json<PolicyView>>{
    let existing=load(&s.db).await?;
    let configured=existing.is_some();
    let (profiles,version)=existing.unwrap_or((LocalDeviceProfiles::default(),0));
    Ok(Json(PolicyView{version,configured,profiles,node_capacity:super::hardware_admission::render_capacity()}))
}
#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct PolicyUpdate {
    expected_version:i32,
    profiles:LocalDeviceProfiles,
}
pub(crate) async fn update_policy(State(s):State<AppState>,Json(update):Json<PolicyUpdate>)->AppResult<Json<PolicyView>>{
    crate::render_management_control_v1::can_write()?;
    update.profiles.validate()?;
    let mut tx=s.db.pool.begin().await?;
    sqlx::query("SELECT pg_advisory_xact_lock(hashtextextended($1,0))").bind(format!("app.settings:{KEY}")).execute(&mut *tx).await?;
    let version:Option<i32>=sqlx::query_scalar("SELECT version FROM app_settings WHERE key=$1 FOR UPDATE").bind(KEY).fetch_optional(&mut *tx).await?;
    if version.unwrap_or(0)!=update.expected_version{return Err(AppError::Conflict("render device settings changed; reload before saving".into()));}
    let next=update.expected_version.checked_add(1).ok_or_else(||AppError::Conflict("render policy version exhausted".into()))?;
    sqlx::query("INSERT INTO app_settings(key,value_json,version) VALUES($1,$2,$3) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=EXCLUDED.version,updated_at=now()")
        .bind(KEY).bind(json!(update.profiles)).bind(next).execute(&mut *tx).await?;
    tx.commit().await?;
    Ok(Json(PolicyView{version:next,configured:true,profiles:update.profiles,node_capacity:super::hardware_admission::render_capacity()}))
}

#[derive(Debug, Clone)]
pub(crate) struct NvidiaDevice {pub uuid:String, pub free_mib:u64}
pub(crate) async fn probe_nvidia(uuid:Option<&str>)->Option<NvidiaDevice>{
    let mut cmd=tokio::process::Command::new("nvidia-smi");
    cmd.args(["--query-gpu=uuid,memory.free","--format=csv,noheader,nounits"]).kill_on_drop(true);
    let output=tokio::time::timeout(Duration::from_secs(3),cmd.output()).await.ok()?.ok()?;
    if !output.status.success() || output.stdout.len()>8192{return None;}
    let raw=String::from_utf8(output.stdout).ok()?;
    let mut rows=raw.lines().filter_map(|line|{
        let (id,mib)=line.split_once(',')?;
        let id=id.trim();
        if !valid_uuid(id) || uuid.is_some_and(|v|v!=id){return None;}
        Some(NvidiaDevice{uuid:id.into(),free_mib:mib.trim().parse().ok()?})
    });
    let selected=rows.next()?;
    // A multi-NVIDIA host must explicitly pin a GPU UUID.
    if rows.next().is_some(){return None;}
    Some(selected)
}

// The AI broker owns the same gate. When shared CUDA admission is enabled,
// NVENC is permitted only with memory headroom; exclusive AI requests win
// by making the non-blocking render probe ineligible.
pub(crate) fn try_ai_gate()->Option<File>{
    let root=std::env::var_os("VIDEOROLL_V2_YOUDUB_RUNTIME").map(PathBuf::from)
        .unwrap_or_else(||PathBuf::from("/DATA/videoroll-rust-youdub"));
    let f=std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(false)
        .open(root.join(".videoroll-native-gpu.lock")).ok()?;
    if unsafe{libc::flock(f.as_raw_fd(),libc::LOCK_SH|libc::LOCK_NB)}!=0 {return None;}
    Some(f)
}

static UNHEALTHY:LazyLock<Mutex<HashMap<String,Instant>>>=LazyLock::new(||Mutex::new(HashMap::new()));
pub(crate) fn cooling_down(id:&str)->bool{
    let mut map=UNHEALTHY.lock().unwrap_or_else(|e|e.into_inner());
    map.retain(|_,t|t.elapsed()<Duration::from_secs(60));
    map.contains_key(id)
}
pub(crate) fn failed(id:&str){UNHEALTHY.lock().unwrap_or_else(|e|e.into_inner()).insert(id.into(),Instant::now());}

#[cfg(test)]
mod tests{
    use super::*;
    #[test]
    fn pinned_codec_and_device_preference(){
        let p=LocalDeviceProfiles::default();
        assert!(p.validate().is_ok());
        assert_eq!(choose_codec("av1",&p.nvidia,false,true),None);
        assert_eq!(choose_codec("av1",&p.nvidia,true,true),Some("h264"));
        assert_eq!(choose_codec("h264",&p.intel,false,false),Some("h264"));
        assert_eq!(choose_codec("h264",&p.intel,true,false),Some("av1"));
    }
    #[test]
    fn hevc_main10_three_slots_and_legacy_policy(){
        let mut p=LocalDeviceProfiles::default();
        p.nvidia.slots=3;
        p.nvidia.codec="hevc".into();
        p.nvidia.bit_depth=Some(10);
        assert!(p.validate().is_ok());
        let mut stored=serde_json::to_value(&p).unwrap();
        stored["nvidia"].as_object_mut().unwrap().remove("bit_depth");
        assert_eq!(serde_json::from_value::<LocalDeviceProfiles>(stored).unwrap().nvidia.bit_depth,None);
        p.nvidia.codec="h264".into();
        assert!(p.validate().is_err());
        p.nvidia.codec="hevc".into();
        p.nvidia.bit_depth=Some(12);
        assert!(p.validate().is_err());
    }
    #[test]
    fn rejects_invalid_device_params(){
        let mut p=LocalDeviceProfiles::default();
        p.nvidia.codec="av1".into();
        assert!(p.validate().is_err());
        p.nvidia.codec="h264".into();
        p.nvidia.rate_control="vbr".into();
        assert!(p.validate().is_err());
        p.nvidia.bitrate_kbps=Some(5000);
        assert!(p.validate().is_ok());
        p.intel.slots=0;
        assert!(p.validate().is_err());
    }
}
