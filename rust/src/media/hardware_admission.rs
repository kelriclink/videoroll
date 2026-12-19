//! Host-local per-device lanes, shared by P1/P2 and local ASR.
//! A long encode never owns the reserved ASR lane. Multi-GPU deployments
//! can map OpenVINO GPU.N to a different DRM node without changing callers.
use crate::{AppError,AppResult};
use std::{fs::{File,OpenOptions},path::Path,os::unix::{fs::{FileTypeExt,MetadataExt},io::AsRawFd},io::{Read,Seek,SeekFrom,Write}};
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
fn count_busy_lanes(base:&Path,count:usize)->AppResult<usize>{
    let mut busy=0;
    for index in 0..count {
        let lane=open_lock(&render_lane_path(base,index))?;
        if !try_lock(&lane)? { busy+=1; }
    }
    Ok(busy)
}
fn asr_capacity_for_render(active_render:usize)->usize{
    match active_render { 0=>2, 1=>1, _=>0 }
}
fn render_capacity_for_asr(configured:usize,active_asr:usize)->usize{
    // One ASR lane and one encode can overlap. A second encode would
    // prevent the next ASR window from acquiring a lane.
    match active_asr { 0=>configured.clamp(1,3), 1=>1, _=>0 }
}
// Wait tickets are process-owned; a dead process cannot leave phantom demand.
// Never remove a foreign ticket here: its queue selector owns cleanup.
fn has_waiters(dir: &Path) -> AppResult<bool> {
    Ok(first_waiter(dir)?.is_some())
}
fn first_waiter(dir: &Path) -> AppResult<Option<std::path::PathBuf>> {
    let mut first=None::<std::path::PathBuf>;
    let entries = match std::fs::read_dir(dir) {
        Ok(v) => v,
        Err(e) if e.kind()==std::io::ErrorKind::NotFound => return Ok(None),
        Err(e) => return Err(e.into()),
    };
    for entry in entries {
        let path = entry?.path();
        if path.extension().and_then(|s|s.to_str()) != Some("ticket") { continue; }
        match OpenOptions::new().read(true).write(true).open(&path) {
            Ok(file) if !try_lock(&file)? => {
                if first.as_ref().is_none_or(|p|path<*p){first=Some(path);}
            }
            Ok(_) => {},
            Err(e) if e.kind()==std::io::ErrorKind::NotFound => {},
            Err(e) => return Err(e.into()),
        }
    }
    Ok(first)
}
// i915 reports local0 size in host pages and usage in bytes. Resolve the
// card from the actual DRM device, not an assumed card index.
fn parse_i915_local_memory(text: &str, page_size: u64) -> Option<(u64,u64)> {
    let mut local = false;
    let mut size = None;
    let mut usage = None;
    for line in text.lines() {
        if line.starts_with("local0:") { local = true; continue; }
        if !local { continue; }
        if !line.starts_with(char::is_whitespace) { break; }
        if let Some(v) = line.trim().strip_prefix("size:") {
            size = v.trim().parse::<u64>().ok().and_then(|n| n.checked_mul(page_size));
        }
        if let Some(v) = line.trim().strip_prefix("usage:") {
            usage = v.trim().parse::<u64>().ok();
        }
    }
    let (total, used) = (size?, usage?);
    (total > 0 && used <= total).then_some((total, used))
}
fn parse_memory_sample(raw: &str) -> Option<(u64,u64)> {
    let mut fields = raw.split_whitespace();
    let total: u64 = fields.next()?.parse().ok()?;
    let used: u64 = fields.next()?.parse().ok()?;
    (fields.next().is_none() && total > 0 && used <= total).then_some((total, used))
}
fn local_memory(rdev: u64) -> Option<(u64,u64)> {
    let device = std::path::PathBuf::from(format!("/sys/dev/char/{}:{}/device", libc::major(rdev), libc::minor(rdev)));
    let driver = std::fs::read_link(device.join("driver")).ok()?;
    if driver.file_name()?.to_str()? != "i915" { return None; }
    // The normal Worker user cannot traverse debugfs. Read only the
    // root-owned, atomically published per-PCI memory counters instead.
    if let Ok(pci) = std::fs::canonicalize(&device) {
        if let Some(name) = pci.file_name() {
            let sample = std::path::Path::new("/run/videoroll-gpu-memory").join(name);
            if let Ok(meta) = std::fs::symlink_metadata(&sample) {
                if meta.is_file() && meta.uid() == 0 && meta.mode() & 0o022 == 0
                    && meta.modified().ok().and_then(|t| t.elapsed().ok()).is_some_and(|age| age <= Duration::from_secs(5))
                {
                    if let Ok(raw) = std::fs::read_to_string(&sample) {
                        if let Some(memory) = parse_memory_sample(&raw) { return Some(memory); }
                    }
                }
            }
        }
    }
    // Root diagnostics may also read the original counters directly.
    let card = std::fs::read_dir(device.join("drm")).ok()?.filter_map(Result::ok)
        .find_map(|entry| {
            let name = entry.file_name();
            let n = name.to_str()?.strip_prefix("card")?;
            (!n.is_empty() && n.bytes().all(|b| b.is_ascii_digit())).then(|| n.to_owned())
        })?;
    let raw = std::fs::read_to_string(format!("/sys/kernel/debug/dri/{card}/i915_gem_objects")).ok()?;
    let page_size = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
    if page_size <= 0 { return None; }
    parse_i915_local_memory(&raw, page_size as u64)
}
fn has_headroom(memory: Option<(u64,u64)>, minimum_mib: u64) -> bool {
    // Unknown/unreadable telemetry keeps the established lane limits.
    memory.is_none_or(|(total, used)| total.saturating_sub(used) >= minimum_mib * 1024 * 1024)
}
// Conservative envelopes (MiB) from A380 observations. All live lane
// locks carry an envelope, including a process that has not allocated yet.
// This is a scheduler reservation, not an OpenVINO/VAAPI allocator limit.
const INT8_ASR_MIB:u64=2400;
const FP16_ASR_MIB:u64=4400;
const RENDER_MIB:u64=1100;
const BASELINE_MIB:u64=896;
const SAFETY_MIB:u64=256;
fn active_reservations(base:&Path,count:usize,fallback:u64)->AppResult<u64>{
    let mut total=0u64;
    for index in 0..count {
        let mut lane=open_lock(&render_lane_path(base,index))?;
        if !try_lock(&lane)? {
            let mut raw=String::new();
            let amount=(&mut lane).take(64).read_to_string(&mut raw).ok()
                .and_then(|_|raw.trim().parse::<u64>().ok())
                .filter(|v|*v>0&&*v<=65536).unwrap_or(fallback);
            total=total.saturating_add(amount);
        }
    }
    Ok(total)
}
fn reserve_lane(mut lane:File,amount:u64)->AppResult<File>{
    lane.set_len(0)?;
    lane.seek(SeekFrom::Start(0))?;
    write!(lane,"{amount}\n")?;
    Ok(lane)
}
fn fits_reservation(memory:Option<(u64,u64)>,reserved:u64,candidate:u64,headroom:u64)->bool{
    has_headroom(memory,headroom) && memory.is_none_or(|(total,_)|
        BASELINE_MIB.saturating_add(reserved).saturating_add(candidate).saturating_add(SAFETY_MIB)*1024*1024<=total)
}
#[derive(Clone)]
struct SharedAdmission { selector:std::path::PathBuf, asr_base:std::path::PathBuf, rdev:u64 }
async fn acquire_asr_budget(dir:&Path,rdev:u64)->AppResult<File>{
    acquire_asr_budget_model(dir,rdev,INT8_ASR_MIB).await
}
async fn acquire_asr_budget_model(dir:&Path,rdev:u64,estimate:u64)->AppResult<File>{
    let selector=dir.join(format!("drm-{rdev}-admission.lock"));
    let asr_base=dir.join(format!("drm-{rdev}-asr.lock"));
    let render_base=dir.join(format!("drm-{rdev}-render.lock"));
    let render_queue=dir.join(format!("drm-{rdev}-render-queue"));
    let asr_queue=dir.join(format!("drm-{rdev}-asr-queue"));
    std::fs::create_dir_all(&asr_queue)?;
    let ticket = {
        let _select=lock_file(&selector).await?;
        make_asr_ticket(&asr_queue)?
    };
    loop {
        let _select=lock_file(&selector).await?;
        let active_render=count_busy_lanes(&render_base,3)?;
        let mut capacity=asr_capacity_for_render(active_render);
        // Once an encode is waiting, reserve its next compatible lane.
        // Existing ASR windows finish naturally, without preemption.
        if has_waiters(&render_queue)? {capacity=capacity.min(1);}
        let active_asr=count_busy_lanes(&asr_base,2)?;
        let reserved=active_reservations(&asr_base,2,FP16_ASR_MIB)?
            .saturating_add(active_reservations(&render_base,3,RENDER_MIB)?);
        if first_waiter(&asr_queue)?.as_ref()==Some(&ticket.path)
            && active_asr<capacity && fits_reservation(local_memory(rdev),reserved,estimate,512) {
            for index in 0..2 {
                let gpu=open_lock(&render_lane_path(&asr_base,index))?;
                if try_lock(&gpu)? {
                    let gpu=reserve_lane(gpu,estimate)?;
                    drop(ticket); drop(_select); return Ok(gpu);
                }
            }
        }
        drop(_select);
        tokio::time::sleep(Duration::from_millis(250)).await;
    }
}
fn make_asr_ticket(dir:&Path)->AppResult<RenderTicket>{
    std::fs::create_dir_all(dir)?;
    let path=dir.join(format!("{:020}-{}.ticket",chrono::Utc::now().timestamp_millis(),uuid::Uuid::new_v4()));
    let owner=OpenOptions::new().create_new(true).read(true).write(true).open(&path)?;
    let ticket=RenderTicket{path,_owner:owner};
    if !try_lock(&ticket._owner)? {return Err(AppError::Conflict("ASR ticket ownership failed".into()));}
    Ok(ticket)
}
// Protect inter-window gaps (audio conversion, checkpoints) from new
// long-running render lanes. No GPU slot is acquired by a stage intent.
pub(crate) struct AsrDemand { _ticket: RenderTicket }
pub(crate) async fn announce_asr(root:&Path,request:&serde_json::Value)->AppResult<Option<AsrDemand>>{
    if request["engine"]!="openvino" {return Ok(None);}
    let Some(device)=asr_device(request)? else{return Ok(None);};
    let meta=std::fs::metadata(device)?;
    if !meta.file_type().is_char_device(){return Err(AppError::Invalid("hardware admission requires a DRM character device".into()));}
    let dir=root.join(".hardware-admission-v1");
    std::fs::create_dir_all(&dir)?;
    let rdev=meta.rdev();
    let _select=lock_file(&dir.join(format!("drm-{rdev}-admission.lock"))).await?;
    Ok(Some(AsrDemand{_ticket:make_asr_ticket(&dir.join(format!("drm-{rdev}-asr-demand")))?}))
}
pub(crate) async fn acquire_asr(root:&Path,device:&str,model:&str)->AppResult<File>{
    let meta=std::fs::metadata(device)?;
    if !meta.file_type().is_char_device(){return Err(AppError::Invalid("hardware admission requires a DRM character device".into()));}
    let dir=root.join(".hardware-admission-v1");
    tokio::fs::create_dir_all(&dir).await?;
    let estimate=if Path::new(model).file_name().and_then(|v|v.to_str()).is_some_and(|v|v.to_ascii_lowercase().contains("int8")){INT8_ASR_MIB}else{FP16_ASR_MIB};
    acquire_asr_budget_model(&dir,meta.rdev(),estimate).await
}
pub(crate) async fn acquire(root:&Path,device:&str,lane:Lane)->AppResult<File>{
    let meta=std::fs::metadata(device)?;
    if !meta.file_type().is_char_device(){return Err(AppError::Invalid("hardware admission requires a DRM character device".into()));}
    let dir=root.join(".hardware-admission-v1");
    tokio::fs::create_dir_all(&dir).await?;
    if matches!(lane,Lane::Asr) {
        acquire_asr_budget(&dir,meta.rdev()).await
    } else {
        lock_file(&dir.join(format!("drm-{}-{}.lock",meta.rdev(),lane.name()))).await
    }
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
        .and_then(|s|s.parse::<i64>().ok()).unwrap_or(1).clamp(1,6)
}
fn render_lane_path(base:&Path,index:usize)->std::path::PathBuf {
    if index==0 {base.to_path_buf()} else {base.with_extension(format!("slot-{index}.lock"))}
}
async fn queued_render(dir:&Path,lane:&Path,estimate:f64,capacity:usize)->AppResult<File>{
    queued_render_inner(dir,lane,estimate,capacity,None).await
}
async fn queued_render_inner(dir:&Path,lane:&Path,estimate:f64,capacity:usize,shared:Option<SharedAdmission>)->AppResult<File>{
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
                // Serialize the shared A380 budget decision with ASR admission.
                let _budget=if let Some(shared)=shared.as_ref(){Some(lock_file(&shared.selector).await?)}else{None};
                let active_asr=if let Some(shared)=shared.as_ref(){count_busy_lanes(&shared.asr_base,2)?}else{0};
                let mut allowed=if shared.is_some(){render_capacity_for_asr(capacity,active_asr)}else{capacity};
                if let Some(s)=shared.as_ref() {
                    let asr_queue=s.selector.parent().unwrap().join(format!("drm-{}-asr-queue",s.rdev));
                    // Do not refill extra encode lanes ahead of waiting ASR.
                    let asr_demand=s.selector.parent().unwrap().join(format!("drm-{}-asr-demand",s.rdev));
                    if has_waiters(&asr_queue)? || has_waiters(&asr_demand)? {allowed=allowed.min(1);}
                }
                let memory_ok = if let Some(s)=shared.as_ref(){
                    let reserved=active_reservations(&s.asr_base,2,FP16_ASR_MIB)?
                        .saturating_add(active_reservations(lane,3,RENDER_MIB)?);
                    fits_reservation(local_memory(s.rdev),reserved,RENDER_MIB,1024)
                }else{true};
                if allowed>0 && memory_ok {
                    // Count all existing lanes, including old high-index leases
                    // after a live concurrency reduction. Do not preempt them.
                    let mut busy=0usize;
                    let mut free=None;
                    for index in 0..3 {
                        let gpu=open_lock(&render_lane_path(lane,index))?;
                        if try_lock(&gpu)? {
                            if index<allowed && free.is_none(){free=Some(gpu);}
                        }else{busy+=1;}
                    }
                    if busy<allowed {
                        if let Some(gpu)=free{
                            let gpu=if shared.is_some(){reserve_lane(gpu,RENDER_MIB)?}else{gpu};
                            drop(ticket);return Ok(gpu);
                        }
                    }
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
    let rdev=meta.rdev();
    let base=format!("drm-{rdev}-{}",Lane::Render.name());
    let dir=root.join(".hardware-admission-v1");
    tokio::fs::create_dir_all(&dir).await?;
    let shared=SharedAdmission{
        selector:dir.join(format!("drm-{rdev}-admission.lock")),
        asr_base:dir.join(format!("drm-{rdev}-asr.lock")),
        rdev,
    };
    acquire_named_render(root,&base,estimate,capacity,Some(shared)).await
}
pub(crate) async fn acquire_nvenc_render(root:&Path,uuid:&str,estimate:f64,capacity:usize)->AppResult<File>{
    if !uuid.starts_with("GPU-") || uuid.len()>64 || !uuid[4..].bytes().all(|b| b.is_ascii_hexdigit()||b==b'-'){
        return Err(AppError::Invalid("invalid NVIDIA hardware identity".into()));
    }
    acquire_named_render(root,&format!("nvidia-{uuid}-render"),estimate,capacity,None).await
}
async fn acquire_named_render(root:&Path,base:&str,estimate:f64,capacity:usize,shared:Option<SharedAdmission>)->AppResult<File>{
    let dir=root.join(".hardware-admission-v1");
    tokio::fs::create_dir_all(&dir).await?;
    queued_render_inner(&dir.join(format!("{base}-queue")), &dir.join(format!("{base}.lock")),estimate,capacity.clamp(1,3),shared).await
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
    #[test]
    fn i915_memory_budget_uses_bytes_and_falls_back_safely() {
        let raw = "system-ttm: total:0x1000 bytes\nlocal0:   use_type: 1\n  size: 1558528\n  usage: 5509816320\ndefault_page_size: 64KiB\n";
        let sample = parse_i915_local_memory(raw, 4096);
        assert_eq!(sample, Some((6383730688, 5509816320)));
        assert!(has_headroom(sample, 512));
        assert!(!has_headroom(sample, 1024));
        assert!(has_headroom(None, 1024));
        let idle=Some((6383730688,862535680));
        assert!(fits_reservation(idle,INT8_ASR_MIB,INT8_ASR_MIB,512));
        assert!(fits_reservation(idle,INT8_ASR_MIB,RENDER_MIB,1024));
        assert!(!fits_reservation(idle,FP16_ASR_MIB,RENDER_MIB,1024));
        assert!(!fits_reservation(idle,2*INT8_ASR_MIB,RENDER_MIB,1024));
        assert_eq!(parse_memory_sample("6383730688 5509816320\n"), sample);
        assert!(parse_memory_sample("10 11").is_none());
        assert!(parse_memory_sample("10 2 3").is_none());
        assert!(parse_i915_local_memory("local0:\n  size: 1\n  usage: 5000",4096).is_none());
    }
    #[tokio::test]
    async fn asr_admission_expands_when_render_idle_and_contracts_when_render_busy(){
        let root=tempfile::tempdir().unwrap();
        let render=root.path().join("drm-7-render.lock");
        let active_render=lock_file(&render).await.unwrap();
        let a=acquire_asr_budget(root.path(),7).await.unwrap();
        assert!(tokio::time::timeout(Duration::from_millis(80),acquire_asr_budget(root.path(),7)).await.is_err());
        drop(active_render);
        let b=tokio::time::timeout(Duration::from_secs(1),acquire_asr_budget(root.path(),7)).await.unwrap().unwrap();
        assert!(tokio::time::timeout(Duration::from_millis(80),acquire_asr_budget(root.path(),7)).await.is_err());
        drop((a,b));
    }
    #[tokio::test]
    async fn waiting_asr_prevents_refill_of_extra_render_lanes() {
        let root=tempfile::tempdir().unwrap();
        let dir=root.path();
        let rdev=19;
        let shared=SharedAdmission{selector:dir.join("drm-19-admission.lock"),asr_base:dir.join("drm-19-asr.lock"),rdev};
        let queue=dir.join("drm-19-render-queue");
        let lane=dir.join("drm-19-render.lock");
        let r1=queued_render_inner(&queue,&lane,10.,3,Some(shared.clone())).await.unwrap();
        let r2=queued_render_inner(&queue,&lane,10.,3,Some(shared.clone())).await.unwrap();
        let path=dir.to_path_buf();
        let waiter=tokio::spawn(async move {acquire_asr_budget(&path,rdev).await.unwrap()});
        tokio::time::sleep(Duration::from_millis(350)).await;
        assert!(has_waiters(&dir.join("drm-19-asr-queue")).unwrap());
        drop(r2);
        let asr=tokio::time::timeout(Duration::from_secs(2),waiter).await.unwrap().unwrap();
        assert!(tokio::time::timeout(Duration::from_millis(80),queued_render_inner(&queue,&lane,10.,3,Some(shared.clone()))).await.is_err());
        drop((r1,asr));
    }
    #[tokio::test]
    async fn render_budget_yields_to_two_asr_lanes(){
        let root=tempfile::tempdir().unwrap();
        let dir=root.path();
        let asr_a=acquire_asr_budget(dir,9).await.unwrap();
        let asr_b=acquire_asr_budget(dir,9).await.unwrap();
        let shared=SharedAdmission{selector:dir.join("drm-9-admission.lock"),asr_base:dir.join("drm-9-asr.lock"),rdev:9};
        let queue=dir.join("render-queue");
        let lane=dir.join("drm-9-render.lock");
        assert!(tokio::time::timeout(Duration::from_millis(80),queued_render_inner(&queue,&lane,10.,3,Some(shared.clone()))).await.is_err());
        drop(asr_a);
        let r1=tokio::time::timeout(Duration::from_secs(1),queued_render_inner(&queue,&lane,10.,3,Some(shared.clone()))).await.unwrap().unwrap();
        assert!(tokio::time::timeout(Duration::from_millis(80),queued_render_inner(&queue,&lane,10.,3,Some(shared.clone()))).await.is_err());
        drop(asr_b);
        let r2=tokio::time::timeout(Duration::from_secs(1),queued_render_inner(&queue,&lane,10.,3,Some(shared.clone()))).await.unwrap().unwrap();
        let r3=tokio::time::timeout(Duration::from_secs(1),queued_render_inner(&queue,&lane,10.,3,Some(shared))).await.unwrap().unwrap();
        drop((r1,r2,r3));
    }
}
