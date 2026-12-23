#!/usr/bin/env python3
"""Native bounded local collector real current source CPU/mem/cgroup
comparison, private synthetic mount only. inotify coordinates dynamic
CPU fixture update after first read for actual original 50ms sampler.
No real host proc data/disk/GPU/DB/route.
"""
import ctypes,json,os,select,shutil,subprocess,sys,tempfile
from pathlib import Path
from system_resource_local_differential import CORE,MEM,LOAD,REPO
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_collect_test"
ORACLE=r'''
use serde_json::{Value,json};
use std::{collections::HashMap,time::Duration};
use tokio::fs;
''' + CORE + r'''
async fn run(){
 let cpu=cpu_sample().await;
''' + MEM + LOAD + r'''
 let base=std::thread::available_parallelism().map(|n|n.get()).unwrap_or(0);
 let cores=cpu_cores().await;
 println!("{}",json!({"base":base,"view":{"cpu":{"percent":cpu,"cores":cores,"load_average":load},
 "memory":mem,"cgroup_memory":cgroup_memory().await,"disks":[null,null]}}));
}
fn main(){tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap().block_on(run());}
'''
A=b"cpu 10 1 3 80 6 0 0 0 2 0\n"
B=b"cpu 30 1 3 90 6 0 0 0 2 0\n"
DEFAULT={
"proc/stat":A,"proc/meminfo":b"MemTotal: 8192 kB\nMemAvailable: 2048 kB\n","proc/loadavg":b"0.25 0.50 0.75 1/20 123\n",
"cg/memory.max":b"1000\n","cg/memory.current":b"250\n","cg/cpu.max":b"100000 100000\n",
}
CASES=[
 ({},False),({},True),
 ({"proc/stat":b"cpu malformed","proc/meminfo":b"MemTotal: 12 kB\nMemAvailable: 14 kB","proc/loadavg":b"1 2","cg/memory.max":b"max","cg/memory/memory.limit_in_bytes":b"1024","cg/memory/memory.usage_in_bytes":b"2048","cg/cpu.max":b"max 100000","cg/cpu/cpu.cfs_quota_us":b"50000","cg/cpu/cpu.cfs_period_us":b"100000"},False),
 ({"proc/stat":b"cpu 1 2 3 4\xff","proc/meminfo":b"MemTotal: 4 kB\nMemAvailable: 2\xff","cg/memory.current":b"-1","cg/memory/memory.limit_in_bytes":b"1152921504606846976","cg/memory/memory.usage_in_bytes":b"10"},False),
 ({"proc/stat":b"cpu 18446744073709551615 1 2 3","proc/meminfo":b"MemTotal: 18446744073709551615\nMemAvailable: 0","proc/loadavg":b"NaN inf -inf","cg/cpu.max":b"0 100000"},False),
]
def make(root,changes):
    (root/"proc").mkdir();(root/"cg").mkdir();(root/".vr_local_fixture").write_text("synthetic-only")
    (root/"cg/.vr_local_mount").write_text("synthetic-only")
    for key,value in dict(DEFAULT,**changes).items():
        p=root/key;p.parent.mkdir(parents=True,exist_ok=True);p.write_bytes(value)
def run_dynamic(args,path):
    assert len(A)==len(B)
    path.write_bytes(A)
    libc=ctypes.CDLL(None,use_errno=True)
    fd=libc.inotify_init1(os.O_CLOEXEC|os.O_NONBLOCK)
    assert fd>=0
    try:
        assert libc.inotify_add_watch(fd,os.fsencode(path),1)>=0 # IN_ACCESS
        p=subprocess.Popen(args,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        try:
            readable,_,_=select.select([fd],[],[],2)
            assert readable,"actual first fixture read not observed"
            os.read(fd,4096)
            # Same-size update: no growth/partial read after first snapshot.
            with path.open("r+b",buffering=0) as f:f.write(B)
            out,err=p.communicate(timeout=5)
            assert p.returncode==0,err.decode(errors="replace")
            return json.loads(out)
        finally:
            if p.poll() is None:p.kill();p.wait()
    finally:os.close(fd)
def inside(root,rust,c,dynamic,host):
    assert os.readlink("/proc/self/ns/mnt")!=host
    for p,target in (("proc/stat","/proc/stat"),("proc/meminfo","/proc/meminfo"),("proc/loadavg","/proc/loadavg"),("cg","/sys/fs/cgroup")):
        subprocess.run(["/usr/bin/mount","--bind",str(root/p),target],check=True)
    assert Path("/sys/fs/cgroup/.vr_local_mount").read_text()=="synthetic-only"
    assert Path("/proc/stat").read_bytes()==(root/"proc/stat").read_bytes()
    oracle=[str(rust)]
    a=run_dynamic(oracle,root/"proc/stat") if dynamic else json.loads(subprocess.check_output(oracle))
    args=[str(c),str(root),str(a["base"]),"1000","normal"]
    b=run_dynamic(args,root/"proc/stat") if dynamic else json.loads(subprocess.check_output(args))
    assert b["result"]==0 and b["view"]==a["view"],(a,b)
    if dynamic:
        assert b["view"]["cpu"]["percent"] is not None and b["cpu_second"] and 45<=b["elapsed"]<500,b
    if not dynamic and (root/"proc/stat").read_bytes()!=A:
        assert not b["cpu_second"],b
def safety(root,c):
    fixture=root/"security";fixture.mkdir();make(fixture,{})
    args=[str(c),str(fixture),"8","1000","normal"]
    def call(mode="normal",timeout="1000"):
        return json.loads(subprocess.check_output([*args[:3],timeout,mode]))
    assert call("pre-cancel")["result"]==2
    r=call("cancel");assert r["result"]==2 and r["elapsed"]<100,r
    r=call("normal","10");assert r["result"]==3 and r["elapsed"]<100,r
    r=call("normal","0");assert r["result"]==3,r
    # Only synthetic sentinel files, never actual host paths.
    sentinel=fixture/"sentinel";sentinel.write_bytes(A)
    statfile=fixture/"proc/stat";statfile.unlink();statfile.symlink_to(sentinel)
    assert not call()["cpu_second"]
    statfile.unlink();os.mkfifo(statfile)
    assert not call()["cpu_second"] # O_NONBLOCK + fstat rejects FIFO
    statfile.unlink();statfile.write_bytes(A+b" "*(512*1024+1-len(A)))
    assert not call()["cpu_second"] # no truncate/partial parse
    statfile.write_bytes(A)
    memfile=fixture/"proc/meminfo";memfile.unlink();memfile.symlink_to(sentinel)
    assert call()["view"]["memory"]["total_bytes"]==0
    memfile.unlink();memfile.write_bytes(DEFAULT["proc/meminfo"])
    (fixture/"cg/memory.max").write_bytes(b"max")
    outside=fixture/"outside";outside.mkdir();(outside/"memory.limit_in_bytes").write_text("1000");(outside/"memory.usage_in_bytes").write_text("100")
    (fixture/"cg/memory").symlink_to(outside,target_is_directory=True)
    assert call()["view"]["cgroup_memory"] is None # no v1 parent symlink
    (fixture/"cg/memory").unlink()
    (fixture/"cg/memory.max").write_bytes(b"1000"+b" "*(4097-4))
    assert call()["view"]["cgroup_memory"] is None # cap+1 rejects prefix
    # Original Rust v2 success (including zero quota pair) skips v1 reads.
    for name,value in (("memory.max","1000"),("memory.current","250"),("cpu.max","0 100000")):
        (fixture/"cg"/name).write_text(value)
    for name,value in (("memory/memory.limit_in_bytes","111"),("memory/memory.usage_in_bytes","1"),("cpu/cpu.cfs_quota_us","1"),("cpu/cpu.cfs_period_us","100")):
        target=fixture/"cg"/name;target.parent.mkdir(exist_ok=True);target.write_text(value)
    r=call();assert not r["v1_mem"] and not r["v1_cpu"] and r["view"]["cpu"]["cores"]==8
    shutil.rmtree(fixture/"cg")
    assert call()["view"]["cgroup_memory"] is None
    shutil.rmtree(fixture/"proc")
    r=call();assert r["view"]["cpu"]["percent"] is None and r["view"]["memory"]["total_bytes"]==0

def main():
    libs=[Path(os.environ[k]).resolve() for k in ("VIDEOROLL_SERDE_JSON_RLIB","VIDEOROLL_TOKIO_RLIB")]
    assert all(x.is_file() for x in libs)
    with tempfile.TemporaryDirectory(prefix="vr-local-collect-",dir="/tmp") as td:
        top=Path(td);src=top/"oracle.rs";src.write_text(ORACLE);rust=top/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"--extern",f"serde_json={libs[0]}","--extern",f"tokio={libs[1]}","-L",f"dependency={libs[0].parent}","-o",str(rust)],check=True)
        host=os.readlink("/proc/self/ns/mnt")
        for i,(changes,dynamic) in enumerate(CASES):
            root=top/f"case{i}";root.mkdir();make(root,changes)
            subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private",sys.executable,str(Path(__file__).resolve()),"--inside",str(root),str(rust),str(C),"1" if dynamic else "0",host],check=True)
        safety(top,C)
    print(f"PASS {len(CASES)} actual original Rust/C mounted local collector including dynamic CPU; cancel/deadline/nofollow/FIFO/overflow guard")
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5]=="1",sys.argv[6])
    else:main()
