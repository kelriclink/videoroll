#!/usr/bin/env python3
"""Source-extracted original Rust readiness/key projection with injected
clock and synthetic file, and original env lookup on fixture values.
No actual /run readiness data, GPU, repair script, DB or server.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_readiness_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
CUDA=SRC[SRC.index("async fn cuda_readiness()"):SRC.index("async fn sample_uncached(")]
CUDA=CUDA.replace("async fn cuda_readiness()","fn cuda_readiness(path:&str,now:i64)").replace('fs::read_to_string("/run/videoroll-gpu-readiness.json").await','std::fs::read_to_string(path)').replace("chrono::Utc::now().timestamp()","now")
assert "/run/videoroll-gpu-readiness.json" not in CUDA and ".await" not in CUDA
KEY=SRC[SRC.index('    let device = profile["use_intel_gpu"]'):SRC.index("    let mut cache = CACHE.lock().await;")]
ORACLE=r'''
use serde_json::{Value,json};
use std::{io::Read,ffi::OsString,os::unix::ffi::OsStringExt};
''' + CUDA + r'''
fn key(profile:Value)->Option<String>{
''' + KEY + r'''
 device
}
fn frame(raw:&mut &[u8])->Option<Vec<u8>>{
 let len=u32::from_be_bytes(raw[..4].try_into().unwrap());*raw=&raw[4..];
 if len==u32::MAX{return None;}
 let n=len as usize;let data=raw[..n].to_vec();*raw=&raw[n..];Some(data)
}
fn main(){
 let args:Vec<String>=std::env::args().collect();
 if args[1]=="cuda"{println!("{}",cuda_readiness(&args[2],args[3].parse::<i64>().unwrap()));}
 else{
   let mut bytes=Vec::new();std::io::stdin().read_to_end(&mut bytes).unwrap();
   let mut b=bytes.as_slice();let profile:Value=serde_json::from_slice(&frame(&mut b).unwrap()).unwrap();
   if let Some(env)=frame(&mut b){std::env::set_var("INTEL_GPU_RENDER_DEVICE",OsString::from_vec(env));}
   else{std::env::remove_var("INTEL_GPU_RENDER_DEVICE");}
   println!("{}",json!(key(profile)));
 }
}
'''
def frame(raw):return (0xffffffff).to_bytes(4,"big") if raw is None else len(raw).to_bytes(4,"big")+raw
def obj(v):return json.dumps(v,ensure_ascii=False).encode()
def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert lib.is_file()
    now=1000
    raw=b'{"ready":true,"reason":"synthetic","sampled_at_unix":1000}'
    cuda=[
      (None,now),(b"",now),(b" ",now),(b"{}",now),(b"[]",now),(b"null",now),(b"true",now),
      (raw,now),(raw,1300),(raw,1301),(raw,999),
      (b'{"sampled_at_unix":1000}',now),(b'{"sampled_at_unix":1000}',1301),
      (b'{"sampled_at_unix":1000,"ready":false,"reason":"synthetic"}',now),
      (b'{"sampled_at_unix":1000,"ready":{"synthetic":1},"reason":[1,2],"extra":{"z":1,"a":2,"z":3}}',now),
      (b'{"sampled_at_unix":1000,"ready":{"synthetic":1},"reason":[1,2],"extra":{"z":1,"a":2,"z":3}}',1301),
      (b'{"sampled_at_unix":"1000"}',now),(b'{"sampled_at_unix":1000.0}',now),(b'{"sampled_at_unix":1e3}',now),
      (b'{"sampled_at_unix":true}',now),(b'{"sampled_at_unix":null}',now),
      (b'{"sampled_at_unix":-0}',0),(b'{"sampled_at_unix":0}',0),
      (b'{"sampled_at_unix":9223372036854775808}',now),
      (b'{"sampled_at_unix":-9223372036854775809}',now),
      (b'{"sampled_at_unix":9223372036854775807}',2**63-1),
      (b'{"sampled_at_unix":-9223372036854775808}',-2**63),
      (b'{"sampled_at_unix":-9223372036854775808}',2**63-1),
      (b'{"sampled_at_unix":9223372036854775807}',-2**63),
      (b'{"sampled_at_unix":"bad","sampled_at_unix":1000,"ready":false,"ready":true}',now),
      (b'{"sampled_at_unix":1000,"sampled_at_unix":null}',now),
      (b'{"sampled_at_unix\\u0000":1000}',now),
      (b'{"\\u0073ampled_at_unix":1000}',now),
      (b'{"sampled_at_unix":1000,"extra":{"z":1,"z":2,"a\\u0000":3}}',now),
      (b'{"sampled_at_unix":1000,"extra":"\xff"}',now),
      (b'{"sampled_at_unix":1000,"extra":"\\ud800"}',now),
      (b'{"sampled_at_unix":1000,"extra":"\0"}',now),
      (b'{"sampled_at_unix":1000,"extra":NaN}',now),(b'{"sampled_at_unix":1000,}',now),
      (raw+b" trailing",now),
      (obj({"sampled_at_unix":1000,"extra":"中文😀\u2028"}),now),
    ]
    for n in (4095,4096,4097,8192):cuda.append((raw+b" "*(n-len(raw)),now))
    cuda.append((raw+b" "*(4096-len(raw))+b"\xff",now))
    for depth in (125,126,127,128,129):
        cuda.append((b'{"sampled_at_unix":1000,"extra":'+b'['*depth+b'0'+b']'*depth+b'}',now))
    key=[]
    for profile in ({},{'use_intel_gpu':False},{'use_intel_gpu':True},{'use_intel_gpu':1},{'use_intel_gpu':'true'},None,[],True):
        for env in (None,b"",b" \t\n",b"/dev/dri/renderD129",b" /dev/dri/renderD129 ",b"badpath",b"\xff","\u3000\u0085".encode(),"中文".encode()):
            key.append((obj(profile),env))
    key += [(b'{"use_intel_gpu":false,"use_intel_gpu":true}',b"/dev/dri/renderD130"),
            (b'{"use_intel_gpu":true,"use_intel_gpu":false}',b"/dev/dri/renderD130"),
            (b'{"use_intel_gpu\\u0000":true}',b"/dev/dri/renderD130"),
            (b'{"\\u0075se_intel_gpu":true}',b"/dev/dri/renderD130")]
    env={"PATH":os.environ["PATH"]}
    with tempfile.TemporaryDirectory(prefix="vr-readiness-",dir="/tmp") as td:
        root=Path(td);(root/".vr_readiness_fixture").write_text("synthetic-only")
        source=root/"oracle.rs";source.write_text(ORACLE);rust=root/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={lib}","-L",f"dependency={lib.parent}","-o",str(rust)],check=True)
        path=root/"synthetic.json"
        for i,(data,stamp) in enumerate(cuda):
            path.unlink(missing_ok=True)
            if data is not None:path.write_bytes(data)
            argv=["cuda",str(path),str(stamp)]
            a=json.loads(subprocess.check_output([str(rust),*argv],env=env))
            b=json.loads(subprocess.check_output([str(C),*argv],env=env))
            assert a==b,(i,a,b)
        # Original reads whole file into a UTF-8 String first. Bounded C
        # truncates at 4097 before later invalid byte, so both return ready
        # null but reasons differ. Document exact conservative divergence.
        path.write_bytes(raw+b" "*(4097-len(raw))+b"\xff")
        argv=["cuda",str(path),str(now)]
        a=json.loads(subprocess.check_output([str(rust),*argv],env=env))
        b=json.loads(subprocess.check_output([str(C),*argv],env=env))
        assert a=={"ready":None,"reason":"probe_not_available"} and b=={"ready":None,"reason":"invalid_probe"}
        for i,(profile,value) in enumerate(key):
            data=frame(profile)+frame(value)
            a=json.loads(subprocess.check_output([str(rust),"key"],input=data,env=env))
            b=json.loads(subprocess.check_output([str(C),"key"],input=data,env=env))
            assert a==b,(i,a,b)
        # Synthetic adapter refuses unmarked or symlinked fixture path,
        # without reading any other actual file.
        path.unlink();path.symlink_to(source)
        assert json.loads(subprocess.check_output([str(C),"cuda",str(path),str(now)],env=env))=={"ready":None,"reason":"probe_not_available"}
        path.unlink();path.write_bytes(raw);(root/".vr_readiness_fixture").unlink()
        assert json.loads(subprocess.check_output([str(C),"cuda",str(path),str(now)],env=env))=={"ready":None,"reason":"probe_not_available"}
    print(f"PASS {len(cuda)} exact original CUDA synthetic file projections, {len(key)} Intel cache key vectors; one conservative oversized/late invalid UTF8 reason divergence")
if __name__=="__main__":main()
