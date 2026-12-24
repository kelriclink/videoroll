#!/usr/bin/env python3
"""Source-extracted research gate vs synthetic projected C candidates."""
import json
import math
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_agent_gate_driver"
A=(ROOT/"rust/src/agent.rs").read_text()
T=(ROOT/"rust/src/media/translation_context.rs").read_text()
GATE=A[A.index("fn gate_candidates("):A.index("async fn lease(",A.index("fn gate_candidates("))]
MENTIONS=T[T.index("pub fn mentions("):T.index("fn field(",T.index("pub fn mentions("))]
NORM=T[T.index("fn norm("):T.index("fn memory_id(",T.index("fn norm("))]
CLEAN=T[T.index("fn clean("):T.index("fn terminal(")]
RUST=r'''
use serde_json::{Value,json};
use std::{collections::HashSet,io::{self,BufRead}};
enum AppError{Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
struct SearchHit{kind:String,title:String,score:f64}
struct Candidate{term:String,category:String,scope:String,priority:f64,need_search:bool}
mod media {pub mod translation_context {
 use unicode_normalization::UnicodeNormalization;
 '''+CLEAN+NORM+MENTIONS+r'''
}}
'''+GATE+r'''
fn main(){
 for line in io::stdin().lock().lines(){
  let row:Value=serde_json::from_str(&line.unwrap()).unwrap();
  let known=row["known"].as_array().unwrap().iter().map(|v|SearchHit{
   kind:v["kind"].as_str().unwrap().into(),title:v["title"].as_str().unwrap().into(),score:v["score"].as_f64().unwrap()
  }).collect::<Vec<_>>();
  let r=match gate_candidates(&row["result"],row["source"].as_str().unwrap(),&known){
   Ok(rows)=>json!(rows.iter().map(|c|json!({"term":c.term,"category":c.category,"scope":c.scope,"priority":c.priority,"need_search":c.need_search})).collect::<Vec<_>>()),
   Err(AppError::Unavailable(e))=>json!({"error":e})
  };
  println!("{}",r);
 }
}
'''
CATEGORIES=["proper_noun","acronym","domain_jargon","work_specific_term","ambiguous_term","community_meme","technical_standard","task_context"]
SCOPES=["global","series","task"]
def term(t,category="acronym",scope="global",priority=0.5,need_rag=True,need_search=True):
    return dict(term=t,category=category,scope=scope,priority=priority,need_rag=need_rag,need_search=need_search)
def known(title,kind="term",score=1):
    return dict(title=title,kind=kind,score=score)
def case(source="",terms=None,knowns=None,**kw):
    return dict(source=source,result=kw.get("result",dict(terms=terms)),known=knowns or [])
def cases():
    yield case()
    yield case(result={})
    yield case(result=[])
    yield case(terms=[])
    yield case("PCB and Rust use 12 volts",[
        term("PCB",priority=.9),term("Rust","proper_noun","task",.7),term("volts","unit_or_number"),term("invented")],[known("PCB")])
    yield case("Alpha Beta Gamma Delta Epsilon Zeta",[
        term("Alpha",priority=-0.0),term("Beta",priority=0.0),term("Gamma",priority=-2),
        term("Delta",priority=1.2),term("Epsilon",priority="bad"),term("Zeta",priority=1.0)])
    yield case("PCB PCB2 Rust",[
        term(" PCB "),term("pcb",priority=1),term("PCB2"),term("Rust"),term("CB")],
        [known(" \u00a0pcb\u3000",score=.99),known("PCB2",score=.989),known("Rust","passage",1)])
    yield case("ＡＢＣ Straße ΟΣ σ ς 電路测试 \x00x",[
        term("abc"),term("ABC"),term("ＡＢＣ"),term("Straße"),term("STRASSE"),term("ΟΣ"),term("ος"),term("οσ"),term("電路"),term("测试"),term("\x00x")],
        [known("ABC"),known("STRASSE"),known("ΟΣ"),known("测试")])
    yield case("a aa ab abc",[None,1,[],{},term("a"),term("aa",need_rag="true"),term("ab",scope=" task"),term("abc",need_search=1)])
    yield case("x"*100+" "+"y"*101,[term("x"*100),term("y"*101)])
    yield case("a"*4000+" late",[term("late")])
    yield case("token",[None]*79+[term("token"),term("ignored")])
    yield case("token",[None]*80+[term("token")])
    many=[f"k{i:02d}" for i in range(40)]
    yield case(" ".join(many),[term(t,priority=(i%3)*.5) for i,t in enumerate(many)])
    yield case(" ".join(many[:8]),[term(t,CATEGORIES[i],SCOPES[i%3]) for i,t in enumerate(many[:8])])
    rng=random.Random(20261225)
    words=["ab","a","PCB","PCB-2","PCB_2","ＡＢＣ","电路","Straße","ΣΣ","ςσ","éé","éé","İi","ii","ος","οσ","ΩΩ","--","__","🧪🧪","x\x00y"]
    for _ in range(180):
        source=" ".join(rng.choices(words,k=rng.randrange(0,40)))
        rows=[term(rng.choice(words),rng.choice(CATEGORIES+["OTHER"]),rng.choice(SCOPES+[""]),rng.choice([-1,-0.0,0,.25,.5,.99,1,2,None,"bad"]),rng.choice([True,True,False,"true"]),rng.choice([True,False,1])) for _ in range(rng.randrange(0,90))]
        knowns=[known(rng.choice(words),rng.choice(["term","passage"]),rng.choice([.98,.99,1,0.0])) for _ in range(rng.randrange(0,20))]
        yield case(source,rows,knowns)
def run(binary,fixtures):
    raw="".join(json.dumps(x,ensure_ascii=False)+"\n" for x in fixtures).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw).splitlines()]
def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-agent-gate-oracle-") as tmp:
        src=Path(tmp)/"main.rs";binary=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
            *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in ("SERDE_JSON","UNICODE_NORMALIZATION")],
            "-o",str(binary)],check=True)
        want,got=run(binary,fixtures),run(C,fixtures)
        assert len(want)==len(got)==len(fixtures)
        for i,(a,b) in enumerate(zip(want,got)):
            assert a==b,(i,a,b)
            if isinstance(a,list):
                assert all(math.copysign(1,x["priority"])==math.copysign(1,y["priority"]) for x,y in zip(a,b)),(i,a,b)
        assert got[4][0]["term"]=="PCB" and not got[4][0]["need_search"] and got[4][1]["need_search"]
        assert [x["term"] for x in got[5]]==["Delta","Zeta","Beta","Gamma","Epsilon","Alpha"]
        assert got[12]==[] and len(got[13])==12 and len(got[14])==8
    held=[case("x"*(1024*1024+1),[]),case("abc",result={str(i):i for i in range(257)}),
          case("abc",[term("abc")],[known("abc")]*257),case("abc",[term("abc")],[known("x"*(1024*1024+1))])]
    assert run(C,held)==[{"held":True}]*len(held)
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C research candidate gate vectors +4 conservative holds; no lookup/model/DB/dispatch")
if __name__=="__main__":
    main()
