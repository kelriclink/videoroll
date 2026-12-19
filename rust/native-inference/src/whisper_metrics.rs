//! Optional stable C ABI bridge. The library owns every C++ object; Rust
//! copies results before freeing them. Never let C++ exceptions cross FFI.
use anyhow::{Context, Result, anyhow, ensure};
use libloading::Library;
use std::{ffi::{CStr,CString,c_char,c_void},path::Path,ptr::NonNull};

type Create=unsafe extern "C" fn(*const c_char,*const c_char,*const c_char,*mut c_char,usize)->*mut c_void;
type Destroy=unsafe extern "C" fn(*mut c_void);
type Generate=unsafe extern "C" fn(*mut c_void,*const f32,usize,*const c_char,*const c_char,*mut c_char,usize)->*mut c_void;
type Count=unsafe extern "C" fn(*const c_void)->usize;
type Chunk=unsafe extern "C" fn(*const c_void,usize,*mut f32,*mut f32,*mut *const c_char)->i32;
type Text=unsafe extern "C" fn(*const c_void)->*const c_char;
type Metrics=unsafe extern "C" fn(*const c_void,*mut f64,usize)->i32;
struct Api{
    _library:Library,
    destroy:Destroy, generate:Generate, free_result:Destroy,
    count:Count,chunk:Chunk,text:Text,metrics:Metrics,
}
pub struct Pipeline{api:Api,ptr:NonNull<c_void>}
pub struct Output{pub chunks:Vec<(f32,f32,String)>,pub text:String,pub metrics:[f64;8]}
struct OwnedResult<'a>{api:&'a Api,ptr:NonNull<c_void>}
impl Drop for OwnedResult<'_>{fn drop(&mut self){unsafe{(self.api.free_result)(self.ptr.as_ptr())}}}
impl Drop for Pipeline{fn drop(&mut self){unsafe{(self.api.destroy)(self.ptr.as_ptr())}}}
fn owned_string(ptr:*const c_char)->Result<String>{
    ensure!(!ptr.is_null(),"metrics bridge returned null string");
    Ok(unsafe{CStr::from_ptr(ptr)}.to_str()?.to_owned())
}
fn error(buf:&[c_char;1024])->anyhow::Error{
    anyhow!("OpenVINO metrics bridge: {}",unsafe{CStr::from_ptr(buf.as_ptr())}.to_string_lossy())
}
impl Pipeline{
    pub fn new(path:&Path,model:&str,device:&str,cache:Option<&str>)->Result<Self>{
        ensure!(path.is_absolute()&&path.is_file(),"invalid metrics bridge path");
        let library=unsafe{Library::new(path)}?;
        unsafe{
            let version=*library.get::<unsafe extern "C" fn()->u32>(b"vr_whisper_abi\0")?;
            ensure!(version()==1,"unsupported metrics bridge ABI");
            let create=*library.get::<Create>(b"vr_whisper_create\0")?;
            let api=Api{
                destroy:*library.get(b"vr_whisper_destroy\0")?,
                generate:*library.get(b"vr_whisper_generate\0")?,
                free_result:*library.get(b"vr_whisper_result_destroy\0")?,
                count:*library.get(b"vr_whisper_chunks\0")?,
                chunk:*library.get(b"vr_whisper_chunk\0")?,
                text:*library.get(b"vr_whisper_text\0")?,
                metrics:*library.get(b"vr_whisper_metrics\0")?,
                _library:library,
            };
            let m=CString::new(model)?;let d=CString::new(device)?;let c=CString::new(cache.unwrap_or(""))?;
            let mut err=[0 as c_char;1024];
            let ptr=NonNull::new(create(m.as_ptr(),d.as_ptr(),c.as_ptr(),err.as_mut_ptr(),err.len()))
                .ok_or_else(||error(&err))?;
            Ok(Self{api,ptr})
        }
    }
    pub fn generate(&mut self,audio:&[f32],config:&Path,language:Option<&str>)->Result<Output>{
        let cfg=CString::new(config.to_str().context("config path")?)?;
        let lang=CString::new(language.unwrap_or(""))?;
        let mut err=[0 as c_char;1024];
        let ptr=NonNull::new(unsafe{(self.api.generate)(self.ptr.as_ptr(),audio.as_ptr(),audio.len(),cfg.as_ptr(),lang.as_ptr(),err.as_mut_ptr(),err.len())})
            .ok_or_else(||error(&err))?;
        let result=OwnedResult{api:&self.api,ptr};
        let p=result.ptr.as_ptr();
        let mut chunks=Vec::new();let mut metrics=[0.;8];
        unsafe{
            let count=(self.api.count)(p);
            ensure!(count<=20000,"metrics bridge chunk limit");
            for i in 0..count{
                let(mut start,mut end,mut text)=(0.,0.,std::ptr::null());
                ensure!((self.api.chunk)(p,i,&mut start,&mut end,&mut text)==1,"metrics bridge chunk unavailable");
                chunks.push((start,end,owned_string(text)?));
            }
            ensure!((self.api.metrics)(p,metrics.as_mut_ptr(),metrics.len())==1,"metrics unavailable");
            ensure!(metrics.iter().all(|x|x.is_finite()&&*x>=0.),"invalid metrics");
            Ok(Output{chunks,text:owned_string((self.api.text)(p))?,metrics})
        }
    }
}
