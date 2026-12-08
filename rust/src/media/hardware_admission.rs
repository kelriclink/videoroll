//! Host-local per-device lanes, shared by P1/P2 and local ASR.
//! A long encode never owns the reserved ASR lane. Multi-GPU deployments
//! can map OpenVINO GPU.N to a different DRM node without changing callers.
use crate::{AppError,AppResult};
use std::{fs::{File,OpenOptions},path::Path,os::unix::{fs::{FileTypeExt,MetadataExt},io::AsRawFd}};
use std::time::Duration;

#[derive(Clone,Copy)]
pub(crate) enum Lane { Render, Asr }
impl Lane {
    fn name(self)-> &'static str {match self {Self::Render=>"render",Self::Asr=>"asr"}}
}
async fn lock_file(path:&Path)->AppResult<File>{
    let file=OpenOptions::new().create(true).read(true).write(true).truncate(false).open(path)?;
    loop {
        if unsafe{libc::flock(file.as_raw_fd(),libc::LOCK_EX|libc::LOCK_NB)}==0{return Ok(file);}
        let err=std::io::Error::last_os_error();
        if err.kind()!=std::io::ErrorKind::WouldBlock{return Err(err.into());}
        tokio::time::sleep(Duration::from_millis(250)).await;
    }
}
pub(crate) async fn acquire(root:&Path,device:&str,lane:Lane)->AppResult<File>{
    let meta=std::fs::metadata(device)?;
    if !meta.file_type().is_char_device(){return Err(AppError::Invalid("hardware admission requires a DRM character device".into()));}
    let dir=root.join(".hardware-admission-v1");
    tokio::fs::create_dir_all(&dir).await?;
    lock_file(&dir.join(format!("drm-{}-{}.lock",meta.rdev(),lane.name()))).await
}
// Tickets are process-owned and discoverable across Worker processes.
struct RenderTicket { path:std::path::PathBuf, _owner:File }
impl Drop for RenderTicket { fn drop(&mut self){let _=std::fs::remove_file(&self.path);} }
fn try_lock(file:&File)->AppResult<bool>{
    if unsafe{libc::flock(file.as_raw_fd(),libc::LOCK_EX|libc::LOCK_NB)}==0{return Ok(true);}
    let e=std::io::Error::last_os_error();
    if e.kind()==std::io::ErrorKind::WouldBlock{Ok(false)}else{Err(e.into())}
}
fn open_lock(path:&Path)->AppResult<File>{
    Ok(OpenOptions::new().create(true).read(true).write(true).truncate(false).open(path)?)
}
// Effective deadline = enqueue time + bounded estimated compute seconds.
// An old long job therefore eventually outranks new short jobs.
fn render_score(now_ms:i64,seconds:f64)->i64{
    now_ms.saturating_add((seconds.clamp(0.,1200.)*1000.) as i64)
}
// The durable node admission cap is separate from each device's physical lanes.
pub(crate) fn render_capacity()->i64 {
    std::env::var("VIDEOROLL_V2_RENDER_SLOTS").ok()
        .and_then(|s|s.parse::<i64>().ok()).unwrap_or(1).clamp(1,3)
}
fn render_lane_path(base:&Path,index:usize)->std::path::PathBuf {
    if index==0 {base.to_path_buf()} else {base.with_extension(format!("slot-{index}.lock"))}
}
async fn queued_render(dir:&Path,lane:&Path,estimate:f64,capacity:usize)->AppResult<File>{
    tokio::fs::create_dir_all(dir).await?;
    let selector=dir.join("selector.lock");
    let ticket={
        let _select=lock_file(&selector).await?;
        let name=format!("{:020}-{}.ticket",render_score(chrono::Utc::now().timestamp_millis(),estimate),uuid::Uuid::new_v4());
        let path=dir.join(name);
        let owner=OpenOptions::new().create_new(true).read(true).write(true).open(&path)?;
        let ticket=RenderTicket{path,_owner:owner};
        if !try_lock(&ticket._owner)?{return Err(AppError::Conflict("render ticket ownership failed".into()));}
        ticket
    };
    loop{
        {
            let _select=lock_file(&selector).await?;
            let mut first=None::<std::path::PathBuf>;
            for entry in std::fs::read_dir(dir)?{
                let entry=entry?;let path=entry.path();
                if path.extension().and_then(|s|s.to_str())!=Some("ticket"){continue;}
                if path!=ticket.path{
                    let owner=match OpenOptions::new().read(true).write(true).open(&path){
                        Ok(f)=>f,Err(e) if e.kind()==std::io::ErrorKind::NotFound=>continue,Err(e)=>return Err(e.into())
                    };
                    if try_lock(&owner)?{let _=std::fs::remove_file(&path);continue;}
                }
                if first.as_ref().is_none_or(|p|path<*p){first=Some(path);}
            }
            if first.as_ref()==Some(&ticket.path){
                // Count all existing lanes, including old high-index leases
                // after a live concurrency reduction. Do not preempt them.
                let mut busy=0usize;
                let mut free=None;
                for index in 0..3 {
                    let gpu=open_lock(&render_lane_path(lane,index))?;
                    if try_lock(&gpu)? {
                        if index<capacity && free.is_none(){free=Some(gpu);}
                    }else{busy+=1;}
                }
                if busy<capacity {
                    if let Some(gpu)=free{drop(ticket);return Ok(gpu);}
                }
            }
        }
        tokio::time::sleep(Duration::from_millis(250)).await;
    }
}
pub(crate) async fn acquire_render(root:&Path,device:&str,estimate:f64)->AppResult<File>{
    acquire_render_capacity(root,device,estimate,render_capacity() as usize).await
}
pub(crate) async fn acquire_render_capacity(root:&Path,device:&str,estimate:f64,capacity:usize)->AppResult<File>{
    let meta=std::fs::metadata(device)?;
    if !meta.file_type().is_char_device(){return Err(AppError::Invalid("hardware admission requires a DRM character device".into()));}
    let base=format!("drm-{}-{}",meta.rdev(),Lane::Render.name());
    acquire_named_render(root,&base,estimate,capacity).await
}
pub(crate) async fn acquire_nvenc_render(root:&Path,uuid:&str,estimate:f64,capacity:usize)->AppResult<File>{
    if !uuid.starts_with("GPU-") || uuid.len()>64 || !uuid[4..].bytes().all(|b| b.is_ascii_hexdigit()||b==b'-'){
        return Err(AppError::Invalid("invalid NVIDIA hardware identity".into()));
    }
    acquire_named_render(root,&format!("nvidia-{uuid}-render"),estimate,capacity).await
}
async fn acquire_named_render(root:&Path,base:&str,estimate:f64,capacity:usize)->AppResult<File>{
    let dir=root.join(".hardware-admission-v1");
    tokio::fs::create_dir_all(&dir).await?;
    queued_render(&dir.join(format!("{base}-queue")), &dir.join(format!("{base}.lock")),estimate,capacity.clamp(1,3)).await
}
/// An explicit index-to-DRM mapping makes the scheduler independent of
/// OpenVINO enumeration order when another GPU is installed.
pub(crate) fn asr_device(request:&serde_json::Value)->AppResult<Option<String>>{
    let name=request["device"].as_str().unwrap_or("").trim().to_ascii_uppercase();
    if name!="GPU" && !name.starts_with("GPU.") {return Ok(None);}
    let index=if name=="GPU" {"0"} else {name.strip_prefix("GPU.").unwrap_or("")};
    if index.is_empty() || !index.bytes().all(|c|c.is_ascii_digit()){
        return Err(AppError::Invalid("invalid OpenVINO GPU index".into()));
    }
    let explicit=std::env::var(format!("VIDEOROLL_V2_ASR_RENDER_DEVICE_GPU_{index}")).ok().filter(|s|!s.is_empty());
    if explicit.is_some(){return Ok(explicit);}
    if index=="0" {
        return Ok(std::env::var("VIDEOROLL_V2_ASR_RENDER_DEVICE").ok().filter(|s|!s.is_empty())
            .or_else(||std::env::var("INTEL_GPU_RENDER_DEVICE").ok().filter(|s|!s.is_empty())));
    }
    Err(AppError::Invalid(format!("missing DRM mapping for OpenVINO {name}")))
}
#[cfg(test)]
mod tests{
    use super::*;
    #[test]
    fn estimated_cost_is_bounded_to_prevent_starvation(){
        assert!(render_score(1000,100.)<render_score(1000,1000.));
        assert!(render_score(1000,99999.)<render_score(1_201_001,0.));
    }
    #[tokio::test]
    async fn shared_queue_prefers_short_and_recovers_canceled_tickets(){
        let root=tempfile::tempdir().unwrap();
        let dir=root.path().join("queue");
        let lane=root.path().join("render.lock");
        let occupied=lock_file(&lane).await.unwrap();
        let spawn=|cost:f64|{let d=dir.clone();let l=lane.clone();tokio::spawn(async move{queued_render(&d,&l,cost,1).await.unwrap()})};
        let long=spawn(1000.);
        tokio::time::sleep(Duration::from_millis(100)).await;
        let short=spawn(10.);
        let canceled=spawn(1.);
        tokio::time::sleep(Duration::from_millis(350)).await;
        canceled.abort();let _=canceled.await;
        drop(occupied);
        let a=tokio::time::timeout(Duration::from_secs(3),short).await.unwrap().unwrap();
        assert!(!long.is_finished());drop(a);
        let _=tokio::time::timeout(Duration::from_secs(3),long).await.unwrap().unwrap();
        assert_eq!(std::fs::read_dir(dir).unwrap().filter_map(Result::ok).filter(|e|e.path().extension().and_then(|x|x.to_str())==Some("ticket")).count(),0);
    }
    #[tokio::test]
    async fn three_render_lanes_cap_and_reuse(){
        let root=tempfile::tempdir().unwrap();
        let dir=root.path().join("queue");
        let lane=root.path().join("render.lock");
        let a=queued_render(&dir,&lane,10.,3).await.unwrap();
        let b=queued_render(&dir,&lane,10.,3).await.unwrap();
        let c=queued_render(&dir,&lane,10.,3).await.unwrap();
        assert!(tokio::time::timeout(Duration::from_millis(100),queued_render(&dir,&lane,10.,3)).await.is_err());
        drop(b);
        let d=tokio::time::timeout(Duration::from_secs(2),queued_render(&dir,&lane,10.,3)).await.unwrap().unwrap();
        assert!(tokio::time::timeout(Duration::from_millis(100),queued_render(&dir,&lane,10.,3)).await.is_err());
        drop((a,c,d));
        assert_eq!(std::fs::read_dir(&dir).unwrap().filter_map(Result::ok).filter(|e|e.path().extension().and_then(|x|x.to_str())==Some("ticket")).count(),0);
    }
    #[tokio::test]
    async fn render_serial_asr_reserved_and_drop_releases(){
        let root=tempfile::tempdir().unwrap();
        let render=root.path().join("render.lock");
        let asr=root.path().join("asr.lock");
        let a=lock_file(&render).await.unwrap();
        assert!(tokio::time::timeout(Duration::from_millis(50),lock_file(&render)).await.is_err());
        let b=tokio::time::timeout(Duration::from_millis(50),lock_file(&asr)).await.unwrap().unwrap();
        drop(a);
        let c=tokio::time::timeout(Duration::from_millis(50),lock_file(&render)).await.unwrap().unwrap();
        drop((b,c));
    }
}
