#!/usr/bin/env python3
"""Source-extracted original mapping/decode + virtual FIFO oracle, no actual requests."""
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
SRC = ROOT / "rust/src/media/index_translate.rs"
DRIVER = ROOT / "backend/c/.deps/cmake-debug/vr_index_event_fixture"
assert sys.argv[1:] == ["--fixture-netns"]
source = SRC.read_text()
def take(a,b):
    return source[source.index(a):source.index(b,source.index(a))]
orig = take("fn take(input:", "pub fn context(")
orig += take("pub fn mapping(", "async fn call(")
orig += take("#[derive(Clone, Copy, Debug)]\nstruct Window", "pub async fn translate(")
shape = take("    if start >= end", "    let opts =")
shape = shape.replace("source.len()", "source_len")
clamp = source[source.index("self.context_chars.clamp("):].split(";",1)[0]
clamp = clamp.replace("self.context_chars","context")
queue = take("    let mut pending = VecDeque::", "        let msgs =")
queue = queue.replace("opts.context_chars",clamp)
tail = take("        match result {", "#[cfg(test)]")
tail = tail.replace('                tracing::debug!(error=%err,start=window.start,end=window.end,\n                    "Index split malformed batch");\n',"")
tail = tail.replace('                tracing::debug!(error=%err,"Index retry single line with smaller context");\n',"")
rust = r'''
use serde_json::{Value,json};
use std::collections::{BTreeMap,VecDeque};
use std::io::{self,BufRead};
#[derive(Debug)] enum AppError{Invalid(String),Unavailable(String),Held}
type AppResult<T>=Result<T,AppError>;
'''
rust += orig
rust += r'''
fn virtual_queue(source_len:usize,start:usize,end:usize,context:usize,events:&[Value],trace:&mut Vec<Value>)->AppResult<Vec<String>>{
let mut cursor=0;
'''
rust += shape + queue
rust += r'''
        let event=events.get(cursor).ok_or(AppError::Held)?;cursor+=1;
        trace.push(json!([window.start,window.end,window.context_chars,window.tries]));
        let result=match event["kind"].as_str(){
          Some("envelope")=>decode_envelope(event["value"].clone(),window.start,window.end),
          Some("fictional-error")=>Err(AppError::Unavailable("fictional event error".into())),
          _=>return Err(AppError::Held),
        };
'''
rust += tail
rust += r'''
fn diagnostic(v:Value)->Value{
 let s=v["start"].as_u64().unwrap() as usize;
 let e=v["end"].as_u64().unwrap() as usize;
 let l=v["source_len"].as_u64().unwrap() as usize;
 let mut trace=vec![];
 let queue=v["mode"]=="queue";
 let out:AppResult<Value>=if queue{
  virtual_queue(l,s,e,v["context"].as_u64().unwrap() as usize,v["events"].as_array().unwrap(),&mut trace).map(|v|json!(v))
 }else if v["mode"]=="map"{
  mapping(&v["value"],s,e).map(|m|json!(m.into_iter().collect::<Vec<_>>()))
 }else{
  decode_envelope(v["value"].clone(),s,e).map(|m|json!(m.into_iter().collect::<Vec<_>>()))
 };
 let mut o=match out{
  Ok(rows)=>json!({"status":"ok","rows":rows}),
  Err(AppError::Invalid(e))=>json!({"status":"invalid","error":e}),
  Err(AppError::Unavailable(e))=>json!({"status":"unavailable","error":e}),
  Err(AppError::Held)=>json!({"status":"held"}),
 };
 if queue && !(s>=e||e>l||e-s>50){o["trace"]=json!(trace)}
 o
}
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();println!("{}",diagnostic(v));}}
'''
cases=[]
def add(mode,value=None,s=0,e=3,l=100,**kw):
    v=dict(fixture="index-fictional-v1",mode=mode,start=s,end=e,source_len=l,**kw)
    if mode!="queue":v["value"]=value
    cases.append(v)
def env(v):
    return {"choices":[{"message":{"content":v}}]}
def envelope(v):return dict(kind="envelope",value=env(json.dumps(v,ensure_ascii=False)))
err={"kind":"fictional-error"}
empty=envelope({"translations":[]})
def rows(*indices):return envelope({"translations":[{"idx":i,"text":" 标记\0🙂 "+str(i)+" "} for i in indices]})
fence=chr(96)*3
variants=[
 None,[],{}, {"translations":[],"1":"ignored"}, {"translations":{},"1":"ignored"},
 {"translations":None,"1":" marker "},{"1":{"text":" nested "},"2":"键","3":{"text":None}},
 {"idx":1,"text":"直接"},{"idx":1,"text":None,"translation":"fallback suppressed"},
 {"translation":"single marker"},{"":"x","idx":1,"text":"suppressed"},
 {"translations":{"+1":"first","01":"duplicate"}},
 {"translations":{"2":"二","1":"一","3":{"text":"三"}}},
 {"translations":[{"idx":1,"text":" "},{"idx":"01","text":"ok"},{"idx":1,"text":"duplicate"}]},
 {"translations":[{"idx":1,"text":"ok"},{"idx":1,"text":"\u3000"}]},
 {"translations":[{"idx":1,"text":"\x00中🙂"+"字"*8001+"\u3000"}]},
 {"translations":[{"idx":1,"text":"\u0085\u2000\u202f标记\u00a0\u3000"}]},
 {"translations":[{"idx":1,"text":"\x1c标记\x1f"}]},
]
for v in variants:
    add("map",v)
    add("map",v,e=1)
    add("decode",env(json.dumps(v,ensure_ascii=False)))
for idx in [1,0,-1,1.0,1.5,True,False,None,"","1","+1","00","01","+01"," 1","1 ","-1","++1","１","1\0","18446744073709551615","18446744073709551616",18446744073709551615,18446744073709551616]:
    add("map",{"translations":[{"idx":idx,"text":"标记"}]})
for content in [None,1,"","no JSON","{}","[]",fence+"json\n"+'{"1":"x"}'+"\n"+fence,
                fence+'{"1":"x"}','{"1":"x"}'+fence,
                fence+"JSON\n{}"+fence," \u3000"+fence+"json {}"+fence+"\u0085",
                fence+"json"+fence]:
    add("decode",env(content))
add("decode",{"choices":{"0":{"message":{"content":"{\"1\":\"marker\"}"}}}})
add("decode",{})
for width in [1,2,3,4,5,12,49,50]:
    s=9;e=s+width
    for context in [0,999,1000,2999,3000,3001,6000,7000]:
        add("queue",s=s,e=e,context=context,events=[rows(*range(s+1,e+1))])
    add("queue",s=s,e=e,context=6000,events=[empty]+[rows(i) for i in range(s+1,e+1)])
    add("queue",s=s,e=e,context=6000,events=[err]*400)
    add("queue",s=s,e=e,context=3001,events=[empty]*400)
for events in [[err,rows(1),rows(2,3)],[rows(2),empty,rows(3),rows(1)],
               [err,err,err,err,err,rows(3),rows(1)],[err],[empty],[empty,err,empty],
               [err,err,empty],[empty,empty,empty],[rows(1),rows(2),rows(3)],
               [envelope({"translations":{"1":"a","+1":"b"}}),rows(1),rows(2,3)]]:
    add("queue",context=6000,events=events)
for s,e,l in [(0,0,100),(3,2,100),(0,51,100),(10,20,15)]:
    add("queue",s=s,e=e,l=l,context=6000,events=[])
rng=random.Random(571)
for trial in range(100):
    w=rng.randint(1,12);s=rng.randint(0,10);e=s+w
    events=[]
    for _ in range(35):
        if rng.random()<.3:events.append(err)
        else:events.append(rows(*(i for i in range(s+1,e+1) if rng.random()<.45)))
    add("queue",s=s,e=e,context=rng.randrange(800,7000),events=events)
# Explicitly held C-only qualification probes, not source claims.
holds=[
 dict(fixture="wrong",mode="map",start=0,end=1,source_len=1,value={"1":"marker"}),
 dict(fixture="index-fictional-v1",mode="map",start=0,end=0,source_len=1,value={}),
 dict(fixture="index-fictional-v1",mode="map",start=0,end=1,source_len=1001,value={}),
 dict(fixture="index-fictional-v1",mode="decode",start=0,end=1,source_len=1,value=env('{"1":"a","1":"b"}')),
 dict(fixture="index-fictional-v1",mode="decode",start=0,end=1,source_len=1,value=env("["*21+"null"+"]"*21)),
]
def run(exe,inputs):
    data="".join(json.dumps(v,ensure_ascii=False,separators=(",",":"))+"\n" for v in inputs)
    proc=subprocess.run([str(exe)],input=data,text=True,check=True,capture_output=True)
    return [json.loads(x) for x in proc.stdout.splitlines()]
with tempfile.TemporaryDirectory(prefix="index-fictional-") as tmp:
    path=Path(tmp);(path/"oracle.rs").write_text(rust)
    rlib=os.environ["VIDEOROLL_SERDE_JSON_RLIB"]
    subprocess.run(["rustc","--edition","2024","-Awarnings","-L","dependency="+str(Path(rlib).parent),"--extern","serde_json="+rlib,str(path/"oracle.rs"),"-o",str(path/"oracle")],check=True)
    wanted=run(path/"oracle",cases);got=run(DRIVER,cases)
    assert len(got)==len(wanted)==len(cases)
    for i,(a,b) in enumerate(zip(got,wanted)):
        assert a==b,(i,str(cases[i])[:600],str(a)[:500],str(b)[:500])
    for got in run(DRIVER,holds):assert got["status"]=="held",got
print("Index fictional mapping/FIFO source exact cases:",len(cases),"holds:",len(holds),"virtual events:",sum(len(v.get("trace",[])) for v in wanted))
