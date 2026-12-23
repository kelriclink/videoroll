#!/usr/bin/env python3
"""Source-derived original Rust TTL/cache-key decision oracle using fake
monotonic time and opaque tokens. Concurrency/lifetime separately tested
by real C worker fixtures. No actual sample/GPU/HTTP/WS.
"""
import os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_cache_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
nv_start=SRC.index("    if let Some((time,value))=cache.as_ref(){",SRC.index("async fn nvidia_sample()"))
nv_end=SRC.index("    let (gpu,procs)=",nv_start)
full_start=SRC.index("    if let Some((time, key, value)) = cache.as_ref() {",SRC.index("pub async fn sample("))
full_end=SRC.index("    let value = sample_uncached",full_start)
# Preserve source TTL/key decisions, replace only elapsed wall time by
# deterministic monotonic ticks and return type by synthetic token.
NV=SRC[nv_start:nv_end].replace("time.elapsed()","Duration::from_millis(now-*time)")
FULL=SRC[full_start:full_end].replace("time.elapsed()","Duration::from_millis(now-*time)").replace("return Ok(value.clone())","return value.clone()")
ORACLE=r'''
use std::time::Duration;
type Nv=(u64,bool);
type Full=(u64,Nv);
fn nvidia(cache:&mut Option<(u64,Nv)>,calls:&mut u64,now:u64,null:bool)->Nv{
''' + NV + r'''
 *calls+=1;let value=(*calls,null);*cache=Some((now,value));value
}
fn sample(cache:&mut Option<(u64,Option<String>,Full)>,nv:&mut Option<(u64,Nv)>,nc:&mut u64,fc:&mut u64,
 now:u64,device:Option<String>,null:bool)->Full{
''' + FULL + r'''
 let n=nvidia(nv,nc,now,null);*fc+=1;let value=(*fc,n);*cache=Some((now,device,value));value
}
fn main(){
 let(mut cache,mut nv,mut nc,mut fc)=(None,None,0,0);
 for (now,key,null) in [
 (0,None,false),(2999,None,false),(3000,None,false),(3001,Some(""),false),(3001,Some(""),false),(3001,None,false),
 (9999,Some("D128"),false),(10000,Some("D128"),false),(10000,Some("D129"),false),(20000,Some("D129"),true),
 (20001,Some("D128"),true),(23001,Some("D128"),true),(23001,Some("D128"),true),(29999,Some("X"),false),(30000,Some("Y"),false)
 ]{
 let (token,(n,is_null))=sample(&mut cache,&mut nv,&mut nc,&mut fc,now,key.map(str::to_owned),null);
 println!("{} {} {}",token,n,i32::from(is_null));
 }
}
'''
def main():
    with tempfile.TemporaryDirectory(prefix="vr-resource-cache-oracle-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"-o",str(rust)],check=True)
        env={"PATH":os.environ["PATH"]}
        a=subprocess.check_output([str(rust)],env=env)
        b=subprocess.check_output([str(C),"sequence"],env=env)
        assert a==b,("TTL/token sequence mismatch",a,b)
    print("PASS 15 exact original Rust TTL/device-key/NVIDIA-null cache sequence tokens")
if __name__=="__main__":main()
