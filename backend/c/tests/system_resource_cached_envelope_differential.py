#!/usr/bin/env python3
"""Actual Rust source pure projections and TTL decisions vs owned full C
envelope/cache, with only synthetic inputs and clocks. No real files,
proc/GPU, external command, DB, HTTP or WebSocket.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import system_resource_cache_differential as ttl

REPO=ttl.REPO
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_cached_envelope_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
CORE=SRC[SRC.index("fn parse_meminfo("):SRC.index("async fn cgroup_memory(")]+SRC[SRC.index("fn cpu_snapshot("):SRC.index("async fn cpu_sample(")]
NV_ROWS=SRC[SRC.index("fn nvidia_rows("):SRC.index("// Driver interrogation")]
NV_BODY=SRC[SRC.index("    let Some(gpu)=gpu else{",SRC.index("async fn nvidia_sample(")):SRC.index("async fn disk_sample(")]
OLD_COMMAND='let command=fs::read(format!("/proc/{pid}/cmdline")).await.unwrap_or_default();'
assert OLD_COMMAND in NV_BODY
NV_BODY=NV_BODY.replace(OLD_COMMAND,'let command=if pid==1{b"synthetic CUDA_ASR".to_vec()}else{Vec::new()};')
NV_BODY=NV_BODY.replace("Instant::now()","now").replace("chrono::Utc::now()","stamp")
DISK=SRC[SRC.index("async fn disk_sample("):SRC.index("async fn cuda_readiness(")]
DISK=DISK.replace("async fn disk_sample(path: &Path)","fn disk_sample(path: &Path,raw:Option<&str>)")
DISK=DISK.replace('let Some(raw)=host_command("df",&["-Pk","--",path]).await else{return Value::Null};','let Some(raw)=raw else{return Value::Null};')
GPU=SRC[SRC.index("async fn gpu_sample("):SRC.index("    if fs::metadata(device)",SRC.index("async fn gpu_sample("))]
GPU=GPU.replace("async fn gpu_sample","fn gpu_sample")+'    panic!("only invalid synthetic device keys in this oracle");\n}\n'
LOAD=SRC[SRC.index('    let load = fs::read_to_string("/proc/loadavg")'):SRC.index('    let cores = cpu_cores().await;')]
LOAD=LOAD.replace('fs::read_to_string("/proc/loadavg")\n        .await\n        .ok()','Some("0.25 1.25 2.5 1/2 3\\n".to_owned())')
start=SRC.index("    Ok(json!({",SRC.index("async fn sample_uncached("))
FULL_DTO=SRC[start:SRC.index("\n}",start)+2]
FULL_DTO=FULL_DTO.replace("chrono::Utc::now().to_rfc3339()","stamp")
FULL_DTO=FULL_DTO.replace("cgroup_memory().await","cg").replace("cuda_readiness().await","readiness")
assert all("fs::" not in part and "host_command(" not in part for part in (NV_BODY,DISK,GPU,LOAD,FULL_DTO))
ORACLE=r'''
#![allow(unused_variables)]
use serde_json::{Value,json};
use std::{collections::HashMap,path::Path,time::Duration};
type AppResult<T>=Result<T,()>;
''' + CORE + NV_ROWS + DISK + GPU + r'''
fn nvidia(cache:&mut Option<(u64,Value)>,calls:&mut u64,now:u64,unavailable:bool)->Value{
''' + ttl.NV + r'''
 *calls+=1;let n=*calls;
 let stamp=format!("2026-12-24T00:{n:02}:00Z");
 let gpu=(!unavailable).then(||format!("0, Synthetic GPU {n}, 32768, {n}, 24576, 57, 65, 111.2\n"));
 let procs=Some("1, 32\n2, 64\n".to_owned());
''' + NV_BODY + r'''
fn full_dto(device:Option<&str>,nvidia:Value,n:u64)->AppResult<Value>{
 let stamp=format!("2026-12-24T00:{n:02}:00+00:00");
 let cpu=cpu_percent(cpu_snapshot("cpu 10 0 10 80 0 0 0 0 0 0\n").unwrap(),
   cpu_snapshot("cpu 40 0 30 130 0 0 0 0 0 0\n").unwrap());
 let mem=parse_meminfo("MemTotal: 1024 kB\nMemAvailable: 512 kB\n")
   .map(|(t,u,a)|mem_view(t,u,a)).unwrap_or(mem_view(0,0,0));
''' + LOAD + r'''
 let cores=8;
 let cg=cgroup_view("1048576","524288",false);
 let gpu=device.map(gpu_sample).unwrap_or(Value::Null);
 let root_disk=disk_sample(Path::new("/"),Some("Filesystem 1024-blocks Used Available Capacity Mounted on\nsynthetic 1024 512 500 51% /\n"));
 let media_disk=disk_sample(Path::new("/synthetic media"),None);
 let readiness=json!({"ready":true,"sampled_at_unix":1000});
''' + FULL_DTO + r'''
fn sample(cache:&mut Option<(u64,Option<String>,Value)>,nv:&mut Option<(u64,Value)>,nc:&mut u64,fc:&mut u64,
 now:u64,device:Option<String>,unavailable:bool)->AppResult<Value>{
''' + ttl.FULL.replace("return value.clone()","return Ok(value.clone())") + r'''
 let n=nvidia(nv,nc,now,unavailable);*fc+=1;
 let value=full_dto(device.as_deref(),n,*fc)?;
 *cache=Some((now,device,value.clone()));Ok(value)
}
fn main(){
 let(mut cache,mut nv,mut nc,mut fc)=(None,None,0,0);
 for (now,key,null) in [
 (0,None,false),(2999,None,false),(3000,None,false),(3001,Some(""),false),(3001,Some(""),false),(3001,None,false),
 (9999,Some("D128"),false),(10000,Some("D128"),false),(10000,Some("D129"),false),(20000,Some("D129"),true),
 (20001,Some("D128"),true),(23001,Some("D128"),true),(23001,Some("D128"),true),(29999,Some("X"),false),(30000,Some("Y"),false)
 ]{
  println!("{}",sample(&mut cache,&mut nv,&mut nc,&mut fc,now,key.map(str::to_owned),null).unwrap());
 }
}
'''
assert "fs::" not in ORACLE and "host_command(" not in ORACLE and ".await" not in ORACLE

def values(exe,*args):
    return [json.loads(row) for row in subprocess.check_output([str(exe),*args],timeout=20).splitlines()]

def main():
    subprocess.run([str(C)],check=True,timeout=20)
    serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-resource-cached-envelope-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"--extern",f"serde_json={serde}",
            "-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
        expected=values(rust);actual=values(C,"sequence")
        assert len(actual)==15 and actual==expected,(actual,expected)
        # Same full expires while independent NVIDIA object timestamp held;
        # after NV expiry refresh only on a full miss. Null cached too.
        assert actual[0]==actual[1]
        assert actual[2]["sampled_at"]!=actual[0]["sampled_at"] and actual[2]["nvidia_gpu"]==actual[0]["nvidia_gpu"]
        assert actual[6]==actual[7] and actual[8]["nvidia_gpu"]!=actual[7]["nvidia_gpu"]
        assert all(row["nvidia_gpu"] is None for row in actual[9:14])
        assert actual[14]["nvidia_gpu"] is not None
    print("PASS 15 exact original Rust source-derived complete DTO/cache TTL values, independent NVIDIA timestamp/null reuse; pure synthetic")
if __name__=="__main__":main()
