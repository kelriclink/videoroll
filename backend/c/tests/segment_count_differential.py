#!/usr/bin/env python3
"""Original fallback counter oracle, generated fictional scalar markers only."""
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
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_segment_count_fixture"
assert sys.argv[1:]==["--fixture-netns"]
def extract(a,b):
 p=SRC.index(a);return SRC[p:SRC.index(b,p)]
chunks=extract("fn external_text_chunks(","fn external_whisper_response(")
fallback=extract("    let fallback = |item: &Value","    // A provider may return")
fallback=fallback.replace("|item: &Value,","|item: &Option<AsrSegment>,")
fallback=fallback.replace("let Ok(segment) = serde_json::from_value::<AsrSegment>(item.clone()) else {","let Some(segment) = item.clone() else {")
segment=extract("#[derive(Debug, Deserialize)]\nstruct AsrSegment","#[derive(Debug, Deserialize)]\nstruct AsrResponse")
segment=segment.replace("#[derive(Debug, Deserialize)]","#[derive(Clone)]").replace("    #[serde(default)]\n","")
rust=r'''
use serde_json::{Value,json};
use std::io::{self,BufRead};
const MARKERS:[char;24]=['x','中','🙂','\0','.',',','。','！','？','!','?','；',';','：',':',' ','\t','\n','\u{85}','\u{2000}','\u{3000}','\u{a0}','\u{200b}','\u{1c}'];
fn bit(v:f64)->String{format!("{:016x}",v.to_bits())}
fn weight(t:&str)->usize{t.chars().filter(|c|!c.is_whitespace()).count().max(1)}
'''
rust+=segment+chunks+r'''
fn diagnostic(v:&Value)->Value{
 let text:String=v["markers"].as_array().unwrap().iter().map(|x|MARKERS[x.as_u64().unwrap() as usize]).collect();
 let max_chars=v["max_chars"].as_u64().unwrap() as usize;
 if v["mode"]=="chunks"{return json!({"ok":true,"rows":external_text_chunks(&text,max_chars).iter().map(|t|json!([t.chars().count(),weight(t)])).collect::<Vec<_>>()})}
 let sec=|k:&str|v[k].as_i64().unwrap() as f64/1000.;
 let max_seconds=sec("max_seconds_ms");let audio_duration=sec("duration_ms");
 let mask=v["quality"].as_u64().unwrap();
 let q=|bit:u64| (mask&(1<<bit)!=0).then_some(0.25+bit as f64);
 let segment=v["decoded"].as_bool().unwrap().then(||AsrSegment{
  start:sec("start_ms"),end:sec("end_ms"),text,
  no_speech_prob:q(0),avg_logprob:q(1),compression_ratio:q(2),confidence:q(3)
 });
 let mut out=Vec::new();
'''
rust+=fallback+r'''
 fallback(&segment,&mut out);
 let rows=out.into_iter().map(|s|{
  let values=[s.no_speech_prob,s.avg_logprob,s.compression_ratio,s.confidence];
  let mut m=0;for(i,q)in values.iter().enumerate(){if let Some(x)=q{assert_eq!(*x,0.25+i as f64);m|=1<<i;}}
  json!([s.text.chars().count(),weight(&s.text),bit(s.start),bit(s.end),m])
 }).collect::<Vec<_>>();
 json!({"ok":true,"rows":rows})
}
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();println!("{}",diagnostic(&v));}}
'''
cases=[]
def item(mode,m,limit=10,**kw):
 return dict(fixture="segment-fictional-1",mode=mode,markers=m,max_chars=limit,**kw)
def chunks_case(m,limit=10):cases.append(item("chunks",m,limit))
def fall(m,limit=10,sec=1000,start=0,end=10000,duration=10000,decoded=True,quality=15):
 cases.append(item("fallback",m,limit,max_seconds_ms=sec,start_ms=start,end_ms=end,duration_ms=duration,decoded=decoded,quality=quality))
samples=[[],[15]*10,[18,20,16],list(range(24)),[3]*41,[22]*21,[23]*21,[4]*31,[5]*31,
         [0]*8+[6]+[1]*2,[0]*8+[6]+[2],
         [0]*9+[6]+[2],[0]*4+[6]+[1]*3+[14]+[2]*5,
         [0]*30+[15]+[1]*31,[15,16,0,17,20,1,21],
         [0]*9+[15,16]+[1]*9,[0]*10+[15]+[1]*10,
         [0]*50+[15]+[1],[0]*50,[15]+[0]*20+[18]+[15]*4,
         [6,7,8,9,10,11,12,13,14]*15]
for ch in range(24):
 samples.append([ch]*9+[0]*3+[ch]*3)
for m in samples:
 for maxchars in [10,11,20,120,500]:
  chunks_case(m,maxchars)
  fall(m,maxchars,quality=len(m)%16)
  fall(m,maxchars,sec=30000,quality=len(m)%16)
for n,maxchars,sec in itertools.product([1,19,20,21,100,101,1000,1001],[10,50,500],[1000,12000,30000]):
 for delta in [-1,0,1]:
  fall([0]*n,maxchars,sec,start=100,end=100+2*sec+delta,duration=100000,quality=n%16)
for q in range(16):
 for start,end,dur,decoded in [(-50,5000,4000,True),(-50,-10,4000,True),(10,0,4000,True),
                              (4001,5000,4000,True),(0,5000,0,True),(0,5000,-1,True),
                              (0,5000,5000,False),(0,1,1,True),(0,172800000,172800000,True)]:
  fall([0]*20+[6]+[15]+[1]*41+[3],10,1200,start,end,dur,decoded,q)
rng=random.Random(610)
for _ in range(300):
 n=rng.randrange(150);m=[rng.randrange(24) for _ in range(n)];limit=rng.randrange(10,80)
 chunks_case(m,limit)
 fall(m,limit,rng.randrange(1000,30001),rng.randrange(-1000,20000),rng.randrange(0,80000),rng.randrange(1,80000),True,rng.randrange(16))
chunks_case([0]*4096,10);fall([0]*4096,10)
holds=[
 item("chunks",[0],9),item("chunks",[0],501),item("chunks",[24]),item("chunks",["text"]),item("chunks",[0]*4097),
 item("fallback",[0],10,max_seconds_ms=999,start_ms=0,end_ms=1,duration_ms=1,decoded=True,quality=0),
 item("fallback",[0],10,max_seconds_ms=30001,start_ms=0,end_ms=1,duration_ms=1,decoded=True,quality=0),
 item("fallback",[0],10,max_seconds_ms=1000,start_ms=-172800001,end_ms=1,duration_ms=1,decoded=True,quality=0),
 item("fallback",[0],10,max_seconds_ms=1000,start_ms=0,end_ms=1,duration_ms=1,decoded=True,quality=16),
 item("fallback",[0],10,max_seconds_ms=1000,start_ms=0,end_ms=1,duration_ms=1,decoded="true",quality=0),
]
def run(exe,values):
 data="".join(json.dumps(v,separators=(",",":"))+"\n" for v in values)
 p=subprocess.run([str(exe)],input=data,text=True,capture_output=True,check=True,timeout=90)
 return [json.loads(x) for x in p.stdout.splitlines()]
with tempfile.TemporaryDirectory(prefix="segment-fictional-") as t:
 p=Path(t);(p/"oracle.rs").write_text(rust)
 rlib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"])
 subprocess.run(["rustc","--edition","2024","-L","dependency="+str(rlib.parent),"--extern","serde_json="+str(rlib),str(p/"oracle.rs"),"-o",str(p/"oracle")],check=True,timeout=90)
 want=run(p/"oracle",cases);got=run(DRIVER,cases)
 assert len(got)==len(want)==len(cases)
 for i,(a,b) in enumerate(zip(got,want)):
  assert a==b,(i,str(cases[i])[:500],str(a)[:500],str(b)[:500])
 assert all(x=={"ok":False} for x in run(DRIVER,holds))
 print("Fictional segment counts exact cases:",len(cases),"numeric rows:",sum(len(x["rows"]) for x in got),"holds:",len(holds))
