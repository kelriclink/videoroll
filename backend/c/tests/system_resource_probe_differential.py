#!/usr/bin/env python3
"""Dormant probe capture: exact original Rust host_command vs C, only fake
executables in private bind mount and PID namespace. No actual df/GPU or
user cmdline. C extra tests verify stronger group/FD/environment cleanup.
"""
import hashlib,os,subprocess,sys,tempfile,time,shutil
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)==2 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_probe_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
COMMAND=SRC[SRC.index("async fn host_command("):SRC.index("fn nvidia_rows(")]
ROLE=SRC[SRC.index('            let command=String::from_utf8_lossy'):SRC.index('            processes.push(json!')].strip()
ORACLE=r'''
use std::time::Duration;
use std::io::Read;
''' + COMMAND + r'''
async fn run(){
 let args:Vec<String>=std::env::args().collect();
 if args[1]=="role"{let mut command=Vec::new();std::io::stdin().read_to_end(&mut command).unwrap();
''' + ROLE + r'''
 println!("{}",role);return;}
 let result=match args[1].as_str(){
 "df"=>host_command("df",&["-Pk","--","/synthetic media;not-a-shell"]).await,
 "gpu"=>host_command("nvidia-smi",&["--query-gpu=index,name,memory.total,memory.used,memory.free,utilization.gpu,temperature.gpu,power.draw","--format=csv,noheader,nounits"]).await,
 "proc"=>host_command("nvidia-smi",&["--query-compute-apps=pid,used_memory","--format=csv,noheader,nounits"]).await,
 _=>None};
 if let Some(v)=result{print!("OK\n{}",v);}else{print!("ERR");}
}
fn main(){tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap().block_on(run());}
'''
def digest(raw):return f"OK {len(raw)} {hashlib.sha256(raw).hexdigest()}".encode()
def synthetic_gone(root,name):
    p=root/name
    if not p.exists():return
    pid,group=map(int,p.read_text().split())
    # Only the synthetic descendant's /proc stat, never any cmdline.
    for _ in range(100):
        try:
            stat=Path(f"/proc/{pid}/stat").read_text().rsplit(")",1)[1].split()
            if stat[0]=="Z" or int(stat[2])!=group:
                try:os.waitpid(pid,os.WNOHANG)
                except ChildProcessError:pass
                return
        except FileNotFoundError:return
        time.sleep(.01)
    raise AssertionError(f"synthetic process still alive: {name}")
def setmode(root,mode):
    for f in ("leader.pid","child.pid"):(root/f).unlink(missing_ok=True)
    (root/"scenario").write_text(mode+"\n")
def inside(root,rust,c,hostns,hostpid,hook):
    ns=os.readlink("/proc/self/ns/mnt");pidns=os.readlink("/proc/self/ns/pid")
    assert ns!=hostns and pidns!=hostpid
    mounted=root/"mounted";mounted.mkdir()
    subprocess.run(["/usr/bin/mount","--bind",str(root/"bin"),str(mounted)],check=True)
    assert (mounted/".vr_probe_fixture").read_text()=="synthetic-only"
    assert (mounted/"nvidia-smi").stat().st_ino==(root/"bin/nvidia-smi").stat().st_ino
    rustenv={"PATH":str(mounted)}
    cenv={"VR_PROBE_LEAK_SENTINEL":"synthetic"}
    def crun(kind,extra=(),pass_fds=()):
        start=time.monotonic()
        out=subprocess.check_output([str(c),str(mounted),ns,kind,"/synthetic media;not-a-shell",*extra],cwd=root,env=cenv,timeout=5,pass_fds=pass_fds)
        elapsed=time.monotonic()-start
        synthetic_gone(root,"leader.pid");synthetic_gone(root,"child.pid")
        return out,elapsed
    for kind,mode,status in [
        ("df","ok",None),("gpu","ok",None),("proc","ok",None),("df","empty",None),("gpu","nul",None),("proc","utf8",None),
        ("gpu","exact",None),("proc","oversize",b"ERR 3"),("df","badutf8",b"ERR 5"),("gpu","failed",b"ERR 1"),
        ("df","timeout",b"ERR 2"),("proc","closed",b"ERR 2")]:
        setmode(root,mode)
        original=subprocess.check_output([str(rust),kind],cwd=root,env=rustenv,timeout=5)
        synthetic_gone(root,"leader.pid")
        setmode(root,mode)
        actual,elapsed=crun(kind)
        if original.startswith(b"OK\n"):assert status is None and actual==digest(original[3:]),(kind,mode,actual)
        else:assert original==b"ERR" and status is not None and actual==status,(kind,mode,actual)
        if mode in ("timeout","closed"):assert 1.8<=elapsed<3.5,elapsed
    setmode(root,"timeout")
    value,elapsed=crun("gpu",("cancel",));assert value==b"ERR 4" and elapsed<1.2,(value,elapsed)
    setmode(root,"descendant")
    value,elapsed=crun("proc");assert value==b"ERR 2" and elapsed<3.5 and (root/"child.pid").exists()
    setmode(root,"descendant_closed")
    value,elapsed=crun("proc");assert value==digest(b"") and elapsed<1.2 and (root/"child.pid").exists()
    setmode(root,"envfd")
    fd=os.open("/dev/null",os.O_RDONLY)
    try:
        os.dup2(fd,199,inheritable=True)
        value,_=crun("df",pass_fds=(199,));assert value==digest(b"synthetic\n")
    finally:
        os.close(199);os.close(fd)
    for specimen in (b"",b"synthetic CUDA_ASR\x00other",b"demucs MOSS",b"moss CUDA_ASR",b"RESIDENT",b"voxcpm",b"SEPARATE",b"synthetic\xffcuda_asr",b"cuda_\xffasr",b"cuda_\x00asr",b"plain",b"x"*65536):
        a=subprocess.check_output([str(rust),"role"],input=specimen,env=rustenv)
        b=subprocess.check_output([str(c),"role"],input=specimen,env=cenv)
        assert a==b
    over=b"cuda_asr"+b"x"*65536
    assert subprocess.check_output([str(c),"role"],input=over,env=cenv).decode().strip()=="GPU 计算进程"
    setmode(root,"ok")
    # Marker and namespace check precede spawn; no fixture process launched.
    bad=subprocess.check_output([str(c),str(mounted),hostns,"gpu","ignored"],cwd=root,env=cenv)
    assert bad==b"ERR 1" and not (root/"leader.pid").exists()
    if hook:
        # Unexpected external reaper of precisely the fixture child plus an
        # actual independent sentinel in its own private-namespace process group.
        sentinel=subprocess.Popen(["/bin/sleep","30"],start_new_session=True)
        try:
            for mode in ("eof_echild","cleanup_echild","mismatch","invalid_pid"):
                setmode(root,"ok")
                trace=root/f"{mode}.trace";trace.unlink(missing_ok=True)
                env=dict(cenv,LD_PRELOAD=hook,VR_PROBE_REAP_MODE=mode,VR_PROBE_TRACE=str(trace))
                out=subprocess.check_output([str(c),str(mounted),ns,"gpu","ignored"],cwd=root,env=env,timeout=5)
                logs=trace.read_text().splitlines()
                assert out==b"ERR 1",(mode,out,logs)
                assert not any(x.startswith("kill ") for x in logs),(mode,logs)
                if mode=="invalid_pid":
                    assert logs==["invalid-pid 1"] and not (root/"leader.pid").exists(),logs
                else:
                    assert sum(x.startswith("observe ") for x in logs)==(2 if mode=="cleanup_echild" else 1),logs
                    assert sum(x.startswith("external-reap ") for x in logs)==1,logs
                    if mode=="mismatch":assert any(x.startswith("mismatch ") for x in logs),logs
                    synthetic_gone(root,"leader.pid")
                assert sentinel.poll() is None,mode
        finally:
            sentinel.terminate();sentinel.wait(timeout=3)
    (root/"bin/.vr_probe_fixture").unlink()
    bad=subprocess.check_output([str(c),str(mounted),ns,"gpu","ignored"],cwd=root,env=cenv)
    assert bad==b"ERR 1" and not (root/"leader.pid").exists()
def main():
    lib=Path(os.environ["VIDEOROLL_TOKIO_RLIB"]).resolve()
    assert lib.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-resource-probe-",dir="/tmp") as td:
        root=Path(td);source=root/"oracle.rs";source.write_text(ORACLE);rust=root/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"tokio={lib}","-L",f"dependency={lib.parent}","-o",str(rust)],check=True)
        bindir=root/"bin";bindir.mkdir();fake=bindir/"df"
        subprocess.run(["cc","-std=c17","-Wall","-Wextra",str(REPO/"backend/c/tests/system_resource_probe_fake.c"),"-o",str(fake)],check=True)
        shutil.copyfile(fake,bindir/"nvidia-smi");(bindir/"nvidia-smi").chmod(0o700)
        (bindir/".vr_probe_fixture").write_text("synthetic-only")
        hook=root/"reap_hook.so"
        # Sanitizer run may opt out of LD_PRELOAD ordering only; default
        # unsanitized integration always exercises the actual external reap.
        skip_hook=os.environ.get("VR_PROBE_SANITIZER_SKIP_PRELOAD")=="1"
        if not skip_hook:subprocess.run(["cc","-shared","-fPIC","-Wall","-Wextra",str(REPO/"backend/c/tests/system_resource_probe_reap_hook.c"),"-ldl","-o",str(hook)],check=True)
        hostns=os.readlink("/proc/self/ns/mnt");hostpid=os.readlink("/proc/self/ns/pid")
        subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private","--pid","--fork","--mount-proc",sys.executable,str(Path(__file__).resolve()),"--inside",str(root),str(rust),str(C),hostns,hostpid,"" if skip_hook else str(hook)],check=True)
        assert os.readlink("/proc/self/ns/mnt")==hostns
    print("PASS 12 actual original Rust/C fake fixed argv/output decisions; 12 exact synthetic role decisions, cancellation, descendant group, env/fd and namespace marker safety")
    if not skip_hook:print("PASS ECHILD at observation/cleanup, mismatched si_pid and pid<=1: no signal, exact external reap, independent sentinel alive")
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5],sys.argv[6],sys.argv[7])
    else:main()
