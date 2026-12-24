#!/usr/bin/env python3
"""Pure source-extracted Rust classifier vs C policy (no DB/network/model).
Typed reqwest/errno evidence is synthetic, not a transport mapping test.
"""
import itertools
import pathlib
import subprocess
import tempfile

repo = pathlib.Path(__file__).resolve().parents[3]
src = repo / "backend/c"
executor = (repo / "rust/src/executor.rs").read_text()
classify = executor[executor.index("fn infrastructure_reason("):
                    executor.index("#[cfg(test)]", executor.index("fn infrastructure_reason("))]
start = executor.index("let interruptible = matches!(")
gate = executor[start:executor.index(";", start) + 1].replace(
    "job.stage", "stage").replace("self.config.remote_renderer_enabled", "remote").replace(
    "self.config.worker_gateway.is_none()", "!gateway")
broker = (repo / "rust/src/asr_broker.rs").read_text()
admission = broker[broker.index("const ADMISSION_EXPIRED:"):].split(";", 1)[0] + ";"
messages = [
    "", "ASR GPU admission wait expired", "ASR GPU admission wait expired\0",
    "ASR GPU admission wait expired ", "cuda_gpu_not_ready", "cuda_gpu_not_ready\0",
    "nvidia-smi GPU memory query", "nvidia-smi GPU memory query failed",
    "nvidia-smi unavailable:", "GPU free VRAM is only 2", "GPU free VRAM is only",
    "resident startup lock busy", "resident startup lock busy \n",
    "YouDub resident process did not become responsive within 1800 seconds",
    "GPU phase admission probe", "GPU phase admission probe failed",
    "YouDub resident startup timeout", "YouDub resident startup timeout\0",
    "youdub_sqlite_busy", "local inference deadline exceeded",
    "cuda_inference_failed", "translation is not a JSON object",
    "HTTP 503", " HTTP 429", " HTTP 502", " HTTP 503", " HTTP 504",
    " HTTP 500", " HTTP 5030", "x\0 HTTP 503", "中文 HTTP 504",
    "invalid input: cuda_gpu_not_ready", "disk space unavailable",
    "upstream connection unavailable", "GPU not ready"
]
stages = ["Download", "Subtitle", "Render", "Dubbing", "Publish", "Cleanup"]
# Linux ENOSPC is obtained from the testing host (the Rust stub needs no libc crate).
import errno
c_driver = r'''
#include "videoroll/worker_policy.h"
#include <stdio.h>
#include <string.h>
int main(void) {
    unsigned st,kind,remote,gateway,conn,timeout,n;
    int err;
    while(scanf("%u %u %u %u %u %u %d %u",&st,&kind,&remote,&gateway,
                &conn,&timeout,&err,&n)==8) {
        char msg[1024];
        if(n>sizeof(msg)) return 2;
        for(unsigned i=0;i<n;i++) {
            unsigned b;
            if(scanf("%2x",&b)!=1) return 2;
            msg[i]=(char)(unsigned char)b;
        }
        vr_worker_fault f={(vr_worker_fault_kind)kind,msg,n,conn!=0,timeout!=0,err};
        const char *r=vr_worker_infrastructure_reason((vr_worker_policy_stage)st,&f);
        printf("%u|%s\n",(unsigned)vr_worker_interruptible((vr_worker_policy_stage)st,
                      remote!=0,gateway!=0),r?r:"-");
    }
    return feof(stdin)?0:2;
}
'''
rust = '''
#[derive(Clone, Copy, PartialEq)] enum Stage { Download, Subtitle, Render, Dubbing, Publish, Cleanup }
struct Up { connect: bool, timeout: bool }
impl Up { fn is_connect(&self)->bool{self.connect} fn is_timeout(&self)->bool{self.timeout} }
enum AppError { Other, Unavailable(String), Conflict(String), Upstream(Up), Io(std::io::Error) }
mod libc { pub const ENOSPC:i32 = ''' + str(errno.ENOSPC) + '''; }
mod asr_broker { pub(crate) ''' + admission + ''' }
''' + classify + '''
fn main() {
    use std::io::{self, BufRead};
    let stages=[Stage::Download,Stage::Subtitle,Stage::Render,Stage::Dubbing,Stage::Publish,Stage::Cleanup];
    for line in io::stdin().lock().lines() {
        let l=line.unwrap();
        let mut t=l.split_whitespace();
        let mut num=||t.next().unwrap().parse::<i32>().unwrap();
        let stage=stages[num() as usize];
        let kind=num(); let remote=num()!=0; let gateway=num()!=0;
        let connect=num()!=0; let timeout=num()!=0; let os=num(); let n=num() as usize;
        let mut b=Vec::new();
        for _ in 0..n { b.push(u8::from_str_radix(t.next().unwrap(),16).unwrap()); }
        let msg=String::from_utf8(b).unwrap();
        let err=match kind {1=>AppError::Unavailable(msg),2=>AppError::Conflict(msg),
             3=>AppError::Upstream(Up{connect,timeout}),4=>AppError::Io(
                 if os==0 {std::io::Error::other("no errno")} else {std::io::Error::from_raw_os_error(os)}),
             _=>AppError::Other};
        ''' + gate + '''
        println!("{}|{}",interruptible as u8,infrastructure_reason(stage,&err).unwrap_or("-"));
    }
}
'''
cases=[]
for st, kind, msg, remote, gateway in itertools.product(range(6),range(5),messages,range(2),range(2)):
    for conn,timeout,os in ([(0,0,0)] if kind not in (3,4) else
                           list(itertools.product(range(2),range(2),(0,errno.ENOSPC,errno.EIO)))):
        b=msg.encode()
        cases.append(f"{st} {kind} {remote} {gateway} {conn} {timeout} {os} {len(b)} " +
                     " ".join(f"{x:02x}" for x in b))
data="\n".join(cases)+"\n"
with tempfile.TemporaryDirectory(prefix="vr-worker-policy-") as tmp:
    t=pathlib.Path(tmp)
    (t/"driver.c").write_text(c_driver)
    (t/"oracle.rs").write_text(rust)
    subprocess.run(["cc","-std=c17","-Wall","-Wextra","-Werror","-Wpedantic",
                    "-Wconversion","-Wshadow","-Wstrict-prototypes","-I",str(src/"include"),
                    str(src/"src/services/worker_policy.c"),str(t/"driver.c"),"-o",str(t/"c")],check=True)
    subprocess.run(["rustc","--edition=2021",str(t/"oracle.rs"),"-o",str(t/"r")],check=True)
    results=[subprocess.run([str(t/x)],input=data,text=True,capture_output=True,check=True).stdout.splitlines()
             for x in ("r","c")]
    assert len(results[0])==len(results[1])==len(cases)
    for i,(a,b) in enumerate(zip(*results)):
        assert a==b,(cases[i],a,b)
    print(f"PASS {len(cases)} source-extracted Rust/C typed infrastructure and local interruptibility pairs")
