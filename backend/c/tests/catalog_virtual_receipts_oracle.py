#!/usr/bin/env python3
"""Original source response order and parser, fixed post-qualified markers."""
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
BUDGET=2*1024*1024
MAX=(1<<64)-1


def fragment(s,a,b):
    at=s.index(a)
    return s[at:s.index(b,at)]


def replace_once(s,a,b):
    assert s.count(a)==1,a
    return s.replace(a,b)


def oracle_source():
    src=(ROOT/"rust/src/subtitle_remote_models_v1.rs").read_text()
    pre=fragment(src,"const MAX_JSON:","fn test_loopback(")
    parser=fragment(src,"fn limit(","pub(crate) async fn remote_models(")
    tail=fragment(src,"    let response = request\n        .send()","\n}\n#[cfg(test)]")
    tail=replace_once(tail,"request\n        .send()\n        .await","fixture_response(v)")
    tail=replace_once(tail,"let mut bytes = Vec::new();","let mut bytes = VirtualBytes{filled:&mut ledger.filled};")
    tail=replace_once(tail,"stream.next().await","stream.next()")
    tail=replace_once(tail,"    while let Some(chunk) = stream.next() {\n","    while let Some(chunk) = stream.next() {\n        ledger.consumed+=1;\n")
    tail=replace_once(tail,"        if bytes.len() as u64 + chunk.len() as u64 > MAX_JSON {",
        "        if chunk.len() as u64>MAX_JSON+1{return Err(AppError::Hold);}\n"
        "        if bytes.len() as u64 + chunk.len() as u64 > MAX_JSON {")
    tail=replace_once(tail,"    let value: Value = serde_json::from_slice(&bytes)",
        "    let body=marker(v[5].as_u64().unwrap());\n"
        "    if body.len()>bytes.len(){return Err(AppError::Hold);}\n"
        "    ledger.parsed=true;\n"
        "    let value: Value = serde_json::from_slice(body.as_bytes())")
    tail=replace_once(tail,"Ok(Json(parse_models(&value)?))","Ok(parse_models(&value)?)")
    return r"""
use serde_json::{Value,Map,json};
use std::collections::BTreeMap;
use http::StatusCode;
enum AppError{Invalid(String),Unavailable(String),Hold}
type AppResult<T>=Result<T,AppError>;
""" +pre+parser+r"""
#[derive(Default)] struct Ledger{consumed:usize,filled:u64,parsed:bool}
struct VirtualBytes<'a>{filled:&'a mut u64}
impl VirtualBytes<'_>{
    fn len(&self)->usize{*self.filled as usize}
    fn extend_from_slice(&mut self,chunk:&Chunk){*self.filled+=chunk.len() as u64;}
}
struct Chunk{length:u64}
impl Chunk{fn len(&self)->usize{self.length as usize}}
struct Receipt{status:StatusCode,length:Option<u64>,chunks:Vec<Result<Chunk,()>>}
impl Receipt{
    fn status(&self)->StatusCode{self.status}
    fn content_length(&self)->Option<u64>{self.length}
    fn bytes_stream(self)->std::vec::IntoIter<Result<Chunk,()>>{self.chunks.into_iter()}
}
fn fixture_response(v:&Value)->Result<Receipt,()>{
    if v[0]!=json!(true){return Err(());}
    let status=StatusCode::from_u16(v[1].as_u64().unwrap() as u16).unwrap();
    let length=if v[2]==json!(true){v[3].as_u64()}else{None};
    let chunks=v[4].as_array().unwrap().iter().map(|x|{
        if x[0]==json!(true){Ok(Chunk{length:x[1].as_u64().unwrap()})}else{Err(())}
    }).collect();
    Ok(Receipt{status,length,chunks})
}
fn marker(i:u64)->String{
    match i{
      0=>r#"{"data":[]}"#.into(),
      1=>concat!(r#"{"data":[{"id":"fixture-z","top_provider":{"context_length":1000,"max_completion_tokens":200}},"#,
          r#"{"id":"fixture-a","context_window":1000,"max_output_tokens":1000},"#,
          r#"{"id":"fixture-a","context_length":500},{"id":"fixture-b","max_output_tokens":"800"},"#,
          r#"{"id":"fixture-empty","max_model_len":0},{"id":"fixture-edge","context_length":"9007199254740991"},"#,
          r#"{"id":"fixture-over","max_output_tokens":"9007199254740992"}]}"#).into(),
      2=>"{".into(),3=>r#"{"not_data":[]}"#.into(),5=>String::new(),
      4=>{
          let rows=(0..510).rev().map(|i|format!(r#"{{"id":"fixture-{i:03}","context_length":{}}}"#,i+1))
              .collect::<Vec<_>>().join(",");
          format!(r#"{{"data":[{rows}]}}"#)
      },
      _=>unreachable!()
    }
}
fn process(v:&Value,ledger:&mut Ledger)->AppResult<Value>{
""" +tail+r"""
}
fn main(){
    use std::io::{self,BufRead};
    for line in io::stdin().lock().lines(){
        let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
        let mut ledger=Ledger::default();
        let outcome=process(&v,&mut ledger);
        let (status,body)=match outcome{
            Ok(body)=>(200,body),
            Err(AppError::Invalid(x))=>(400,json!({"detail":format!("invalid input: {x}")})),
            Err(AppError::Unavailable(_))=>(502,json!({"detail":"upstream temporarily unavailable"})),
            Err(AppError::Hold)=>{println!("HOLD");continue;}
        };
        println!("{}",json!({"consumed":ledger.consumed,"filled":ledger.filled,"parsed":ledger.parsed,
            "status":status,"body":body}));
    }
}
"""


def batch(binary,cases):
    data="".join(json.dumps(c)+"\n" for c in cases).encode()
    lines=subprocess.check_output([str(binary)],input=data,timeout=90).decode().splitlines()
    assert len(lines)==len(cases),(len(lines),len(cases))
    return lines


def main():
    binary=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    streams=[[],[[True,1]],[[True,512]],[[True,BUDGET]],[[True,BUDGET+1]],
             [[False,0]],[[False,BUDGET+1]],[[True,BUDGET-1],[True,1]],
             [[True,BUDGET],[True,1]],[[True,1],[False,2]],[[True,BUDGET],[False,BUDGET+1]],
             [[True,64],[True,64]],[[True,32768]]]
    cases=[list(c) for c in itertools.product((False,True),(100,199,200,204,299,300,429,500,999),
          (False,True),(0,BUDGET,BUDGET+1),streams,range(6))]
    # A failed virtual read is reported before examining impossible length;
    # ignored downstream length markers do not change a terminal result.
    cases += [[True,200,False,0,[[False,MAX]],0],
              [True,300,True,MAX,[[True,MAX]],0],
              [False,200,True,MAX,[[True,MAX]],0],
              [True,200,True,MAX,[[True,MAX]],0]]
    holds=[[True,99,False,0,[],0],[True,1000,False,0,[],0],
           [True,200,False,0,[[True,MAX]],0],[True,200,False,0,[[True,0]],6]]
    with tempfile.TemporaryDirectory(prefix="vr-catalog-virtual-receipts-") as temp:
        src=Path(temp)/"oracle.rs";rust=Path(temp)/"oracle";src.write_text(oracle_source())
        errors=[]
        for serde_json,http in itertools.product(sorted(deps.glob("libserde_json-*.rlib")),sorted(deps.glob("libhttp-*.rlib"))):
            p=subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={deps}",
                "--extern",f"serde_json={serde_json}","--extern",f"http={http}","-o",str(rust)],
                capture_output=True,timeout=60)
            if p.returncode==0:break
            errors.append(p.stderr.decode(errors="replace")[-1800:])
        else:raise RuntimeError("cached original catalog oracle unavailable: "+repr(errors))
        exact=success=short=0
        for case,a,b in zip(cases,batch(rust,cases),batch(binary,cases)):
            if a=="HOLD":
                assert b=="HOLD",(case,a,b);short+=1;continue
            expected,actual=json.loads(a),json.loads(b)
            assert expected==actual,(case,expected,actual)
            exact+=1
            if actual["status"]==200:success+=1
        assert batch(binary,holds)==["HOLD"]*len(holds)
        print(f"PASS {exact} exact virtual catalog receipts ({success} success DTOs), "
              f"{short} insufficient marker holds, {len(holds)} envelope holds; no actual operations")


if __name__=="__main__":
    main()
