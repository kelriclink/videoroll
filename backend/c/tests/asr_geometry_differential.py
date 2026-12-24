#!/usr/bin/env python3
"""Original pure ASR geometry/key presence/equality; no actual media or identity hashes."""
import itertools
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
SRC=(ROOT/"rust/src/media/asr.rs").read_text()
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_asr_geometry_fixture"
assert sys.argv[1:]==["--fixture-netns"]
def extract(a,b,after=0):
    p=SRC.index(a,after);return SRC[p:SRC.index(b,p)]
consts=extract("const WINDOW:","const OVERLAP:")+SRC[SRC.index("const OVERLAP:"):].splitlines()[0]+"\n"
identity=extract("fn asr_semantic_identity(","#[test]")
direct=extract("fn original_external_input(","async fn convert_audio(")
duration=extract("    if !duration.is_finite()","    let mut profile =")
duration=duration.replace('return Err(AppError::Invalid(\n            "ASR duration is invalid or exceeds 48 hours".into(),\n        ));','return json!({"ok":true,"error":"ASR duration is invalid or exceeds 48 hours"});')
window=extract("    let (window, overlap) = if config.local_asr","    let mut asr_identity_inputs")
window=window.replace('config\n        .asr_endpoint\n        .as_deref()\n        .and_then(|v| Url::parse(v).ok())\n        .is_some_and(|v| v.host_str() == Some("api.groq.com"))','groq_endpoint(config)')
count=extract("    let stride = window - overlap;","    original_progress(")
slot=extract("        for index in 0..count {","            let checkpoint = workspace.join(")
cached_start=SRC.index("            let cached = fs::read(&checkpoint)")
check=extract(".filter(|row| {","            let (rows, words, vad_spans, language)",cached_start)
upgrade=extract("                if cached.fingerprint != asr_identity {","                    cached.fingerprint = asr_identity.clone();",cached_start)
rust=r'''
use serde_json::{Value,json};
use std::io::{self,BufRead};
struct Config{local_asr:Option<()>,cloudflare_asr:bool,groq:bool,asr_request_options:Option<()>}
fn groq_endpoint(c:&Config)->bool{c.groq}
fn b(x:f64)->String{format!("{:016x}",x.to_bits())}
'''
rust+=consts+identity+direct+r'''
fn geometry(v:&Value)->Value{
 let flags=v["flags"].as_array().unwrap();let flag=|i:usize|flags[i].as_bool().unwrap();
 let c=Config{local_asr:flag(0).then_some(()),cloudflare_asr:flag(1),groq:flag(2),asr_request_options:flag(3).then_some(())};
 let config=&c;
 let duration=v["duration_ms"].as_i64().unwrap() as f64/1000.;
'''
rust+=duration+window+count+r'''
 let mut slots=vec![Value::Null;v["indices"].as_array().unwrap().len()];
'''
rust+=slot+r'''
    for (i,id) in v["indices"].as_array().unwrap().iter().enumerate(){
      if id.as_u64().unwrap() as usize==index{slots[i]=json!([b(start),b(seconds),offset_ms]);}
    }
 }
 json!({"ok":true,"window":b(window),"overlap":b(overlap),"stride":b(stride),"count":count,
        "direct":original_external_input(config),"wav":original_wav_input(config),"slots":slots})
}
fn identity(v:&Value)->Value{
 let shape=v["shape"].as_u64().unwrap();let presence=v["presence"].as_u64().unwrap();
 let keys=["compute_type","cpu_threads","num_workers","gpu_burst","num_beams"];
 let mut value=json!({"fictional":true});
 match shape{0=>{},1=>{value["local_asr"]=Value::Null;},2=>{value["local_asr"]=json!(true);},_=>{
   let mut local=json!({});match shape{4=>{local["engine"]=json!("openvino");},5=>{local["engine"]=json!("OpenVINO");},6=>{local["engine"]=json!(true);},_=>{}}
   for(i,k)in keys.iter().enumerate(){if presence&(1<<i)!=0{local[k]=json!(i);}}
   value["local_asr"]=local;
 }}
 let projected=asr_semantic_identity(value);
 assert_eq!(projected["fictional"],true);
 let mut mask=0;
 for(i,k)in keys.iter().enumerate(){if projected["local_asr"].get(k).is_some(){mask|=1<<i;}}
 json!({"ok":true,"presence":mask})
}
struct Fake{revision:u32,offset_ms:u64,fingerprint:String}
fn equality(v:&Value)->Value{
 let marker=|name:&str|format!("fictional{}",v[name].as_u64().unwrap());
 let offset_ms=v["offset"].as_u64().unwrap();
 let asr_identity=marker("semantic");let legacy_asr_identity=marker("legacy");
 let row=Fake{revision:v["revision"].as_u64().unwrap() as u32,offset_ms:v["cached_offset"].as_u64().unwrap(),fingerprint:marker("marker")};
 let cached=Some(row)
'''
rust+=check+r'''
 let mut result=0;
 if let Some(cached)=cached{
   result=1;
'''
rust+=upgrade+r'''
     result=2;
   }
 }
 json!({"ok":true,"match":result})
}
fn main(){for line in io::stdin().lock().lines(){
 let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
 let result=match v["mode"].as_str().unwrap(){"geometry"=>geometry(&v),"identity"=>identity(&v),"equality"=>equality(&v),_=>panic!()};
 println!("{}",result);
}}
'''
cases=[]
def item(mode,**kwargs):return dict(fixture="asr-fictional-1",mode=mode,**kwargs)
for flags in itertools.product([False,True],repeat=4):
 local,cloud,groq,ext=flags
 direct=not local and not cloud and not groq and ext
 window=120000 if local else 30000 if cloud else 45000
 stride=115000 if local else 30000 if cloud else 40000 if groq else 41000
 for ms in sorted(set([-1,0,1,999,1000,1001,window-1,window,window+1,window+stride-1,window+stride,window+stride+1,window+23*stride-1,window+23*stride,window+23*stride+1,172799999,172800000,172800001])):
  count=1 if direct or ms<=window else 1+(ms-window+stride-1)//stride
  indices=[0,1,2,max(count-2,0),max(count-1,0),count,count+1,100000,0]
  cases.append(item("geometry",duration_ms=ms,flags=flags,indices=indices))
rng=random.Random(591)
for _ in range(200):
 flags=tuple(rng.choice([False,True]) for _ in range(4));ms=rng.randint(1,172800000)
 cases.append(item("geometry",duration_ms=ms,flags=flags,indices=[0,1,2,3,7,99,199,499,1024,4095,5759,5760]))
for shape in range(7):
 for presence in (range(32) if shape>=3 else [0]):
  cases.append(item("identity",shape=shape,presence=presence))
for r,off_equal,m,s,l in itertools.product([0,7,8,9,4294967295],[False,True],range(3),range(3),range(3)):
 cases.append(item("equality",revision=r,cached_offset=18446744073709551615 if off_equal else 0,offset=18446744073709551615,marker=m,semantic=s,legacy=l))
holds=[
 item("identity",shape=7,presence=0),item("identity",shape=0,presence=1),item("identity",shape=4,presence=32),
 item("geometry",duration_ms=1,flags=[True,True,True],indices=[]),
 item("geometry",duration_ms=1,flags=[False]*4,indices=[100001]),
 item("geometry",duration_ms=1,flags=[False]*4,indices=[0]*65),
 item("geometry",duration_ms=1.5,flags=[False]*4,indices=[]),
 item("equality",revision=8,cached_offset=0,offset=0,marker=3,semantic=1,legacy=2),
 item("equality",revision=4294967296,cached_offset=0,offset=0,marker=0,semantic=1,legacy=2),
 dict(fixture="arbitrary",mode="identity",shape=4,presence=31),
]
def run(exe,values):
 data="".join(json.dumps(v,separators=(",",":"))+"\n" for v in values)
 result=subprocess.run([str(exe)],input=data,text=True,capture_output=True,check=True,timeout=90)
 return [json.loads(x) for x in result.stdout.splitlines()]
with tempfile.TemporaryDirectory(prefix="asr-fictional-") as tmp:
 p=Path(tmp);(p/"oracle.rs").write_text(rust)
 rlib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"])
 subprocess.run(["rustc","--edition","2024","-L","dependency="+str(rlib.parent),"--extern","serde_json="+str(rlib),str(p/"oracle.rs"),"-o",str(p/"oracle")],check=True,timeout=90)
 want=run(p/"oracle",cases);got=run(DRIVER,cases)
 assert len(got)==len(want)==len(cases)
 for i,(a,b) in enumerate(zip(got,want)):
  assert a==b,(i,cases[i],a,b)
 assert all(x=={"ok":False} for x in run(DRIVER,holds))
 print("Fictional ASR geometry/identity/equality exact cases:",len(cases),"slot observations:",sum(len(v.get("slots",[])) for v in got),"holds:",len(holds))
