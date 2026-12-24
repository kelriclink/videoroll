#!/usr/bin/env python3
"""Original Rust numeric UPOS arithmetic and synthetic completion order.
Only numeric plan and fabricated labels. No real media/HTTP/DB/account.
"""
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_upos_fixture"
SRC=(ROOT/"rust/src/bilibili.rs").read_text()
def cut(start,end,at=0):
    l=SRC.index(start,at);return SRC[l:SRC.index(end,l)]
def extracted():
    constants=cut("const UPLOAD_MAX_CHUNK:", "#[derive(Debug, Clone, Deserialize, Serialize)]")
    parallel=cut("const UPOS_BUFFER_BUDGET:", "#[derive(Clone, Copy)]")
    size=cut("        if size == 0 || size > 80", "        if let Some(progress)")
    # Only the original chunk numeric clauses are represented; other UPOS
    # target checks require account/url/auth and are deliberately not tested.
    target=cut("        || pre.chunk_size == 0", "    // Never trust")
    target="    if pre.chunk_size == 0"+target.split("|| pre.chunk_size == 0",1)[1]
    plan=cut("        let chunks = size.div_ceil(target.chunk_size);","        let mut uploads")
    span=cut("        let start = idx * target.chunk_size;","        let mut file =")
    collector=cut("            completed = completed\n", "            if last_record.elapsed()")
    final=cut("        parts.sort_unstable_by_key", "        tracing::info!(")
    return '''use serde_json::{Value,json};
enum AppError{Invalid(String),Unavailable(String)} type AppResult<T>=Result<T,AppError>;
struct Target{chunk_size:u64}
struct Pre{chunk_size:u64}
#[derive(Clone)]struct PutPart{number:u64,label:u64}
'''+constants+parallel+'''
fn plan(size:u64,chunk_size:u64,requested:usize,idx:u64)->AppResult<Value>{
'''+size+'''
let pre=Pre{chunk_size};
'''+target+'''
let target=Target{chunk_size};
'''+plan+span+'''
Ok(json!({"chunks":chunks,"workers":workers,"part_number":idx+1,"chunk":idx,"start":start,
 "size":length,"end":start+length as u64,"total":size}))
}
fn complete(size:u64,chunks:u64,records:&Value)->AppResult<Value>{
let mut completed=0u64;
let mut parts=Vec::with_capacity(chunks as usize);
for record in records.as_array().unwrap(){
 let part=PutPart{number:record["number"].as_u64().unwrap(),label:record["label"].as_u64().unwrap()};
 let len=record["length"].as_u64().unwrap();
'''+collector+'''
}
'''+final+'''
Ok(json!(parts.iter().map(|p|json!({"number":p.number,"label":p.label})).collect::<Vec<_>>()))
}
fn run(v:&Value)->Value{
 let u=|k:&str|v[k].as_u64().unwrap();
 let complete_mode=v["op"]=="complete";
 let result=if complete_mode{complete(u("size"),u("chunks"),&v["records"])}else{
 plan(u("size"),u("chunk_size"),u("requested") as usize,u("idx"))
 };
 match result{Ok(x)=>if complete_mode{json!({"status":200,"parts":x})}else{json!({"status":200,"plan":x})},
 Err(AppError::Invalid(e))=>json!({"status":400,"detail":e}),
 Err(AppError::Unavailable(e))=>json!({"status":502,"detail":e})}
}
fn main(){use std::io::Read;let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
let v:Value=serde_json::from_str(&s).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
M=1024*1024
G=1024*M
MAX=2**64-1
def plan(size,chunk,requested,idx=0):return dict(op="plan",size=size,chunk_size=chunk,requested=requested,idx=idx)
def rec(n,l,label=0):return dict(number=n,length=l,label=label)
def comp(size,chunks,records):return dict(op="complete",size=size,chunks=chunks,records=records)
def raw(v):return json.dumps(v,separators=(",",":")).encode()
def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-upos-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-bili-upos-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"),RUSTFLAGS="-A dead_code")
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-upos-oracle"
        cases=[
            plan(0,0,0),plan(80*G+1,0,0),plan(MAX,1,8),plan(1,0,1),plan(1,64*M+1,1),
            plan(1,64*M,8),plan(3,1,8,2),plan(4,1,0,3),plan(4,1,MAX,3),
            plan(20*4*M,4*M,4,19),plan(20*16*M,16*M,8,19),plan(20*64*M,64*M,8,19),
            plan(20*M, M,100),plan(25000,1,8,24999),plan(25001,1,8),
            plan(80*G,64*M,8,1279),plan(80*G-1,64*M,8,1279),
            plan(65*M,64*M,8,1),plan(80*G,1,8),plan(4*(32*M+1),32*M+1,8,3),
            comp(1,1,[rec(1,1,99)]),comp(10,3,[rec(3,2,77),rec(1,4,9),rec(2,4,8)]),
            comp(10,3,[rec(3,0,1),rec(1,10,1),rec(2,0,1)]), # original checks total/number only
            comp(10,3,[rec(1,4),rec(2,4),rec(2,2)]),comp(10,3,[rec(0,4),rec(2,4),rec(3,2)]),
            comp(10,3,[rec(1,4),rec(2,4),rec(4,2)]),comp(10,3,[rec(1,4),rec(2,6)]),
            comp(10,2,[rec(1,4),rec(2,4),rec(3,2)]),comp(10,2,[rec(1,4),rec(2,5)]),
            comp(10,2,[rec(1,MAX),rec(2,1)]),comp(10,2,[rec(1,1),rec(2,MAX)]),
            comp(10,2,[rec(1,MAX)]),comp(10,1,[]),
            comp(25000,25000,[rec(i,1,25001-i) for i in range(25000,0,-1)]),
        ]
        rnd=random.Random(48)
        for _ in range(80):
            chunk=rnd.randrange(1,64*M+1);count=rnd.randrange(1,min(25000,80*G//chunk)+1)
            size=(count-1)*chunk+rnd.randrange(1,chunk+1)
            cases.append(plan(size,chunk,rnd.randrange(0,32),rnd.randrange(count)))
        for _ in range(40):
            lengths=[rnd.randrange(0,1000) for _ in range(rnd.randrange(1,33))]
            size=sum(lengths)
            if size==0:continue
            records=[rec(i+1,n,rnd.randrange(0,MAX)) for i,n in enumerate(lengths)]
            rnd.shuffle(records)
            cases.append(comp(size,len(records),records))
        data=raw(cases)
        expect=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(expect)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expect)):assert a==b,(i,a,b)
        print("PASS",len(cases),"original Rust/C numeric UPOS plan/order/completion pairs including 25000 records")
        holds=[plan(1,1,8,1),comp(0,1,[]),comp(80*G+1,1,[]),comp(1,0,[]),
               comp(1,25001,[]),comp(1,1,[rec(1,0)]*25001)]
        for a in json.loads(subprocess.check_output([str(CORE)],input=raw(holds))):
            assert a["status"]==501 and "plan" not in a and "parts" not in a,a
        print("PASS",len(holds),"C-only unreachable/unqualified numeric holds")
if __name__=="__main__":main()
