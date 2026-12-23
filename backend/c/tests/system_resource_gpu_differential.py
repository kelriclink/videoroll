#!/usr/bin/env python3
"""Exact source-extracted Rust and dormant C GPU public projections.
Synthetic byte buffers only; no child/device/host process/DB/API access.
Intel reference is the exact stream inner loop with an already buffered
prefix; actual asynchronous chunk arrivals/timeout remain separate.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_gpu_test"
SRC=(REPO/"rust/src/system_resources.rs").read_text()
ROWS=SRC[SRC.index("fn nvidia_rows("):SRC.index("// Driver interrogation")]
ENGINE=SRC[SRC.index("fn pmu_engines("):SRC.index("/// The first intel_gpu_top")]
START=SRC.index("            loop {\n                while offset")
INNER=SRC[START:SRC.index("        }\n    })",START)]
PROCS=SRC[SRC.index("    let mut processes=Vec::new();"):SRC.index("    let value=json!({\"sampled_at\":chrono::Utc::now(),\"devices\"")]
ORIGINAL="let command=fs::read(format!(\"/proc/{pid}/cmdline\")).await.unwrap_or_default();"
assert ORIGINAL in PROCS
PROCS=PROCS.replace(ORIGINAL,r'let command=match pid{1=>b"synthetic CUDA_ASR".to_vec(),2=>b"synthetic Demucs MOSS".to_vec(),3=>b"synthetic resident".to_vec(),4=>b"x\xffmoss".to_vec(),_=>Vec::new()};')
ORACLE=r'''
use serde_json::{Value,json};
use std::io::Read;
''' + ROWS + ENGINE + r'''
fn buffered_pmu(raw:&[u8])->Option<Vec<Value>>{
 if raw.len()>512*1024{return None;}
 let(mut offset,mut seen)=(0,0);
''' + INNER + r'''
 None
}
fn nvidia(gpu:Option<String>,procs:Option<String>)->Value{
 let Some(gpu)=gpu else{return Value::Null};
''' + PROCS + r'''
 json!({"devices":nvidia_rows(&gpu),"processes":processes})
}
fn frame(raw:&mut &[u8])->Option<String>{
 let len=u32::from_be_bytes(raw[..4].try_into().unwrap());
 *raw=&raw[4..];
 if len==u32::MAX{return None;}
 let n=len as usize;let data=raw[..n].to_vec();*raw=&raw[n..];
 if n>128*1024{return None;}
 String::from_utf8(data).ok()
}
fn main(){
 let args:Vec<String>=std::env::args().collect();
 let mut bytes=Vec::new();std::io::stdin().read_to_end(&mut bytes).unwrap();
 if args[1]=="intel"{println!("{}",json!(buffered_pmu(&bytes)));}
 else {let mut buf=bytes.as_slice();let gpu=frame(&mut buf);let procs=frame(&mut buf);println!("{}",nvidia(gpu,procs));}
}
'''
def frame(raw):return (0xffffffff).to_bytes(4,"big") if raw is None else len(raw).to_bytes(4,"big")+raw
def pmu(second,first=b"{}"):return b"["+first+b","+second+b"]"
def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert lib.is_file()
    base=b"0, Synthetic V100, 32768, 8192, 24576, 57, 65, 111.2\n1, GPU, 8192, 0, 8192, N/A, N/A, N/A\n"
    processes=b"1, 32\n2, 64\n3, 128\n4, 1\n9, 2\n"
    nvidia=[
       (base,processes),(None,processes),(b"",processes),(base,None),(base,b""),
       (b"invalid\n1,GPU,1,2,3,4,5,6,too many\n3,GPU,1,2,3,4,5\n",b"invalid\n1,2,3\n"),
       (b"+4294967295, ,1e2,+2,.5,101, -0.0,1.\n4294967296,x,1,2,3,4,5,6\n-1,x,1,2,3,4,5,6",
        b"+4294967295,+18446744073709551615\n4294967296,1\n1,18446744073709551616\n1,-1\n0,0"),
       (b"0, GPU, NaN, inf, -inf, -1,1e999,0x1p3\n1, X,1_000,1e-999,1.7976931348623157e308,-0,2e-5,0\n",processes),
       ("\u3000+1\u3000,\u0085中文😀\u00a0, 1 , 2 , 3 , 4 , 5 , +6\r\n".encode(),"\u30001,\u00a02\u3000\r\n".encode()),
       (b"0, synthetic\0name,1,2,3,4,5,6\n",b"1,2\0\n2,2"),
       (b"0,\xff,1,2,3,4,5,6",processes),(base,b"1,2\xff"),
       (base,b"bad\n"*63+b"1,8\n2,9\n"),(base,b"1,1\n"*65),
       (b" "*131072,processes),(b" "*131073,processes),(base,b" "*131072),(base,b" "*131073),
       (b"0, GPU, 0, 0, 0, 0, 0, 0\r\n1, X, 2, 3, 4, 5, 6, 7\r",b"3,1\r\n1,2\r"),
    ]
    valid=b'{"engines":{"Video":{"busy":25.5,"unit":"%"},"Render":{"busy":100,"unit":"%"},"bad":{"busy":101,"unit":"%"},"other":{"busy":1,"unit":"Hz"}},"clients":[{"pid":123,"private":"sentinel"}]}'
    intel=[
      pmu(valid),pmu(valid,b'{"engines":{"init":{"unit":"%","busy":1}}}'),b"{}"+valid,
      pmu('{"engines":{"z":{"unit":"%","busy":0},"a":{"unit":"%","busy":100},"中":{"unit":"%","busy":42},"😀":{"unit":"%","busy":1}}}'.encode()),
      pmu(b'{"engines":{"x":{"unit":"%","busy":1},"x":{"unit":"%","busy":2},"y":{"unit":"Hz","unit":"%","busy":3,"busy":4}}}'),
      pmu(b'{"engines":{"x":{"unit":"%","busy":1}},"engines":{"a":{"unit":"%","busy":2}}}'),
      pmu(b'{"engines":{"x":{"unit":"%","busy":1},"x":{"unit":"Hz","busy":2}}}'),
      pmu(b'{"engines":{"a":{"unit":"%","busy":"12"},"b":{"unit":"%","busy":true},"c":{"unit":"%","busy":-0.0},"d":{"unit":"%","busy":-1},"e":{"unit":"%","busy":100.0001},"f":{"unit":"%","busy":0}}}'),
      pmu(b'{"engines":{"a":{"unit":"%","busy":null},"b":null,"c":{"unit":1,"busy":5},"d":{"unit":"%%","busy":5}}}'),
      pmu(b'{"engines":{"a\\u0000":{"unit":"%","busy":5},"a":{"unit":"%","busy":7},"\\u0061":{"unit":"%","busy":8}}}'),
      pmu(b'{}'),pmu(b'null'),pmu(b'{"engines":[]}'),pmu(b'{"engines":{}}'),
      b"",b" ",b"[",b"[{}",b"[{},",b"[{},"+valid[:-1],b"[{},bad]",
      b"["+valid+b"]",b"[{}, "+valid+b", malformed ignored",b"[{}, "+valid+b"\xff",
      b"[\xff,"+valid,b"[{}, {\x22engines\x22:{\x22a\xff\x22:{\x22unit\x22:\x22%\x22,\x22busy\x22:1}}}]",
      b"[,]"+valid,b"true"+valid,b"truefalse"+valid,b"1 "+valid,b"1"+valid,b'"init"'+valid,
      b"\f[{},\f"+valid,b"\v[{},"+valid,
      pmu(b'{"engines":{"x":{"unit":"%","busy":1e999}}}'),
      pmu(b'{"engines":{"x":{"unit":"%","busy":1e-999}}}'),
    ]
    for depth in (125,126,127,128,129,1000):
        intel.append(pmu(valid,b'{"x":'+b'['*depth+b'0'+b']'*depth+b'}'))
    raw=pmu(valid)
    for n in (524287,524288,524289):intel.append(b' '*(n-len(raw))+raw)
    env={"PATH":os.environ["PATH"]}
    with tempfile.TemporaryDirectory(prefix="vr-gpu-projection-oracle-") as td:
        source=Path(td)/"oracle.rs";source.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={lib}","-L",f"dependency={lib.parent}","-o",str(rust)],check=True)
        for kind,vectors in (("nvidia", [frame(a)+frame(b) for a,b in nvidia]),("intel",intel)):
            for i,raw in enumerate(vectors):
                a=json.loads(subprocess.check_output([str(rust),kind],input=raw,env=env))
                b=json.loads(subprocess.check_output([str(C),kind],input=raw,env=env))
                assert a==b,(kind,i,a,b)
                assert "sentinel" not in str(b) and "clients" not in str(b) and "cmdline" not in str(b)
    print(f"PASS {len(nvidia)} exact original NVIDIA CSV/role DTO and {len(intel)} Intel second-buffered-object projections; no GPU/host/user data")
if __name__=="__main__":main()
