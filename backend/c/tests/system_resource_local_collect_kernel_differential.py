#!/usr/bin/env python3
"""Actual trusted local FD acquisition, source-extracted pure Rust DTO
oracle with synthetic read bytes. C --wrap=read never forwards to read.
Fresh proc is not metric-isolated; never read host-global metric content.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_kernel_collect_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
CORE=SRC[SRC.index("fn parse_meminfo("):SRC.index("async fn read_trim(")]
# Old v1 lookup intentionally excluded from the kernel opt-in until its
# controller mount mapping is qualified. Keep original v2 quota and clamp.
start=CORE.index('    let quota = if let Ok(v)')
end=CORE.index('    let quota = if quota.is_some()',start)
quota=CORE[start:end].replace('if let Ok(v) = fs::read_to_string("/sys/fs/cgroup/cpu.max").await','if let Some(v) = cpu_max')
assert "fs::" not in quota
clamp=CORE[CORE.index("    match quota {",end):CORE.index("\n}",CORE.index("    match quota {",end))]
load=SRC[SRC.index('    let load = fs::read_to_string("/proc/loadavg")'):SRC.index('    let cores = cpu_cores().await;')]
load=load.replace('fs::read_to_string("/proc/loadavg")\n        .await\n        .ok()', 'Some("0.25 1.25 2.5 1/2 3\\n".to_string())')
assert "fs::" not in load
ORACLE=r'''
#![allow(dead_code)]
use serde_json::{Value,json};
use std::{collections::HashMap,time::Duration};
use tokio::fs;
''' + CORE + r'''
fn core_fixture(cores:usize,cpu_max:Option<&str>)->usize{
''' + quota + clamp + r'''
}
fn main(){
    let args:Vec<String>=std::env::args().collect();
    let mask=args[1].parse::<u32>().unwrap();
    let unlimited=args[2]=="1";
    let cpu=cpu_percent(cpu_snapshot("cpu 10 0 10 80 0 0 0 0 0 0\n").unwrap(),
                        cpu_snapshot("cpu 40 0 30 130 0 0 0 0 0 0\n").unwrap());
    let mem=parse_meminfo("MemTotal: 1024 kB\nMemAvailable: 512 kB\n")
       .map(|(t,u,a)|mem_view(t,u,a)).unwrap_or(mem_view(0,0,0));
''' + load + r'''
    let memory_max=(mask&1!=0).then_some(if unlimited{"max\n"}else{"1048576\n"});
    let memory_current=(mask&2!=0).then_some("524288\n");
    let cpu_max=(mask&4!=0).then_some(if unlimited{"max 100000\n"}else{"200000 100000\n"});
    let cg=memory_max.zip(memory_current).and_then(|(max,current)|cgroup_view(max,current,false));
    let cores=core_fixture(8,cpu_max);
    println!("{}",json!({"cpu":{"percent":cpu,"cores":cores,"load_average":load},
       "memory":mem,"cgroup_memory":cg,"disks":[null,null]}));
}
'''
def main():
    serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    tokio=Path(os.environ["VIDEOROLL_TOKIO_RLIB"]).resolve()
    assert serde.is_file() and tokio.is_file()
    mnt=os.readlink("/proc/self/ns/mnt");pid=os.readlink("/proc/self/ns/pid")
    with tempfile.TemporaryDirectory(prefix="vr-resource-kernel-collect-oracle-") as td:
        root=Path(td);source=root/"oracle.rs";source.write_text(ORACLE);rust=root/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={serde}",
            "--extern",f"tokio={tokio}","-L",f"dependency={serde.parent}","-L",f"dependency={tokio.parent}","-o",str(rust)],check=True)
        out=subprocess.check_output(["unshare","--user","--map-root-user","--mount","--propagation","private",
            "--pid","--fork","--mount-proc",str(C),mnt,pid],timeout=20)
        count=0
        for line in out.decode().splitlines():
            if line.startswith("VIEW "):
                _,mask,unlimited,payload=line.split(" ",3)
                expected=json.loads(subprocess.check_output([str(rust),mask,unlimited],timeout=5))
                actual=json.loads(payload)
                assert actual==expected,(actual,expected)
                count+=1
            else:print(line,flush=True)
        assert count in (1,3),count
        print(f"PASS {count} exact original Rust pure DTO vs actual guarded-FD C path using synthetic wrapped read bytes; no host telemetry",flush=True)
    assert os.readlink("/proc/self/ns/mnt")==mnt and os.readlink("/proc/self/ns/pid")==pid
if __name__=="__main__":main()
