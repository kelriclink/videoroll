#!/usr/bin/env python3
"""Original word-window stitch math with only fixed fictional markers/numeric counts."""
import itertools
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
SOURCE=(ROOT/"rust/src/media/asr.rs").read_text()
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_stitch_count_fixture"
assert sys.argv[1:]==["--fixture-netns"]
start=SOURCE.index("fn stitch_word_window(")
original=SOURCE[start:SOURCE.index("fn external_text_chunks(",start)]
norm=original[original.index("    use unicode_normalization"):original.index("    let lo =")]
rust=r'''
use serde_json::{Value,json};
use std::io::{self,BufRead};
#[derive(Clone)]
struct ExternalWhisperWord{start:f64,end:f64,text:String,ordinal:usize}
const MARKERS:[&str;16]=["",".","x","X","ｘ","-X!","y","Ｙ","Ａ１","a1","é","e\u{301}","中","㍻","平成","🙂"];
'''
rust+=original+r'''
fn class_of(i:usize)->usize{
'''
rust+=norm+r'''
 let normalized=norm(MARKERS[i]);
 ["","x","y","a1","é","中","平成"].iter().position(|s|*s==normalized).unwrap()
}
fn rows(v:&Value,base:usize)->Vec<ExternalWhisperWord>{
 v.as_array().unwrap().iter().enumerate().map(|(i,r)|ExternalWhisperWord{
   start:r[0].as_u64().unwrap() as f64/1000.,end:r[1].as_u64().unwrap() as f64/1000.,
   text:MARKERS[r[2].as_u64().unwrap() as usize].into(),ordinal:base+i
 }).collect()
}
fn main(){for line in io::stdin().lock().lines(){
 let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
 let result=if v["mode"]=="class"{json!({"ok":true,"class":class_of(v["marker"].as_u64().unwrap() as usize)})}else{
   let mut all=rows(&v["left"],0);let right=rows(&v["right"],1024);let nl=all.len();let nr=right.len();
   let success=stitch_word_window(&mut all,right,v["start_ms"].as_u64().unwrap() as f64/1000.,v["overlap_ms"].as_u64().unwrap() as f64/1000.);
   let a=all.iter().take_while(|x|x.ordinal<1024).count();
   let b=all.get(a).map(|x|x.ordinal-1024).unwrap_or(nr);
   assert!(all.iter().take(a).enumerate().all(|(i,x)|x.ordinal==i));
   assert!(all.iter().skip(a).enumerate().all(|(i,x)|x.ordinal==1024+b+i));
   assert_eq!(all.len(),a+nr-b);
   if !success{assert_eq!(a,nl);assert_eq!(b,nr);}
   json!({"ok":true,"accepted":success,"left_keep":a,"right_skip":b})
 };
 println!("{}",result);
}}
'''
cases=[]
def item(mode,**kw):return dict(fixture="stitch-fictional-1",mode=mode,**kw)
def add(left,right,start=10000,overlap=5000):
 cases.append(item("stitch",left=left,right=right,start_ms=start,overlap_ms=overlap))
def mk(t,m,d=400):return [t,t+d,m]
for i in range(16):cases.append(item("class",marker=i))
add([],[]);add([mk(9000,2)],[]);add([],[mk(9000,2)])
add([mk(9000,2,1000)],[mk(10000,3)],overlap=0)
add([mk(9000,2,1001)],[mk(10000,3)],overlap=0)
add([mk(10000,2)],[mk(10000,3)])
add([mk(10000,2),mk(10500,6)],[mk(10000,3),mk(10500,7),mk(11000,12)])
add([mk(10000,1),mk(10500,6)],[mk(10000,15),mk(10500,7)])
for n in range(2,9):
 left=[mk(9000,12)]+[mk(10000+300*i,2+i%2) for i in range(n)]
 right=[mk(10000+300*i,4+i%2) for i in range(n)]+[mk(10000+300*n,6)]
 add(left,right)
for la,ra,lb,rb in itertools.product([2,3,4,5,6,8,10,12,13,15],repeat=4):
 # Small subset of deterministic combinations covers all relevant equivalent/unequal classes.
 if (la*17+ra*11+lb*7+rb)%47==0:
  add([mk(10000,la),mk(10400,lb)],[mk(10010,ra),mk(10410,rb)])
for start_delta,end_delta in itertools.product([-451,-450,-449,0,449,450,451],[-651,-650,-649,0,649,650,651]):
 left=[mk(10000,2,1500),mk(11000,6,1500)]
 right=[[10000+start_delta,11500+end_delta,3],[11000+start_delta,12500+end_delta,7]]
 add(left,right)
# Edge rejection: outside share, pre-start discarded right, backward retained join.
add([mk(14900,2),mk(15700,6)],[mk(14600,3),mk(15400,7)],overlap=5000)
add([mk(9000,2,300),mk(10000,6,400)],[mk(9000,3,300),mk(10000,7,400)])
add([mk(10000,2),mk(10100,6)],[mk(9800,3),mk(9900,7)])
# Partition boundaries and candidate sizes; prefix before lo does not use cap.
for n in [255,256,257]:
 left=[mk(10000+i*10,2,100) for i in range(n)]
 right=[mk(10000+i*10,3,100) for i in range(n)]
 add(left,right)
 add([mk(6000+i,12,1) for i in range(256)]+left[:min(n,256)],right[:min(n,256)])
 add(left[:2],[mk(10000+i,3,100) for i in range(n)])
for delta in [-1,0,1]:
 add([mk(8000+delta,2),mk(10000,6)],[mk(8000+delta,3),mk(10000,7)])
 add([mk(15000,2),mk(15500+delta,6)],[mk(15000,3),mk(15500+delta,7)])
rng=random.Random(600)
for _ in range(400):
 n=rng.randint(0,30);m=rng.randint(0,30);base=10000
 lt=sorted(rng.randrange(8500,16001) for i in range(n));rt=sorted(rng.randrange(8500,16001) for i in range(m))
 left=[mk(t,rng.randrange(16),rng.randrange(1,1201)) for t in lt]
 right=[mk(t,rng.randrange(16),rng.randrange(1,1201)) for t in rt]
 if left and rng.random()<.5:
  suffix=left[rng.randrange(len(left)):]
  right=[[max(0,s+rng.randint(-400,400)),e+rng.randint(-200,200),k] for s,e,k in suffix]
  right=sorted([x for x in right if x[1]>x[0]],key=lambda x:x[0])
 add(left,right,start=base,overlap=rng.choice([0,1000,4000,5000,6000]))
holds=[
 item("class",marker=16),item("class",marker="arbitrary"),
 item("stitch",left=[[1,2,16]],right=[],start_ms=0,overlap_ms=0),
 item("stitch",left=[[2,2,2]],right=[],start_ms=0,overlap_ms=0),
 item("stitch",left=[[2,3,2],[1,3,2]],right=[],start_ms=0,overlap_ms=0),
 item("stitch",left=[[0,172800001,2]],right=[],start_ms=0,overlap_ms=0),
 item("stitch",left=[mk(1,2)]*513,right=[],start_ms=0,overlap_ms=0),
 item("stitch",left=[],right=[],start_ms=172800001,overlap_ms=0),
 item("stitch",left=[],right=[],start_ms=0,overlap_ms=120001),
 item("stitch",left=[[0,1,"marker"]],right=[],start_ms=0,overlap_ms=0),
]
def run(exe,values):
 data="".join(json.dumps(v,separators=(",",":"))+"\n" for v in values)
 p=subprocess.run([str(exe)],input=data,text=True,capture_output=True,check=True,timeout=120)
 return [json.loads(x) for x in p.stdout.splitlines()]
with tempfile.TemporaryDirectory(prefix="stitch-fictional-") as t:
 p=Path(t);(p/"oracle.rs").write_text(rust)
 json_rlib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"])
 norm_rlib=Path(os.environ["VIDEOROLL_UNICODE_NORMALIZATION_RLIB"])
 subprocess.run(["rustc","--edition","2024","-L","dependency="+str(json_rlib.parent),"--extern","serde_json="+str(json_rlib),"--extern","unicode_normalization="+str(norm_rlib),str(p/"oracle.rs"),"-o",str(p/"oracle")],check=True,timeout=90)
 want=run(p/"oracle",cases);got=run(DRIVER,cases)
 assert len(want)==len(got)==len(cases)
 for i,(a,b) in enumerate(zip(got,want)):
  assert a==b,(i,cases[i],a,b)
 assert all(v=={"ok":False} for v in run(DRIVER,holds))
 print("Fictional stitch count exact cases:",len(cases),"accepted:",sum(v.get("accepted",False) for v in got),"holds:",len(holds))
