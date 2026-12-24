#!/usr/bin/env python3
"""Exact original incremental Rust PMU parser, including chunk offsets and
actual child lifecycle in private synthetic mount/PID namespace; never GPU."""
import json, os, random, subprocess, sys, tempfile, time
from pathlib import Path
from system_resource_probe_differential import setmode,synthetic_gone
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_gpu_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
ENGINE=SRC[SRC.index("fn pmu_engines("):SRC.index("/// The first intel_gpu_top")]
ASYNC=SRC[SRC.index("async fn pmu_sample("):SRC.index("async fn gpu_sample(")]
# Only substitute the synthetic executable path; all read/parse/timeout/kill code original.
ASYNC=ASYNC.replace('pmu_sample(device: &str)','pmu_sample(program: &str, device: &str)').replace('Command::new("/usr/bin/intel_gpu_top")','Command::new(program)')
START=ASYNC.index("            loop {\n                while offset")
INNER=ASYNC[START:ASYNC.index("        }\n    })",START)]
FEED=INNER.replace('return pmu_engines(&sample);','return (1,pmu_engines(&sample));').replace('_ => return None,','_ => return (2,None),')
ORACLE=r'''
use serde_json::{Value,json};
use std::{time::Duration,io::Read};
use tokio::io::AsyncReadExt;
''' + ENGINE + ASYNC + r'''
fn feed(raw:&[u8], state:&mut (usize,usize))->(u32,Option<Vec<Value>>){
 if raw.len()>512*1024{return (2,None);}
 let (mut offset,mut seen)=*state;
''' + FEED + r'''
 *state=(offset,seen);(0,None)
}
fn stream(){
 let mut raw=Vec::new();let mut state=(0,0);
 let stdin=std::io::stdin();let mut input=stdin.lock();
 loop{
 let mut h=[0;4];
 if input.read_exact(&mut h).is_err(){break;}
 let len=u32::from_be_bytes(h) as usize;assert!(len>0&&len<=8192);
 let mut part=vec![0;len];input.read_exact(&mut part).unwrap();raw.extend_from_slice(&part);
 let (status,body)=feed(&raw,&mut state);
 if status==1{println!("{} {}",status,json!(body));}else{println!("{}",status);}
 if status!=0{break;}
 }
}
fn main(){
 let args:Vec<String>=std::env::args().collect();
 if args[1]=="stream"{stream();return;}
 let result=tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap()
 .block_on(pmu_sample(&args[2],&args[3]));
 println!("{}",json!(result));
}
'''
def framed(chunks):
    return b"".join(len(s).to_bytes(4,"big")+s for s in chunks)
def trace(raw):
    return [(int(line.partition(b" ")[0]),json.loads(line.partition(b" ")[2]) if b" " in line else None) for line in raw.splitlines()]
def chunked(raw,size=8192):
    return [raw[i:i+size] for i in range(0,len(raw),size)]
def parser(rust):
    valid=b'{"engines":{"V":{"unit":"%","busy":25.5}}}'
    utf='{"engines":{"中😀":{"unit":"%","busy":0},"z\\u0000":{"unit":"%","busy":100}}}'.encode()
    values=[
      b'[{},'+valid+b']',b'[{},'+utf+b']',b'{}'+valid,b'[\x0c{},\x0c'+valid,
      b'[\x0b{},'+valid,b'[{},null, '+valid,b'[{},[], '+valid,b'[{},{}] '+valid,
      b'[{},'+valid+b'\xff',b'[{},'+valid+b',bad trailing',b'[{},'+valid[:-1],
      b'["hi\\\"x",'+valid,b'["\\uD800\\uDC00",'+valid,b'["\\uD800",'+valid,
      b'[{},{"bad":',b'[{},{"bad":}',b'[{},{"bad":true,}]'+valid,b'[{},bad]'+valid,
      b'1'+valid,b'1 '+valid,b'1e2 '+valid,b'1e-'+valid,b'01 '+valid,b'true'+valid,
      b'truefalse '+valid,b'null '+valid,b'false'+valid,b'0.1e+3 '+valid,
      b'['+b'{"x":"\xff"}'+valid,b'[{},{"x":"\xe4\xb8\xad"}'+valid,
      b'[{},{"engines":{"x":{"unit":"%","busy":1e999}}}]',
      b'[{},{"engines":{"x":{"busy":1,"unit":"%","busy":2},"x":{"busy":3,"unit":"%"}}}]',
      b'[{"x":'+b'['*126+b'0'+b']'*126+b'},'+valid,
      b'[{"x":'+b'['*127+b'0'+b']'*127+b'},'+valid,
    ]
    count=0;early_invalid=0
    def check(chunks):
        nonlocal count,early_invalid
        data=framed(chunks)
        a=trace(subprocess.check_output([str(rust),"stream"],input=data))
        b=trace(subprocess.check_output([str(C),"stream"],input=data))
        # yyjson may detect a malformed raw UTF-8 string byte before
        # serde validates the whole string at its closing quote. Never
        # delay/recover it; both must reject and no fragment may escape.
        if a!=b and b"\xff" in b"".join(chunks) and a[-1]==b[-1]==(2,None) and len(b)<len(a) and all(x==(0,None) for x in a[:-1]+b[:-1]):
            early_invalid+=1
        else:assert a==b,(b"".join(chunks)[:150],list(map(len,chunks)),a,b)
        count+=1
    for raw in values:
        check([raw]);check(chunked(raw,1))
        for i in range(1,len(raw)):check([raw[:i],raw[i:]])
    for n in (8191,8192,8193,524287,524288,524289):
        raw=b' '*(n-len(valid)-4)+b'[{},'+valid
        assert len(raw)==n
        check(chunked(raw))
        if n<10000:
            check(chunked(raw,1023))
    # The original discards the *whole read* crossing the cap before parsing:
    # if second object completed in an earlier chunk, later bytes are irrelevant.
    check(chunked(b' '*(524288-2)+b'{}'+valid))
    check(chunked(b' '*(524288-len(valid)-4)+b'[{},'+valid)+[b'x'])
    rng=random.Random(22)
    for _ in range(30):
        raw=b'[{"initial":"'+b'x'*rng.randrange(100,15000)+b'"},'+valid
        chunks=[]
        while raw:
            n=rng.randint(1,8192);chunks.append(raw[:n]);raw=raw[n:]
        check(chunks)
    print(f"PASS {count-early_invalid} exact original Rust/C PMU chunk traces, {early_invalid} safe earlier malformed-byte refusals, including every split, scalar prefixes, Unicode, malformed/null, 8192 and cap boundaries",flush=True)
def inside(root,rust,c,hostns,hostpid):
    ns=os.readlink("/proc/self/ns/mnt");pidns=os.readlink("/proc/self/ns/pid")
    assert ns!=hostns and pidns!=hostpid
    mounted=root/"mounted";mounted.mkdir()
    subprocess.run(["/usr/bin/mount","--bind",str(root/"bin"),str(mounted)],check=True)
    assert (mounted/".vr_probe_fixture").read_text()=="synthetic-only"
    assert (mounted/"intel_gpu_top").stat().st_ino==(root/"bin/intel_gpu_top").stat().st_ino
    device="/dev/dri/renderD128"
    def run_c(extra=(),dev=device,passed_ns=ns):
        start=time.monotonic()
        raw=subprocess.check_output([str(c),"sample",str(mounted),passed_ns,dev,*extra],cwd=root,env={},timeout=5)
        elapsed=time.monotonic()-start
        synthetic_gone(root,"leader.pid");synthetic_gone(root,"child.pid")
        return raw.strip(),elapsed
    expected=[{"name":"Video","percent":25.5}]
    for mode,want,status in [
        ("pmu_split",expected,0),("pmu_null",None,0),("pmu_trailing",expected,0),
        ("pmu_malformed",None,1),("pmu_truncated",None,1),("pmu_timeout",None,2),
        ("pmu_cap",expected,0),("pmu_oversize",None,3),
    ]:
        setmode(root,mode)
        start=time.monotonic()
        original=json.loads(subprocess.check_output([str(rust),"sample",str(mounted/"intel_gpu_top"),device],cwd=root,env={"LC_ALL":"C"},timeout=5))
        elapsed_r=time.monotonic()-start
        synthetic_gone(root,"leader.pid")
        assert original==want,(mode,original,want)
        setmode(root,mode);value,elapsed=run_c()
        if status==0:assert value.startswith(b"OK ") and json.loads(value[3:])==original,(mode,value,original)
        else:assert value==f"ERR {status}".encode() and original is None,(mode,value,original)
        if mode=="pmu_timeout":assert 1.8<=elapsed<3.5 and 1.8<=elapsed_r<3.5,(elapsed,elapsed_r)
        elif mode in ("pmu_split","pmu_null","pmu_trailing","pmu_malformed"):
            assert elapsed<1.2 and elapsed_r<1.2,(mode,elapsed,elapsed_r)
    setmode(root,"pmu_timeout");value,elapsed=run_c(("cancel",))
    assert value==b"ERR 4" and elapsed<1.2,(value,elapsed)
    setmode(root,"pmu_descendant");value,elapsed=run_c()
    assert value.startswith(b"OK ") and json.loads(value[3:])==expected and elapsed<1.2 and (root/"child.pid").exists(),(value,elapsed)
    for invalid in ("/dev/dri/renderD","/dev/dri/renderD128;no","/dev/dri/renderD١","/dev/dri/../renderD128"):
        setmode(root,"pmu_split");value,_=run_c(dev=invalid)
        assert value==b"ERR 1" and not (root/"leader.pid").exists(),invalid
    setmode(root,"pmu_split");value,_=run_c(passed_ns=hostns)
    assert value==b"ERR 1" and not (root/"leader.pid").exists()
    (root/"bin/.vr_probe_fixture").unlink()
    value,_=run_c()
    assert value==b"ERR 1" and not (root/"leader.pid").exists()
    print("PASS 8 actual original Rust/C fake Intel stream cases; early second sample/terminal null/malformed, cap, 2s timeout; C cancellation, descendant-group reap and namespace/device admission",flush=True)
def main():
    serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    tokio=Path(os.environ["VIDEOROLL_TOKIO_RLIB"]).resolve()
    assert serde.is_file() and tokio.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-resource-probe-pmu-",dir="/tmp") as td:
        root=Path(td);source=root/"oracle.rs";source.write_text(ORACLE);rust=root/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={serde}","--extern",f"tokio={tokio}","-L",f"dependency={serde.parent}","-L",f"dependency={tokio.parent}","-o",str(rust)],check=True)
        parser(rust)
        bindir=root/"bin";bindir.mkdir()
        subprocess.run(["cc","-std=c17","-Wall","-Wextra",str(REPO/"backend/c/tests/system_resource_probe_fake.c"),"-o",str(bindir/"intel_gpu_top")],check=True)
        (bindir/".vr_probe_fixture").write_text("synthetic-only")
        hostns=os.readlink("/proc/self/ns/mnt");hostpid=os.readlink("/proc/self/ns/pid")
        subprocess.run(["unshare","--user","--map-root-user","--mount","--propagation","private","--pid","--fork","--mount-proc",sys.executable,str(Path(__file__).resolve()),"--inside",str(root),str(rust),str(C),hostns,hostpid],check=True)
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5],sys.argv[6])
    else:main()
