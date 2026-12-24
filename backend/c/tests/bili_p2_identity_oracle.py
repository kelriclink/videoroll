#!/usr/bin/env python3
"""Original Rust synthetic P2 initial/second/final read predicates, no effects."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_p2_identity_fixture"
SRC=(ROOT/"rust/src/bili_p2.rs").read_text()
def cut(l,r):
    a=SRC.index(l);return SRC[a:SRC.index(r,a)]
def extracted():
    owned=cut("fn owned_p1(","async fn claim(")
    checks=cut("fn check_historical_p1(","async fn process(")
    second=cut('    if current.pointer("/videos/0/cid")!=owner.pointer("/videos/0/cid"){','    if owned_p1(&current, row.aid, Some(cid))? {')
    final=cut("check_historical_p1(&after,historical.as_ref()).is_ok()",'=>\n            update')
    return '''use serde_json::{Value,json};
enum AppError{Conflict(String)} type AppResult<T>=Result<T,AppError>;
struct AppendRecord{aid:i64,uploaded_cid:Option<i64>,operator_evidence:Option<String>}
mod historical_p2_append{pub struct Evidence{pub cid:i64,pub bvid:String}}
'''+owned+checks+'''
fn run(v:&Value)->Value{
 let current:Value=serde_json::from_str(v["current"].as_str().unwrap()).unwrap();
 let row=AppendRecord{aid:v["aid"].as_i64().unwrap(),uploaded_cid:v["uploaded"].as_i64(),operator_evidence:v["evidence"].as_str().map(str::to_owned)};
 let historical=v["historical"].as_object().map(|_|historical_p2_append::Evidence{cid:v["historical"]["cid"].as_i64().unwrap(),bvid:v["historical"]["bvid"].as_str().unwrap().into()});
 let cid=v["new_cid"].as_i64().unwrap();
 let previous=||serde_json::from_str::<Value>(v["previous"].as_str().unwrap()).unwrap();
 let result=(||->AppResult<bool>{
 match v["op"].as_str().unwrap(){
  "initial"=>{check_historical_p1(&current,historical.as_ref())?;check_resumed_p1(&current,&row)?;owned_p1(&current,row.aid,row.uploaded_cid)},
  "second"=>{check_historical_p1(&current,historical.as_ref())?;check_resumed_p1(&current,&row)?;let owner=previous();
'''+second+'''
  owned_p1(&current,row.aid,Some(cid))},
  _=>{
  let after=current;
  // Parse synthetic previous only if the original final predicates reach it.
  Ok('''+final.replace('current.pointer("/videos/0/cid")','previous().pointer("/videos/0/cid")')+''')
  }
 }
 })();
 match result{Ok(x)=>json!({"status":200,"result":x}),Err(AppError::Conflict(e))=>json!({"status":409,"detail":e})}
}
fn main(){use std::io::Read;let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
let v:Value=serde_json::from_str(&s).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
def raw(v):return json.dumps(v,ensure_ascii=False,separators=(",",":"))
def owner(p1=11,p2=None,aid=1,bvid="BVfixture"):
    return {"archive":{"aid":aid,"bvid":bvid},"videos":[{"cid":p1}]+([] if p2 is None else [{"cid":p2}])}
def case(v,op="initial",previous=None,uploaded=None,new_cid=22,historical=None,evidence=None,aid=1):
    return dict(op=op,current=raw(v),previous=raw(owner() if previous is None else previous),uploaded=uploaded,
                new_cid=new_cid,historical=historical,evidence=evidence,aid=aid)
H=dict(cid=11,bvid="BVfixture")
E=raw(dict(kind="resume_uploaded",aid=1,p2_cid=22,p1_cid=11))
def main():
    with tempfile.TemporaryDirectory(prefix="vr-p2-identity-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-p2-identity-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-p2-identity-oracle"
        cases=[
            case(owner()),case(owner(),uploaded=22),case(owner(p2=22),uploaded=22),case(owner(p2=22)),
            case(owner(p2=33),uploaded=22),case(owner(p2="22"),uploaded=22),
            case(owner(p2=0),uploaded=0),case(owner(p2=-1),uploaded=-1),
            case(owner(aid=0),aid=0),case(owner(aid="1")),case(owner(aid=1.0)),
            case({"archive":{"aid":1},"videos":[{}]}),case({"archive":{"aid":1},"videos":[]}),
            case({"archive":{"aid":1},"videos":[{},{"cid":22},{}]},uploaded=22),
            case({"archive":{"aid":1},"videos":{"0":{"cid":11}}}),case({}),
            case(owner(),historical=H),case(owner(p1="11"),historical=H),case(owner(p1=12),historical=H),
            case(owner(bvid="BVother"),historical=H),case(owner(bvid=None),historical=H),
            case({"archive":{"aid":1},"videos":[{"cid":11}]},historical=H),
            case({"archive":{"aid":1},"videos":{"0":{"cid":11}}},historical=H),
            case(owner(),uploaded=22,evidence=E),case(owner(p1=12),uploaded=22,evidence=E),case(owner(),evidence=E),
            case(owner(),uploaded=22,evidence='not JSON'),case(owner(),uploaded=22,evidence='null'),
            case(owner(),uploaded=22,evidence=raw({"kind":"other","aid":0})),
            case(owner(),uploaded=22,evidence=raw({"kind":"resume_uploaded","aid":1,"p1_cid":11,"p2_cid":"22"})),
            case(owner(),evidence=raw({"kind":"resume_uploaded","aid":1,"p1_cid":11,"p2_cid":"22"})),
            case(owner(p1=0),evidence=raw({"kind":"resume_uploaded","aid":1,"p1_cid":0})),
            case(owner(),historical=dict(cid=12,bvid="BVfixture"),evidence=E),
            case(owner(),evidence=raw({"kind":"resume_uploaded","aid":"1","p1_cid":11})),
            case(owner(),evidence='{"kind":"bad","kind":"resume_uploaded","aid":1,"p1_cid":11}'),
            case(owner(),op="second"),case(owner(p2=22),op="second"),case(owner(p2=33),op="second"),
            case(owner(p1=12),op="second"),case(owner(p1=12,aid=0),op="second"),
            case(owner(p1=12),op="second",historical=H,evidence=E),
            case(owner(p1=12),op="second",uploaded=22,evidence=E),
            case(owner(p1=None),op="second",previous={"videos":[{}]}),
            case({"archive":{"aid":1},"videos":[{}]},op="second",previous={"videos":[{}]}),
            case(owner(p1="11"),op="second",previous={"videos":{"0":{"cid":"11"}}}),
            case(owner(p1=True),op="second",previous={"videos":[{"cid":True}]}),
            case(owner(p1=True),op="second",previous={"videos":[{"cid":1}]}),
            case(owner(p1=2**64-1),op="second",previous={"videos":[{"cid":2**64-1}]}),
            case(owner(p1=-1),op="second",previous={"videos":[{"cid":-1}]}),
            case(owner(p2=22),op="after"),case(owner(p2=33),op="after"),case(owner(),op="after"),
            case(owner(p2=22,p1=12),op="after"),case(owner(p2=22,p1=12),op="after",historical=H),
            case(owner(p2=22),op="after",evidence=raw({"kind":"resume_uploaded","aid":0})),
            case(owner(p2=22,p1=None),op="after",previous={"videos":[{"cid":None}]}),
            case(owner(p2=22,p1=None),op="after",previous={"videos":[{}]}),
            case({"archive":{"aid":1},"videos":[{},{"cid":22}]},op="after",previous={"videos":[{}]}),
            case(owner(p2=22,p1="11"),op="after",previous={"videos":[{"cid":"11"}]}),
            case(owner(p2=22,p1=True),op="after",previous={"videos":[{"cid":True}]}),
            dict(case(owner(),op="after"),previous="not JSON"),
            dict(case(owner(p2=22,p1=12),op="after",historical=H),previous="not JSON"),
            dict(case(owner(p1=12),op="second",historical=H),previous="not JSON"),
            dict(case(owner()),current='{"archive":{"aid":0,"aid":1},"videos":[{"cid":0,"cid":11}]}'),
        ]
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):assert a==b,(i,a,b)
        print("PASS",len(cases),"original Rust/C synthetic P2 read predicate pairs")
        holds=[case(owner(p1=11.0),op="second"),case(owner(p2=22,p1={"x":1}),op="after"),
               case(owner(p1=[11]),op="second"),dict(case(owner(),op="second"),previous="not JSON"),
               case(owner(),evidence='{"kind":"resume_uploaded","ignored":1e0}'),
               dict(case(owner()),current=" "*(2*1024*1024+1))]
        for a in json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode())):
            assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only unqualified synthetic P1 equality/Value holds")
if __name__=="__main__":main()
