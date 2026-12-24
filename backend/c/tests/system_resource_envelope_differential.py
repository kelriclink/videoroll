#!/usr/bin/env python3
"""Test-only full resource envelope with original Rust sample_uncached.
Private mount/PID/user namespace, synthetic /proc/cgroup, fake df/NVIDIA,
synthetic Intel metadata/path and actual fake streaming PMU; fixed injected clock.
No real hardware, user cmdline, actual readiness, DB, API or WS.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_envelope_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
REALTIME=(REPO/"rust/src/realtime.rs").read_text()
CORE=SRC[SRC.index("fn parse_meminfo("):SRC.index("/// The first intel_gpu_top")]
PMU=SRC[SRC.index("async fn pmu_sample("):SRC.index("async fn gpu_sample(")]
# The private fixture is the only executable; keep original async parser,
# argv, limits, early return and kill/wait intact.
assert 'Command::new("/usr/bin/intel_gpu_top")' in PMU
PMU=PMU.replace('Command::new("/usr/bin/intel_gpu_top")','Command::new("./mounted/intel_gpu_top")')
GPU=SRC[SRC.index("async fn gpu_sample("):SRC.index("// Bounded, read-only host probes.")]
GPU=GPU.replace("fs::metadata(device)","fs::metadata(\"exists\")").replace('std::path::PathBuf::from(format!("/sys/class/drm/renderD{name}/device"))','std::path::PathBuf::from("sys")')
assert "/sys/class/drm" not in GPU and "metadata(device)" not in GPU
NVIDIA=SRC[SRC.index("async fn host_command("):SRC.index("async fn disk_sample(")]
ORIGINAL='let command=fs::read(format!("/proc/{pid}/cmdline")).await.unwrap_or_default();'
assert ORIGINAL in NVIDIA
NVIDIA=NVIDIA.replace(ORIGINAL,'let command=match pid{1=>b"synthetic CUDA_ASR".to_vec(),2=>b"synthetic demucs".to_vec(),3=>b"synthetic resident".to_vec(),_=>Vec::new()};')
NVIDIA=NVIDIA.replace('chrono::Utc::now()','"2026-12-23T06:00:00Z"')
DISK=SRC[SRC.index("async fn disk_sample("):SRC.index("async fn cuda_readiness(")]
CUDA=SRC[SRC.index("async fn cuda_readiness("):SRC.index("async fn sample_uncached(")]
CUDA=CUDA.replace('"/run/videoroll-gpu-readiness.json"','"readiness"').replace("chrono::Utc::now().timestamp()","1000i64")
SAMPLE=SRC[SRC.index("async fn sample_uncached("):SRC.index("// Shared by HTTP and WebSocket.")]
SAMPLE=SAMPLE.replace("chrono::Utc::now().to_rfc3339()",'"2026-12-23T06:00:00+00:00"')
s=REALTIME.index("&& !send(socket,json!({",REALTIME.index("_=resource_poll.tick()"))
EVENT=REALTIME[s+len("&& !send(socket,"):REALTIME.index(")).await",s)].replace("Uuid::new_v4()",'"00000000-0000-4000-8000-000000000001"')
assert EVENT.startswith("json!({") and EVENT.rstrip().endswith("}")
# Slice excludes both closing parentheses of json! and send; restore only json! close.
if not EVENT.endswith(")"):EVENT+=")"
ORACLE=r'''
#![allow(unused_variables)]
use serde_json::{Value,json};
use std::{collections::HashMap,path::Path,time::{Duration,Instant}};
use tokio::{fs,io::AsyncReadExt,sync::Mutex};
type AppResult<T>=Result<T,()>;
''' + CORE + PMU + GPU + NVIDIA + DISK + CUDA + SAMPLE + r'''
async fn run(){
 let args:Vec<String>=std::env::args().collect();
 let device=if args[1]=="N"{None}else{Some(&args[1][1..])};
 let base=std::thread::available_parallelism().map(|n|n.get()).unwrap_or(0);
 let data=sample_uncached(device,Path::new("/synthetic media;not-a-shell")).await.unwrap();
 let event=
''' + EVENT + r''';
 println!("{}",json!({"base":base,"http":data,"event":event}));
}
fn main(){tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap().block_on(run());}
'''
DEFAULT={
 "cpu_start":"cpu 10 1 3 80 6 0 0 0 2 0\n",
 "meminfo":"MemTotal: 8192 kB\nMemAvailable: 2048 kB\n",
 "loadavg":"0.25 0.50 0.75 1/20 123\n",
 "memory.max":"1000","memory.current":"250","cpu.max":"max 100000",
 "df_root":"Filesystem 1024-blocks Used Available Capacity Mounted on\nsynthetic 1024 512 500 51% /\n",
 "df_media":"Filesystem 1024-blocks Used Available Capacity Mounted on\nsynthetic 4096 1000 3000 25% /synthetic media\n",
 "gpu":"0, Synthetic V100, 32768, 8192, 24576, 57, 65, 111.2\n","procs":"1, 32\n2, 64\n3, 128\n42, 0\n",
 "readiness":'{"ready":true,"reason":"synthetic","sampled_at_unix":1000}',
 "exists":"1","vendor":"0x8086\n","pci":"0x1234\n","slot":"0000:00:02.0","driver":"i915",
 "pmu":'[{},{"engines":{"Video":{"unit":"%","busy":25.5},"Render":{"unit":"%","busy":60}},"clients":[{"pid":7,"secret":"synthetic-hidden"}]}]',
}
CASES=[
 ("N",{"gpu":None,"procs":None,"readiness":None}),
 ("V/dev/dri/renderDabc",{"readiness":'{"ready":true,"sampled_at_unix":699}'}),
 ("V/dev/dri/renderD128",{"exists":None}),
 ("V/dev/dri/renderD128",{"vendor":"0x10de","gpu":None}),
 ("V/dev/dri/renderD128",{}),
 ("N",{"leaf.cpu.max":"300000 100000","parent.cpu.max":"200000 100000"}),
 ("N",{"leaf.cpu.max":"max 100000","parent.cpu.max":"max 100000"}),
 ("N",{"membership":"2:cpu:/team/job\n","cpu.max":None,"v1.leaf.quota":"200000","v1.leaf.period":"100000"}),
 ("V/dev/dri/renderD129",{"vendor":"\u30000x8086\u3000","pci":" 0x0x1234 \n","driver":"xe","pmu":'[{},{"engines":{"Video":{"unit":"%","busy":0}}}]'}),
 ("V/dev/dri/renderD128",{"pci":None,"driver":None,"pmu":"[{},{}]","memory.max":"max","memory.limit":"100","memory.usage":"150","cpu.max":"max 100000","cpu.quota":"50000","cpu.period":"100000","readiness":'{"ready":true,"sampled_at_unix":1001,"extra":{"synthetic":1}}',"df_media":None}),
]
CG={"memory.max":"memory.max","memory.current":"memory.current","memory.limit":"memory/memory.limit_in_bytes","memory.usage":"memory/memory.usage_in_bytes",
    "cpu.max":"cpu.max","cpu.quota":"cpu/cpu.cfs_quota_us","cpu.period":"cpu/cpu.cfs_period_us"}
def write(path,value):
    if value is None:return
    path.parent.mkdir(parents=True,exist_ok=True);path.write_text(value)
def make(root,case):
    vals=dict(DEFAULT,**case);(root/".vr_envelope_fixture").write_text("synthetic-only")
    cg=root/"cg";cg.mkdir();(cg/".vr_envelope_mount").write_text("synthetic-only")
    for key,value in vals.items():
        write(root/key,value)
        if key in CG:write(cg/CG[key],value)
    # Build a wholly synthetic proc hierarchy; no host cmdline or cgroup.
    proc=root/"proc";(proc/"self/ns").mkdir(parents=True)
    for name,src in (("stat","cpu_start"),("meminfo","meminfo"),("loadavg","loadavg")):
        if (root/src).exists():os.link(root/src,proc/name)
    write(proc/"self/.vr_parallelism_fixture","synthetic-only")
    write(proc/"self/cgroup",vals.get("membership","0::/team/job\n"))
    write(cg/"team/job/cgroup.controllers","cpu")
    write(cg/"team/job/cpu.max",vals.get("leaf.cpu.max","200000 100000"))
    write(cg/"team/cpu.max",vals.get("parent.cpu.max","max 100000"))
    if "v1.leaf.quota" in vals:
        write(cg/"cpu/team/job/cpu.cfs_quota_us",vals["v1.leaf.quota"])
        write(cg/"cpu/team/job/cpu.cfs_period_us",vals["v1.leaf.period"])
    # Original native metadata calls run on synthetic directory/symlinks.
    slot=root/"slots"/vals["slot"];slot.mkdir(parents=True)
    (root/"sys").symlink_to(slot)
    write(slot/"vendor",vals["vendor"]);write(slot/"device",vals["pci"])
    if vals["driver"] is not None:
        target=root/"drivers"/vals["driver"];target.mkdir(parents=True)
        (slot/"driver").symlink_to(target)
    bindir=root/"bin";bindir.mkdir()
    (bindir/".vr_probe_fixture").write_text("synthetic-only")
    df=bindir/"df";df.write_text('''#!/bin/sh
[ "$LC_ALL" = C ] && [ "$#" = 3 ] && [ "$1" = -Pk ] && [ "$2" = -- ] || exit 99
case "$3" in
/) exec /usr/bin/cat df_root;;
"/synthetic media;not-a-shell") exec /usr/bin/cat df_media;;
*) exit 99;;
esac
''');df.chmod(0o700)
    nv=bindir/"nvidia-smi";nv.write_text('''#!/bin/sh
[ "$LC_ALL" = C ] && [ "$#" = 2 ] && [ "$2" = --format=csv,noheader,nounits ] || exit 99
case "$1" in
--query-gpu=index,name,memory.total,memory.used,memory.free,utilization.gpu,temperature.gpu,power.draw) exec /usr/bin/cat gpu;;
--query-compute-apps=pid,used_memory) exec /usr/bin/cat procs;;
*) exit 99;;
esac
''');nv.chmod(0o700)
    pmu=bindir/"intel_gpu_top";pmu.write_text('''#!/bin/sh
[ "$#" = 7 ] && [ "$1" = -J ] && [ "$2" = -s ] && [ "$3" = 200 ] && [ "$4" = -d ] && [ "$6" = -o ] && [ "$7" = - ] || exit 99
case "$5" in
drm:/dev/dri/renderD128|drm:/dev/dri/renderD129) exec /usr/bin/cat pmu;;
*) exit 99;;
esac
''');pmu.chmod(0o700)
def mount_synthetic(root,ns,pidns,netns=None):
    # Pin the private child only; never mutate host affinity.
    allowed=sorted(os.sched_getaffinity(0));assert allowed
    os.sched_setaffinity(0,allowed[:min(4,len(allowed))])
    for name,value in (("mnt",ns),("pid",pidns),("net",netns)):
        if value is not None:(root/"proc/self/ns"/name).symlink_to(value)
    mounted=root/"mounted";mounted.mkdir()
    for a,b in (("cg","/sys/fs/cgroup"),("bin",str(mounted)),("proc","/proc")):
        subprocess.run(["/usr/bin/mount","--bind",str(root/a),b],check=True)
    assert Path("/proc/self/.vr_parallelism_fixture").read_text()=="synthetic-only"
    assert not Path("/proc/self/cmdline").exists()
    assert Path("/proc/stat").read_text()==(root/"cpu_start").read_text()
    assert Path("/sys/fs/cgroup/.vr_envelope_mount").read_text()=="synthetic-only"
    assert (mounted/"nvidia-smi").stat().st_ino==(root/"bin/nvidia-smi").stat().st_ino
    assert (mounted/"intel_gpu_top").stat().st_ino==(root/"bin/intel_gpu_top").stat().st_ino
    return mounted
def inside(root,rust,c,key,hostns,hostpid):
    ns=os.readlink("/proc/self/ns/mnt");pidns=os.readlink("/proc/self/ns/pid")
    assert ns!=hostns and pidns!=hostpid
    mounted=mount_synthetic(root,ns,pidns)
    original=json.loads(subprocess.check_output([str(rust),key],cwd=root,env={"PATH":str(mounted)}))
    actual=json.loads(subprocess.check_output([str(c),str(root),str(mounted),ns,key],cwd=root,env={},timeout=10))
    assert actual=={"http":original["http"],"event":original["event"]},(key,actual,original)
    assert actual["http"]==actual["event"]["data"] and "synthetic-hidden" not in str(actual)
    marker=root/"proc/self/.vr_parallelism_fixture";marker.unlink()
    denied=subprocess.run([str(c),str(root),str(mounted),ns,key],cwd=root,env={},timeout=5,capture_output=True)
    assert denied.returncode==2 and not denied.stdout
    marker.write_text("synthetic-only")
def main():
    libs=[Path(os.environ[k]).resolve() for k in ("VIDEOROLL_SERDE_JSON_RLIB","VIDEOROLL_TOKIO_RLIB")]
    assert all(lib.is_file() for lib in libs) and libs[0].parent==libs[1].parent
    with tempfile.TemporaryDirectory(prefix="vr-resource-probe-envelope-",dir="/tmp") as tmp:
        top=Path(tmp);source=top/"oracle.rs";source.write_text(ORACLE);rust=top/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={libs[0]}","--extern",f"tokio={libs[1]}","-L",f"dependency={libs[0].parent}","-o",str(rust)],check=True)
        hostns=os.readlink("/proc/self/ns/mnt");hostpid=os.readlink("/proc/self/ns/pid")
        for i,(key,case) in enumerate(CASES):
            root=top/f"case{i}";root.mkdir();make(root,case)
            subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private","--pid","--fork","--mount-proc",sys.executable,str(Path(__file__).resolve()),"--inside",str(root),str(rust),str(C),key,hostns,hostpid],check=True)
        assert not Path("/sys/fs/cgroup/.vr_envelope_mount").exists()
    print(f"PASS {len(CASES)} original Rust full synthetic ResourceSample/event DTO exact; cached test HTTP/WS same token; no live hardware/API")
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5],sys.argv[6],sys.argv[7])
    else:main()
