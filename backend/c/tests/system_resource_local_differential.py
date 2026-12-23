#!/usr/bin/env python3
"""Dormant system resource projection: actual original Rust pure/async
source excerpts vs C, private mount namespace synthetic /proc/cgroup, fake
df only. Never launch GPU probes, real df, API, DB or production services.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)==2 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_local_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
CORE=SRC[SRC.index("fn parse_meminfo("):SRC.index("async fn read_trim(")]
COMMAND=SRC[SRC.index("async fn host_command("):SRC.index("fn nvidia_rows(")]
DISK=SRC[SRC.index("async fn disk_sample("):SRC.index("async fn cuda_readiness(")]
MEM=SRC[SRC.index("    let stats = fs::read_to_string(\"/proc/meminfo\")"):SRC.index("    let load = fs::read_to_string(\"/proc/loadavg\")")]
LOAD=SRC[SRC.index("    let load = fs::read_to_string(\"/proc/loadavg\")"):SRC.index("    let cores = cpu_cores().await;")]
ORACLE=r'''
use serde_json::{Value,json};
use std::{collections::HashMap,path::Path,time::Duration};
use tokio::fs;
''' + CORE + COMMAND + DISK + r'''
async fn run() {
    let args:Vec<String>=std::env::args().collect();
    let first=fs::read_to_string("/proc/stat").await.ok().and_then(|s|cpu_snapshot(&s));
    let second=fs::read_to_string(Path::new(&args[1]).join("cpu_end")).await.ok().and_then(|s|cpu_snapshot(&s));
    let cpu=first.zip(second).and_then(|(a,b)|cpu_percent(a,b));
    assert!(cpu_sample().await.is_none()); // static private fixture cannot create fake utilization
''' + MEM + LOAD + r'''
    let base=std::thread::available_parallelism().map(|n|n.get()).unwrap_or(0);
    let cores=cpu_cores().await;
    let (root_disk,media_disk)=tokio::join!(disk_sample(Path::new("/")),disk_sample(Path::new(&args[2])));
    println!("{}",json!({"base":base,"view":{"cpu":{"percent":cpu,"cores":cores,"load_average":load},"memory":mem,
      "cgroup_memory":cgroup_memory().await,"disks":[root_disk,media_disk]}}));
}
fn main(){tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap().block_on(run());}
'''
CG={"mem_v2_max":"memory.max","mem_v2_current":"memory.current",
    "mem_v1_max":"memory/memory.limit_in_bytes","mem_v1_current":"memory/memory.usage_in_bytes",
    "cpu_v2_max":"cpu.max","cpu_v1_quota":"cpu/cpu.cfs_quota_us","cpu_v1_period":"cpu/cpu.cfs_period_us"}
DEFAULT={
 "cpu_start":"cpu 10 1 3 80 6 0 0 0 2 0\ncpu0 1 2 3 4\n",
 "cpu_end":"cpu 30 1 3 100 6 0 0 0 12 0\n",
 "meminfo":"MemTotal: 8192 kB\nMemAvailable: 2048 kB\n",
 "loadavg":"0.25 0.50 0.75 1/20 123\n",
 "mem_v2_max":"1000\n","mem_v2_current":"250\n",
 "cpu_v2_max":"100000 100000\n",
 "df_root":"Filesystem 1024-blocks Used Available Capacity Mounted on\nsynthetic 1024 512 500 51% /\n",
 "df_media":"Filesystem 1024-blocks Used Available Capacity Mounted on\nsynthetic 4096 1000 3000 25% /synthetic media\n",
}
CASES=[
 {},
 {"meminfo":"MemTotal: 8 kB\nMemTotal: invalid\nMemAvailable: 1 kB\nMemAvailable: 2 kB\n","mem_v2_current":"1200","cpu_v2_max":"250000 100000","loadavg":"0.1 2e1 +3.25"},
 {"meminfo":"MemTotal: 12 kB\nMemAvailable: 14 kB\n","cpu_end":"cpu 5 0 0 1","mem_v2_max":"max","mem_v1_max":"1024","mem_v1_current":"256","cpu_v2_max":"max 100000","cpu_v1_quota":"50000","cpu_v1_period":"100000"},
 {"meminfo":"MemTotal: 18446744073709551615 kB\nMemAvailable: 18446744073709551614 kB\n","mem_v2_max":"0","mem_v1_max":str(1<<60),"mem_v1_current":"1","cpu_v2_max":"0 100000","cpu_v1_quota":"1","cpu_v1_period":"1"},
 {"meminfo":"MemTotal:+16\u3000kB\r\nMemAvailable: +4 kB\r\n","cpu_start":"cpu\u30001 2 3 4\r\n","cpu_end":"cpu 2 3 4 5","mem_v2_max":"\u3000+1000\u3000","mem_v2_current":" +250 ","loadavg":"1\u30002\u30003"},
 {"cpu_start":"cpu 1 2 3 4 5 6 7 8 9 10 ignored","cpu_end":"cpu 2 3 4 5 6 7 8 9 10 11 ignored","loadavg":"NaN inf -inf","df_root":"header\ns 18446744073709551615 -1 1 4294967296% /","df_media":"header\nshort"},
 {"cpu_start":"cpu 18446744073709551615 1 2 3","cpu_end":"cpu 1 2 3 4","meminfo":"MemTotal: 0 kB\nMemAvailable: 0 kB","loadavg":"1 0x1p4 3","df_root":"header\ns 1 2 3 +4%% /","df_media":None},
 {"cpu_end":"cpu 10 1 3 80 6 0 0 0 2 0","mem_v2_current":"invalid","mem_v1_max":"123","mem_v1_current":"999","cpu_v2_max":"100000 0","loadavg":"1 2","df_root":"header\ns 1 2 3 4% /\n\n"},
 {"cpu_start":b"cpu \xff","meminfo":b"MemTotal: 10\nMemAvailable: 5\xff","loadavg":b"1 2 \xff","df_root":b"header\ns 1 2 3 4% \xff","mem_v2_max":b"10\xff","mem_v1_max":"10","mem_v1_current":"4"},
 {"cpu_end":"cpu 1 2 3 4 5 6 bad 8 9 10","meminfo":"MemTotal: 16\n MemAvailable: 4\n","mem_v2_max":"1000","mem_v2_current":"-1","cpu_v2_max":"bad","cpu_v1_quota":"-1","cpu_v1_period":"100000","loadavg":"1e999 1e-999 3"},
 {"cpu_start":"cpu 10 1 3 80 6 0 0 0 2 0","cpu_end":"cpu 0 1 3 90 6 0 0 0 2 0","mem_v2_max":"18446744073709551615","mem_v2_current":"0","cpu_v2_max":"1 100000","df_media":"h\ns 0 0 0 0% /synthetic media"},
]
def write(path,value):
    if value is None:return
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(value if isinstance(value,bytes) else value.encode())
def make(root,case):
    vals=dict(DEFAULT,**case)
    cg=root/"cg";cg.mkdir();(cg/".vr_resource_fixture").write_text("synthetic-only")
    for key,value in vals.items():
        path=cg/CG[key] if key in CG else root/key
        write(path,value)
    binpath=root/"bin";binpath.mkdir()
    fake=binpath/"df"
    fake.write_text('''#!/bin/sh
[ "$#" = 3 ] && [ "$1" = -Pk ] && [ "$2" = -- ] || exit 99
case "$3" in
/) exec /usr/bin/cat "$VR_RESOURCE_FIXTURE/df_root";;
"/synthetic media") exec /usr/bin/cat "$VR_RESOURCE_FIXTURE/df_media";;
*) exit 99;;
esac
''')
    fake.chmod(0o700)
def inside(root,rust,c,hostns):
    ns=os.readlink("/proc/self/ns/mnt")
    assert ns!=hostns,"refuse host namespace"
    # Bind only in this private ephemeral namespace. Read raw fixture paths
    # before and after to verify the mounted file is the exact synthetic file.
    for name,target in (("cpu_start","/proc/stat"),("meminfo","/proc/meminfo"),("loadavg","/proc/loadavg"),("cg","/sys/fs/cgroup")):
        subprocess.run(["/usr/bin/mount","--bind",str(root/name),target],check=True)
    assert Path("/proc/stat").read_bytes()==(root/"cpu_start").read_bytes()
    assert Path("/sys/fs/cgroup/.vr_resource_fixture").read_text()=="synthetic-only"
    env={"PATH":str(root/"bin"),"VR_RESOURCE_FIXTURE":str(root),"VR_RESOURCE_TEST_MOUNT_NS":ns}
    args=[str(root),"/synthetic media"]
    source=json.loads(subprocess.check_output([str(rust),*args],env=env))
    actual=json.loads(subprocess.check_output([str(c),str(root),str(source["base"]),args[1]],env=env))
    assert actual==source["view"],(actual,source["view"])
def main():
    libs=[Path(os.environ[k]).resolve() for k in ("VIDEOROLL_SERDE_JSON_RLIB","VIDEOROLL_TOKIO_RLIB")]
    assert all(lib.is_file() for lib in libs) and libs[0].parent==libs[1].parent
    hostns=os.readlink("/proc/self/ns/mnt")
    with tempfile.TemporaryDirectory(prefix="vr-resource-local-") as tmp:
        root=Path(tmp);source=root/"oracle.rs";source.write_text(ORACLE);rust=root/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={libs[0]}","--extern",f"tokio={libs[1]}","-L",f"dependency={libs[0].parent}","-o",str(rust)],check=True)
        for i,case in enumerate(CASES):
            fixture=root/f"case{i}";fixture.mkdir();make(fixture,case)
            subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private",sys.executable,str(Path(__file__).resolve()),"--inside",str(fixture),str(rust),str(C),hostns],check=True)
    assert os.readlink("/proc/self/ns/mnt")==hostns
    assert not Path("/sys/fs/cgroup/.vr_resource_fixture").exists()
    print(f"PASS {len(CASES)} real original Rust/C synthetic proc/cgroup mount and fake df snapshots; no GPU/DB/API")
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5])
    else:main()
