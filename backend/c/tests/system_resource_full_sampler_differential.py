#!/usr/bin/env python3
"""Actual trusted local FD -> owned complete synthetic envelope.
C read wrapper never forwards. Original Rust fixture uses only private
synthetic proc/cgroup/command files, with fixed core count and clock.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import system_resource_envelope_differential as envelope

C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else envelope.REPO/"backend/c/.deps/cmake-debug/vr_system_resource_full_sampler_test"
core='''let cores = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(0);'''
assert envelope.ORACLE.count(core)==1
ORACLE=envelope.ORACLE.replace(core,"let cores = 8usize;")

def inside(root,rust,hostns,hostpid):
    ns=os.readlink("/proc/self/ns/mnt")
    pid=os.readlink("/proc/self/ns/pid")
    assert ns!=hostns and pid!=hostpid
    mounted=envelope.mount_synthetic(root,ns,pid)
    for key in ("N","V/dev/dri/renderD128"):
        out=subprocess.check_output([str(rust),key],cwd=root,env={"PATH":str(mounted)},timeout=15)
        print("FULL "+key+" "+json.dumps(json.loads(out)["http"]),flush=True)

def views(raw):
    rows={}
    for line in raw.decode().splitlines():
        if line.startswith("FULL "):
            _,key,payload=line.split(" ",2)
            assert key not in rows
            rows[key]=json.loads(payload)
        else:
            print(line,flush=True)
    assert set(rows)=={"N","V/dev/dri/renderD128"}
    return rows

def main():
    libs=[Path(os.environ[k]).resolve() for k in ("VIDEOROLL_SERDE_JSON_RLIB","VIDEOROLL_TOKIO_RLIB")]
    assert all(lib.is_file() for lib in libs) and libs[0].parent==libs[1].parent
    hostns=os.readlink("/proc/self/ns/mnt")
    hostpid=os.readlink("/proc/self/ns/pid")
    isolated=["unshare","--user","--map-root-user","--mount","--propagation","private","--pid","--fork","--mount-proc"]
    actual=views(subprocess.check_output(isolated+[str(C),hostns,hostpid],timeout=20))
    with tempfile.TemporaryDirectory(prefix="vr-resource-owned-full-") as tmp:
        root=Path(tmp);source=root/"oracle.rs";source.write_text(ORACLE);rust=root/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={libs[0]}",
            "--extern",f"tokio={libs[1]}","-L",f"dependency={libs[0].parent}","-o",str(rust)],check=True)
        case=root/"case";case.mkdir()
        # C opt-in collector has no cgroup root; isolate the same absent
        # cgroup fields in the original without modifying its projection.
        envelope.make(case,{"memory.max":None,"memory.current":None,"cpu.max":None})
        expected=views(subprocess.check_output(isolated+[sys.executable,str(Path(__file__).resolve()),
            "--inside",str(case),str(rust),hostns,hostpid],timeout=30))
        assert actual==expected,(actual,expected)
        for item in actual.values():assert "synthetic-hidden" not in str(item) and len(item)==8
    assert os.readlink("/proc/self/ns/mnt")==hostns and os.readlink("/proc/self/ns/pid")==hostpid
    print("PASS two exact original Rust full ResourceSample DTOs vs C actual pinned FD/owned envelope synthetic-only pipeline")

if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":
        inside(Path(sys.argv[2]),Path(sys.argv[3]),sys.argv[4],sys.argv[5])
    else:
        main()
