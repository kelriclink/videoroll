#!/usr/bin/env python3
"""Original source-extracted counter-only oracle; fixed fictional markers, no real text."""
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
SRC=(ROOT/"rust/src/media/translation_trace.rs").read_text()
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_trace_counter_fixture"
assert sys.argv[1:]==["--fixture-netns"]
def extract(start,end):
    pos=SRC.index(start)
    return SRC[pos:SRC.index(end,pos)]
consume=extract("    pub(crate) async fn consume(","    async fn flush(")
consume=consume.replace("pub(crate) async fn consume","fn consume").replace("self.flush().await","self.flush()")
consume=consume.replace("self.last.elapsed()","Duration::from_millis(self.now-self.last)")
flush=extract("    async fn flush(","    pub(crate) async fn finish(")
pre=flush[:flush.index("        let result=async{")]
post=flush[flush.index("        // Fail-soft;"):]
flush=pre.replace("async fn flush","fn flush")+"\n        self.flushed=true;\n        let result=if self.flush_ok{Ok(())}else{Err(())};\n"+post.replace("Instant::now()","self.now")
limit=extract("const LIMIT:","pub(crate) struct Trace").strip()
rust=r'''
use serde_json::{Value,json};
use std::{time::Duration,io::{self,BufRead}};
'''
rust+=limit+r'''
struct Trace{agent_output:bool,pending:String,seen:usize,saved:usize,last:u64,now:u64,truncated:bool,done:bool,flush_ok:bool,flushed:bool}
impl Trace{
'''
rust+=consume+flush+r'''
}
fn field(m:&Value)->Option<Value>{
 let k=m[0].as_u64().unwrap();let n=m[1].as_u64().unwrap() as usize;
 match k{0=>None,1=>Some(Value::Null),2=>Some(json!(true)),3=>Some(json!("x".repeat(n))),4=>Some(json!("界".repeat(n))),5=>Some(json!("🙂".repeat(n))),_=>panic!()}
}
fn choice(c:&Value)->Option<Value>{
 match c[0].as_u64().unwrap(){
  0=>None,1=>Some(Value::Null),2=>Some(json!(true)),
  3=>{let mut o=json!({});for (i,k) in [(1,"content"),(2,"reasoning_content"),(3,"reasoning")]{if let Some(x)=field(&c[i]){o[k]=x;}}Some(o)},
  _=>panic!()
 }
}
fn line(e:&Value)->Vec<u8>{
 let mode=e[0].as_u64().unwrap();
 match mode{
 1=>return b" \tdata: [DONE]\r ".to_vec(),2=>return vec![0xff,0xfe],3=>return b"DATA: [DONE]".to_vec(),
 4=>return b"data: {".to_vec(),5=>return b"data: ".to_vec(),_=>{}
 }
 let mut o=json!({});if e[3].as_bool().unwrap(){o["error"]=json!(false);}
 let mut c=json!({});if let Some(d)=choice(&e[5]){c["delta"]=d;}
 if let Some(m)=choice(&e[6]){c["message"]=m;}
 match e[4].as_u64().unwrap(){0=>{o["choices"]=json!([]);},1=>{o["choices"]=json!([c]);},2=>{o["choices"]=json!({"0":c});},_=>panic!()}
 if mode==7{format!("\u{3000}\tdata:\u{0085}{}\u{202f}\r",o).into_bytes()}else{format!("data: {}",o).into_bytes()}
}
fn main(){for input in io::stdin().lock().lines(){
 let v:Value=serde_json::from_str(&input.unwrap()).unwrap();
 let mut t=Trace{agent_output:v["agent"].as_bool().unwrap(),pending:String::new(),seen:0,saved:0,last:0,now:0,truncated:false,done:false,flush_ok:false,flushed:false};
 let mut sn=vec![];
 for e in v["events"].as_array().unwrap(){
  t.now=e[1].as_u64().unwrap()+2000;t.flush_ok=e[2].as_bool().unwrap();t.flushed=false;
  if e[0]==6{t.flush()}else{t.consume(&line(e));}
  sn.push(json!([t.seen,t.saved,t.pending.chars().count(),t.pending.len(),t.truncated,t.done,t.flushed]));
 }
 println!("{}",json!({"ok":true,"snapshots":sn}));
}}
'''
ZERO=[0,0]
ABS=[0,ZERO,ZERO,ZERO]
def marker(k=3,n=1):return [k,n]
def choice(k=3,c=ZERO,p=ZERO,f=ZERO):return [k,c,p,f]
def ev(mode=0,t=0,success=True,error=False,ch=1,d=ABS,m=ABS):return [mode,t,success,error,ch,d,m]
cases=[]
def add(agent,*events):cases.append(dict(fixture="trace-fictional-1",agent=agent,events=events))
for agent in [False,True]:
 for ch in [0,1,2]:
  for dk in [0,1,2,3]:
   for mk in [0,1,2,3]:
    for fieldk in [0,1,2,3,4,5]:
     n=2 if fieldk>=3 else 0
     add(agent,ev(ch=ch,d=choice(dk,marker(fieldk,n),marker(fieldk,n),marker(4,3)),m=choice(mk,marker(5,3),marker(5,3),marker(4,5))),ev(mode=6,t=1000))
 for mode in [1,2,3,4,5,7]:
  add(agent,ev(mode=mode,d=choice(c=marker(),p=marker())),ev(t=1,d=choice(c=marker(4,3),p=marker(4,3))),ev(mode=6,t=2))
 for kind in [3,4,5]:
  for n in [0,1,1023,1024,1025,1365,1366,4095,4096,4097,15999,16000,16001,50000]:
   for success in [True,False]:
    def d(count):return choice(c=marker(kind,count),p=marker(kind,count))
    add(agent,ev(d=d(1)),ev(t=10,success=success,d=d(n)),ev(t=999,d=d(1)),ev(t=1000,d=d(1)),ev(mode=6,t=1001))
 add(agent,ev(error=True,d=choice(c=marker(5,20),p=marker(5,20))),ev(d=choice(c=marker(3,10),p=marker(3,10))),ev(mode=1),ev(t=1000,d=choice(c=marker(4,60),p=marker(4,60))),ev(mode=6,t=1000))
 # failure then refill with same budget; empty selected string triggers pending flush.
 add(agent,ev(success=False,d=choice(c=marker(3,16000),p=marker(3,16000))),ev(t=1,d=choice(c=marker(4,15999),p=marker(4,15999))),ev(t=2,d=choice(c=marker(3,2),p=marker(3,2))),ev(t=1002,d=choice(c=marker(3,0),p=marker(3,0))),ev(mode=6,t=1003))
 add(agent,ev(d=choice(c=marker(),p=marker())),ev(t=500,d=choice(c=marker(3,10),p=marker(3,10))),ev(t=1000,d=choice(c=marker(3,0),p=marker(3,0))),ev(mode=6,t=1001))
rng=random.Random(5801)
for _ in range(120):
 agent=rng.choice([False,True]);now=0;events=[]
 def random_marker():
  k=rng.randrange(6);return marker(k,rng.randrange(20001) if k>=3 else 0)
 def random_choice():return choice(rng.randrange(4),random_marker(),random_marker(),random_marker())
 for i in range(rng.randint(1,50)):
  now+=rng.randrange(1200)
  events.append(ev(rng.choice([0,0,0,1,2,3,4,5,7]),now,rng.choice([False,True]),rng.random()<.1,rng.randrange(3),random_choice(),random_choice()))
 events.append(ev(mode=6,t=now,success=rng.choice([True,False])))
 add(agent,*events)
holds=[
 dict(fixture="bad",agent=True,events=[]),
 dict(fixture="trace-fictional-1",agent="false",events=[]),
 dict(fixture="trace-fictional-1",agent=True,events=[ev(t=5),ev(t=4)]),
 dict(fixture="trace-fictional-1",agent=True,events=[ev(mode=6),ev()]),
 dict(fixture="trace-fictional-1",agent=True,events=[ev(mode=8)]),
 dict(fixture="trace-fictional-1",agent=True,events=[ev(d=choice(c=[3,50001]))]),
 dict(fixture="trace-fictional-1",agent=True,events=[ev(d=choice(c=[0,1]))]),
 dict(fixture="trace-fictional-1",agent=True,events=[ev(ch=3)]),
 dict(fixture="trace-fictional-1",agent=True,events=[ev(d=choice(c=["arbitrary text",0]))]),
 dict(fixture="trace-fictional-1",agent=True,events=[ev()]*257),
 dict(fixture="trace-fictional-1",agent=True,events=[ev(t=86400001)]),
]
def run(exe,values):
 data="".join(json.dumps(v,separators=(",",":"))+"\n" for v in values)
 result=subprocess.run([str(exe)],input=data,text=True,capture_output=True,check=True,timeout=90)
 return [json.loads(x) for x in result.stdout.splitlines()]
with tempfile.TemporaryDirectory(prefix="trace-counter-fictional-") as t:
 p=Path(t);(p/"oracle.rs").write_text(rust)
 rlib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"])
 subprocess.run(["rustc","--edition","2024","-L","dependency="+str(rlib.parent),"--extern","serde_json="+str(rlib),str(p/"oracle.rs"),"-o",str(p/"oracle")],check=True,timeout=90)
 expected=run(p/"oracle",cases);got=run(DRIVER,cases)
 assert len(got)==len(expected)==len(cases)
 for i,(a,b) in enumerate(zip(got,expected)):
  assert a==b,(i,cases[i],a,b)
 assert all(x=={"ok":False} for x in run(DRIVER,holds))
 print("Fictional trace counters exact cases:",len(cases),"virtual snapshots:",sum(len(v["snapshots"]) for v in got),"holds:",len(holds))
