#!/usr/bin/env python3
"""Actual installed Rust std available_parallelism vs dormant native C.
Private user/mount namespace with entire synthetic /proc/self + cgroup
hierarchy and isolated child CPU affinity (no host changes/data).
"""
import os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_parallelism_test"
MAX=2**64-1
V2="0::/team/job\n"
CTRL="team/job/cgroup.controllers"
V1="2:cpu,cpuacct:/team/job\n"
CASES=[
 ("v2 hierarchy",V2,{CTRL:"cpu","team/job/cpu.max":"300000 100000","team/cpu.max":"200000 100000","cpu.max":"max 100000"},2),
 ("fractional clamp",V2,{CTRL:"","team/job/cpu.max":"50000 100000"},0),
 ("missing controllers",V2,{"team/job/cpu.max":"100000 100000","cpu.max":"100000 100000"},MAX),
 ("root quota",V2,{CTRL:"cpu","team/job/cpu.max":"max 100000","team/cpu.max":"200000 100000","cpu.max":"100000 100000"},1),
 ("empty leaf stops",V2,{CTRL:"cpu","team/job/cpu.max":"","team/cpu.max":"100000 100000"},MAX),
 ("missing period stops",V2,{CTRL:"cpu","team/job/cpu.max":"100000","team/cpu.max":"100000 100000"},MAX),
 ("ancestor stops",V2,{CTRL:"cpu","team/job/cpu.max":"300000 100000","team/cpu.max":"","cpu.max":"100000 100000"},3),
 ("literal space",V2,{CTRL:"cpu","team/job/cpu.max":"100000\t100000","cpu.max":"100000 100000"},MAX),
 ("multiple spaces",V2,{CTRL:"cpu","team/job/cpu.max":"100000  100000","cpu.max":"200000 100000"},2),
 ("zero period",V2,{CTRL:"cpu","team/job/cpu.max":"100000 0","cpu.max":"200000 100000"},2),
 ("invalid UTF8 leaf",V2,{CTRL:"cpu","team/job/cpu.max":b"1 \xff","cpu.max":"200000 100000"},2),
 ("root group","0::/\n",{"cgroup.controllers":"cpu","cpu.max":"200000 100000"},2),
 ("v1 hierarchy",V1,{"cpu/team/job/cpu.cfs_quota_us":"300000","cpu/team/job/cpu.cfs_period_us":"100000","cpu/team/cpu.cfs_quota_us":"100000","cpu/team/cpu.cfs_period_us":"100000"},1),
 ("hybrid v1 first",V1+V2,{CTRL:"cpu","team/job/cpu.max":"100000 100000","cpu/team/job/cpu.cfs_quota_us":"300000","cpu/team/job/cpu.cfs_period_us":"100000"},3),
 ("hybrid v1 last",V2+V1,{CTRL:"cpu","team/job/cpu.max":"100000 100000","cpu/team/job/cpu.cfs_quota_us":"300000","cpu/team/job/cpu.cfs_period_us":"100000"},3),
 ("cpu,cpuacct fallback",V1,{"cpu,cpuacct/team/job/cpu.cfs_quota_us":"250000","cpu,cpuacct/team/job/cpu.cfs_period_us":"100000"},2),
 ("first existing v1 wins",V1,{"cpu/team/job/dummy":"","cpu,cpuacct/team/job/cpu.cfs_quota_us":"100000","cpu,cpuacct/team/job/cpu.cfs_period_us":"100000"},MAX),
 ("negative v1 unlimited",V1,{"cpu/team/job/cpu.cfs_quota_us":"-1","cpu/team/job/cpu.cfs_period_us":"100000","cpu/cpu.cfs_quota_us":"200000","cpu/cpu.cfs_period_us":"100000"},2),
 ("v1 whitespace",V1,{"cpu/team/job/cpu.cfs_quota_us":"\u3000+250000\u0085","cpu/team/job/cpu.cfs_period_us":" 100000\r\n"},2),
 ("invalid controllers",b"2:c\xffpu:/team/job\n"+V2.encode(),{CTRL:"cpu","team/job/cpu.max":"300000 100000"},3),
 ("first v2 wins",V2+"0::/other\n",{CTRL:"cpu","team/job/cpu.max":"300000 100000","other/cgroup.controllers":"","other/cpu.max":"100000 100000"},3),
 ("custom mount",V1,{},1),("custom skip prefix",V1,{},1),("malformed mountinfo",V1,{},MAX)
]
def write(path,value):
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(value if isinstance(value,bytes) else value.encode())
def make(root,name,member,files):
    proc=root/"proc/self";proc.mkdir(parents=True);cg=root/"cg";cg.mkdir()
    (proc/".vr_parallelism_fixture").write_text("synthetic-only");(cg/".vr_parallelism_fixture").write_text("synthetic-only")
    write(proc/"cgroup",member)
    for k,v in files.items():write(cg/k,v)
    mount=""
    if name in ("custom mount","custom skip prefix","malformed mountinfo"):
        extra=root/"extra";extra.mkdir();(extra/".vr_parallelism_fixture").write_text("synthetic-only")
        write(extra/"job/cpu.cfs_quota_us","300000");write(extra/"job/cpu.cfs_period_us","100000")
        write(extra/"cpu.cfs_quota_us","100000");write(extra/"cpu.cfs_period_us","100000")
        mount=str(extra)
        good=f"32 23 0:1 /team {extra} rw - cgroup cpu rw,cpu\n"
        prefix=f"11 10 0:1 /other {extra} rw - cgroup cpu rw,cpu\n" if name=="custom skip prefix" else "bad\n" if name=="malformed mountinfo" else ""
        write(proc/"mountinfo",prefix+good)
    else:write(proc/"mountinfo","")
    return mount
def inside(root,rust,c,mount,expected,host,safety):
    assert os.readlink("/proc/self/ns/mnt")!=host
    # Pin only this private test child and its descendants; never change host.
    allowed=sorted(os.sched_getaffinity(0));assert allowed
    selected=allowed[:min(4,len(allowed))];os.sched_setaffinity(0,selected)
    pinned=len(os.sched_getaffinity(0));assert pinned==len(selected)
    # Hide all actual /proc files, including cmdline and cgroup membership.
    subprocess.run(["/usr/bin/mount","--bind",str(root/"cg"),"/sys/fs/cgroup"],check=True)
    subprocess.run(["/usr/bin/mount","--bind",str(root/"proc"),"/proc"],check=True)
    assert Path("/proc/self/.vr_parallelism_fixture").read_text()=="synthetic-only"
    assert Path("/sys/fs/cgroup/.vr_parallelism_fixture").read_text()=="synthetic-only"
    assert not Path("/proc/self/cmdline").exists()
    args=[str(c),"fixture"]+([mount] if mount else [])
    # Whole synthetic /proc deliberately hides task info; LSan cannot run
    # here. Separate fd-only mode covers leaks without mounting /proc.
    mounted_env=dict(os.environ,ASAN_OPTIONS="detect_leaks=0")
    estimate,quota=map(int,subprocess.check_output(args,env=mounted_env).split())
    if safety:
        assert quota==expected and estimate==min(pinned,max(1,expected)),(root.name,estimate,quota)
        return
    original=int(subprocess.check_output([str(rust)]))
    assert quota==expected,(root.name,quota,expected)
    assert estimate==original==min(pinned,max(1,expected)),(root.name,estimate,original,pinned,expected)
    if mount and expected!=MAX:
        # Explicitly unapproved path must not be followed. Rust fixture path
        # was valid, C deliberately refuses without approved directory FD.
        conservative,unproven=map(int,subprocess.check_output([str(c),"fixture"],env=mounted_env).split())
        assert unproven==MAX and conservative==pinned
def main():
    leak_only=os.environ.get("VR_PARALLELISM_LEAK_ONLY")=="1"
    with tempfile.TemporaryDirectory(prefix="vr-parallelism-",dir="/tmp") as td:
        top=Path(td);src=top/"oracle.rs";src.write_text('fn main(){println!("{}",std::thread::available_parallelism().map(|n|n.get()).unwrap_or(0));}')
        rust=top/"oracle";subprocess.run(["rustc","--edition","2021",str(src),"-o",str(rust)],check=True)
        host=os.readlink("/proc/self/ns/mnt")
        for i,(name,member,files,expected) in enumerate(CASES):
            root=top/f"case{i}";root.mkdir();mount=make(root,name,member,files)
            if leak_only:
                value,quota=map(int,subprocess.check_output([str(C),"fd-fixture",str(root),mount]).split())
                assert quota==expected and value==min(4,max(1,expected))
            else:
                subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private",sys.executable,str(Path(__file__).resolve()),"--inside",str(root),str(rust),str(C),mount,str(expected),host,"0"],check=True)
        # C-only path and file safety cases; never let original process
        # walk traversal or symlink to an unapproved hierarchy.
        for i,mode in enumerate(("traversal","symlink_leaf","symlink_controller","fifo_quota","oversize_quota")):
            root=top/f"safety{i}";root.mkdir()
            member="0::/team/../job\n" if mode=="traversal" else V2
            files={CTRL:"cpu","team/job/cpu.max":"100000 100000"}
            make(root,mode,member,files)
            cg=root/"cg";leaf=cg/"team/job"
            if mode=="symlink_leaf":
                outside=root/"outside";outside.mkdir();write(outside/"cgroup.controllers","cpu");write(outside/"cpu.max","100000 100000")
                import shutil
                shutil.rmtree(leaf);leaf.symlink_to(outside,target_is_directory=True)
            elif mode=="symlink_controller":
                (leaf/"cgroup.controllers").unlink();write(root/"controller","cpu");(leaf/"cgroup.controllers").symlink_to(root/"controller")
            elif mode=="fifo_quota":
                (leaf/"cpu.max").unlink();os.mkfifo(leaf/"cpu.max")
            elif mode=="oversize_quota":
                write(leaf/"cpu.max","100000 100000"+" "*(4097-13))
            if leak_only:
                value,quota=map(int,subprocess.check_output([str(C),"fd-fixture",str(root),""]).split())
                assert quota==MAX and value==4
            else:
                subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private",sys.executable,str(Path(__file__).resolve()),"--inside",str(root),str(rust),str(C),"",str(MAX),host,"1"],check=True)
    assert subprocess.check_output([str(C),"combine"]).strip()==b"3 1 3 3 0 8"
    if leak_only:print(f"PASS {len(CASES)} synthetic fd-only quota fixtures +5 C-only guards (LSan can see its own /proc/task; no host data collector)")
    else:print(f"PASS {len(CASES)} actual installed Rust/C synthetic cgroup hierarchy + pinned affinity; approved mount fallback +5 C-only traversal/symlink/FIFO/cap guards and pure fallback vectors")
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5],int(sys.argv[6]),sys.argv[7],sys.argv[8]=="1")
    else:main()
