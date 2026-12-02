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
