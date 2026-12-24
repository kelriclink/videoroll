#!/usr/bin/env python3
"""Original virtual serial bookkeeping differential. Fictional marker records only."""
import argparse
import copy
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile
from uuid import UUID

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_agent_serial_virtual_driver"
A=(ROOT/"rust/src/agent.rs").read_text()
G=(ROOT/"rust/src/rag.rs").read_text()
T=(ROOT/"rust/src/agent_tools.rs").read_text()
CK=A[A.index("#[derive(Debug, Clone, Default, Serialize, Deserialize)]\n#[serde(deny_unknown_fields)]\nstruct SerialCheckpoint"):
     A.index("async fn save_serial(")]
CAND=A[A.index("#[derive(Debug, Clone, Serialize, Deserialize)]\nstruct Candidate"):A.index("fn gate_candidates(")]
WEB=A[A.index("#[derive(Debug, Clone, Serialize, Deserialize)]\npub struct WebEvidence"):
      A.index("#[derive(Debug, Clone, Serialize, Deserialize)]\npub struct VerifiedTerm")]
STEP=A[A.index("#[derive(Debug, Clone, Serialize, Deserialize)]\nstruct ToolStep"):A.index("fn research_source(")]
HIT=G[G.index("#[derive(Debug, Serialize, Deserialize, Clone)]\npub struct SearchHit"):
      G.index("#[derive(Debug, Serialize, Deserialize, Clone)]\n#[serde(default)]\npub struct RagConfig")]
KIND=T[T.index("#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]\npub(super) enum RetrievalKind"):
       T.index("pub(super) struct RetrievalQuery")]

RUST=r'''
use serde::{Serialize,Deserialize};
use serde_json::{Value,json};
use uuid::Uuid;
use std::io::{self,BufRead};
enum AppError{Invalid(String),Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
struct RagConfig{max_research_steps:usize,max_web_searches:usize}
struct ResearchTask<'a>{settings:&'a RagConfig,gate:bool}
mod retrieval{'''+KIND+r'''}
use retrieval::RetrievalKind;
'''+CAND+WEB+STEP+HIT+CK+r'''
fn status(r:AppResult<()>)->Value{
    match r{
        Ok(())=>json!({"status":"ok","error":null}),
        Err(AppError::Invalid(e))=>json!({"status":"invalid","error":e}),
        Err(AppError::Unavailable(e))=>json!({"status":"unavailable","error":e})
    }
}
fn calls(ck:&SerialCheckpoint)->Value{
    json!({"model":ck.model_calls,"knowledge":ck.knowledge_calls,"web":ck.web_calls})
}
fn main(){
    for line in io::stdin().lock().lines(){
        let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
        let mut ck:SerialCheckpoint=serde_json::from_value(v["fictional_record"].clone()).unwrap();
        if v["pending_null"].as_bool()==Some(true){ck.pending=Some(Value::Null)}
        let measured=serde_json::to_vec(&serde_json::to_value(&ck).unwrap()).unwrap().len();
        assert_eq!(measured as u64,v["encoded_size"].as_u64().unwrap(),"provided encoded size must really match source");
        let settings=RagConfig{max_research_steps:v["limits"]["max_steps"].as_u64().unwrap() as usize,
                                max_web_searches:v["limits"]["max_web"].as_u64().unwrap() as usize};
        let task=ResearchTask{settings:&settings,gate:v["limits"]["gate"].as_bool().unwrap()};
        let mut result=match v["op"].as_str().unwrap(){
            "size"=>status(ck.value().map(|_|())),
            "validate"=>status(ck.validate(&task)),
            "reserve"=>{
                let mut events=Vec::new();
                for raw in v["reserve"].as_array().unwrap(){
                    let kind=match raw.as_str().unwrap(){
                        "model"=>None,"knowledge"=>Some(RetrievalKind::Knowledge),"web"=>Some(RetrievalKind::Web),
                        "wiki"=>Some(RetrievalKind::Wikipedia),"page"=>Some(RetrievalKind::PageText),_=>panic!("unknown virtual kind")
                    };
                    let mut e=status(ck.reserve(&task,kind));
                    e["calls"]=calls(&ck);events.push(e);
                }
                json!({"events":events,"calls":calls(&ck)})
            }
            _=>panic!("unknown operation")
        };
        result["ok"]=json!(true);println!("{}",result);
    }
}
'''

def shape(**kw):
    r=dict(revision=1,calls=dict(model=0,knowledge=0,web=0),gate_count=None,pending=None,
           roles=[],steps=[],knowledge_count=0,web_count=0)
    r.update(kw);return r
def counts(m=0,k=0,w=0):return dict(model=m,knowledge=k,web=w)
def step(i,action="search_knowledge"):return dict(index=i,action=action)
def settings(n=5,w=2,gate=False):return dict(max_steps=n,max_web=w,gate=gate)

def materialize(v):
    s=v["shape"]
    gate=[dict(term="fixture-term",category="acronym",scope="global",priority=0.5,need_search=False)
          for _ in range(s["gate_count"] or 0)] if s["gate_count"] is not None else None
    pending=dict(action=s["pending"]) if s["pending"] is not None else None
    if v.get("pending_null"):
        assert s["pending"]=="other";pending=None
    elif v.get("pending_missing"):
        assert s["pending"]=="other";pending={}
    messages=[dict(role=r) for r in s["roles"]]
    if v.get("padding") is not None:
        if pending is not None:pending["fixture_padding"]=v["padding"]
        elif messages:messages[0]["fixture_padding"]=v["padding"]
        else:raise AssertionError("padding needs fictional object")
    steps=[dict(step=x["index"],action=x["action"],query="fixture-marker",returned=0) for x in s["steps"]]
    knowledge=[dict(id=str(UUID(int=i)),kind="term",title="synthetic",source_ref=None,content="synthetic",
                    score=1.0,scope="global") for i in range(s["knowledge_count"])]
    web=[dict(title="synthetic",url="fixture-marker",snippet="synthetic") for _ in range(s["web_count"])]
    return dict(revision=s["revision"],model_calls=s["calls"]["model"],knowledge_calls=s["calls"]["knowledge"],
                web_calls=s["calls"]["web"],gate=gate,pending=pending,messages=messages,steps=steps,
                knowledge=knowledge,web=web)
def measured(v):
    return len(json.dumps(materialize(v),ensure_ascii=False,separators=(",",":")).encode())
def case(s=None,l=None,op="validate",reserve=(),**extra):
    v=dict(shape=shape() if s is None else s,limits=settings() if l is None else l,op=op,reserve=list(reserve),**extra)
    v["encoded_size"]=measured(v)
    return v
def sized(target,unit="x",op="validate",revision=1):
    v=case(shape(revision=revision,calls=counts(1),pending="finish"),op=op,padding="")
    left=target-measured(v)
    width=len(json.dumps(unit,ensure_ascii=False).encode())-2
    assert left>=0 and width>0
    v["padding"]=unit*(left//width)+"x"*(left%width)
    v["encoded_size"]=measured(v)
    assert v["encoded_size"]==target
    return v

def cases():
    yield case()
    yield case(l=settings(gate=True)) # before gate, valid
    yield case(shape(gate_count=0,calls=counts(1)),settings(gate=True))
    yield case(shape(gate_count=0),settings(gate=True)) # lower model count
    yield case(shape(gate_count=0,calls=counts(1))) # nongated Some(empty)
    yield case(shape(pending="finish",calls=counts(1)),settings(gate=True))
    yield case(shape(pending="finish",calls=counts(1)))
    yield case(shape(pending="other",calls=counts(1)))
    yield case(shape(pending="other",calls=counts(1)),pending_null=True)
    yield case(shape(pending="other",calls=counts(1)),pending_missing=True)
    yield case(shape(revision=0))
    yield case(shape(calls=counts(7)))
    yield case(shape(calls=counts(6,6,2),steps=[step(0),step(1,"search_web")],
                     roles=["assistant","user","assistant","user"],knowledge_count=25,web_count=100))
    yield case(shape(calls=counts(6,7,2)))
    yield case(shape(calls=counts(6,6,3)))
    yield case(shape(calls=counts(1,0,0),steps=[step(0)],roles=["assistant","user"]))
    yield case(shape(calls=counts(1,1,0),steps=[step(0,"search_web")],roles=["assistant","user"]))
    yield case(shape(calls=counts(1,1,0),steps=[step(1)],roles=["assistant","user"]))
    yield case(shape(calls=counts(1,1,0),steps=[step(0,"finish")],roles=["assistant","user"]))
    yield case(shape(calls=counts(1,1,0),steps=[step(0)],roles=["user","assistant"]))
    yield case(shape(calls=counts(1,1,0),steps=[step(0)],roles=["assistant","user","other"]))
    yield case(shape(calls=counts(1,1,0),steps=[step(0)],roles=["assistant","other"]))
    yield case(shape(calls=counts(1,1,0),steps=[step(0)],roles=["assistant","user"],knowledge_count=26))
    yield case(shape(web_count=101))
    yield case(shape(gate_count=13,calls=counts(1)),settings(gate=True))
    yield case(shape(gate_count=12,calls=counts(1)),settings(gate=True))
    yield case(shape(calls=counts(1,1,0),steps=[step(0)],roles=["assistant","user"]),settings(gate=True))
    yield case(shape(calls=counts(1,1,0),steps=[step(0)],roles=["assistant","user"]),settings(1,0))
    for unit in ("x","中","😀","\0","\n","\"","\\","\u2028"):
        for target in (262143,262144,262145):
            yield sized(target,unit)
    yield sized(262145,revision=0) # original structural failure first
    yield sized(262145,revision=0,op="size") # size method independent
    yield sized(262144,revision=0,op="size")
    yield case(shape(calls=counts(2**64-1,2**64-1,2**64-1)),op="reserve",
               reserve=["model","knowledge","web","wiki","page"])
    yield case(shape(revision=0,calls=counts(0,0,0),gate_count=13),op="reserve",
               reserve=["model","knowledge","web"]) # no validate inside reserve
    yield case(op="reserve",reserve=[])
    for n in range(1,9):
        for w in range(5):
            for g in (False,True):
                yield case(l=settings(n,w,g),op="reserve",reserve=["wiki","page"]+
                           ["model"]*(n+int(g)+2)+["knowledge"]*(n+2)+["web"]*(w+1))
    rng=random.Random(5501)
    for i in range(500):
        n,w,g=rng.randrange(1,9),rng.randrange(0,5),rng.choice([False,True])
        sc=rng.randrange(0,n+1)
        wc=rng.randrange(0,min(w,sc)+1)
        actions=["search_web"]*wc+["search_knowledge"]*(sc-wc);rng.shuffle(actions)
        gc=rng.randrange(13) if g else None
        p=rng.choice([None,"finish","search_knowledge","search_web"])
        low=sc+int(gc is not None)+int(p is not None)
        s=shape(calls=counts(rng.randrange(low,n+int(g)+2),rng.randrange(sc-wc,n+2),rng.randrange(wc,w+1)),
                gate_count=gc,pending=p,roles=["assistant","user"]*sc,
                steps=[step(j,a) for j,a in enumerate(actions)],
                knowledge_count=rng.randrange(n*5+1),web_count=rng.randrange(n*20+1))
        if i%3:
            field=rng.choice(["revision","gate_count","pending","roles","steps","knowledge_count","web_count","calls"])
            if field=="revision":s[field]=rng.randrange(0,4)
            elif field=="gate_count":s[field]=rng.choice([None,0,12,13])
            elif field=="pending":s[field]=rng.choice([None,"finish","other"])
            elif field=="roles":s[field]+=[rng.choice(["other","assistant","user"])]
            elif field=="steps":s[field]+=[step(rng.randrange(0,n+2),rng.choice(["finish","other","search_web"]))]
            elif field=="knowledge_count":s[field]=n*5+1
            elif field=="web_count":s[field]=n*20+1
            else:s[field][rng.choice(["model","knowledge","web"])]=rng.randrange(0,n+5)
        if i%5==0:
            yield case(s,settings(n,w,g),op="reserve",reserve=rng.choices(["model","knowledge","web","wiki","page"],k=rng.randrange(0,21)))
        else:yield case(s,settings(n,w,g))

def held():
    x=case();x["limits"]["max_steps"]=0;yield x
    x=case();x["limits"]["max_steps"]=9;yield x
    x=case();x["limits"]["max_web"]=5;yield x
    x=case();x["shape"]["revision"]=2**32;yield x
    x=case();x["shape"]["roles"]=["assistant"]*257;yield x
    x=case();x["shape"]["pending"]="not-qualified";yield x
    x=case();x["shape"]["knowledge_count"]=257;yield x
    x=case();x["shape"]["gate_count"]=257;yield x
    x=case();x["encoded_size"]=4*1024*1024+1;yield x
    x=case(op="size");x["encoded_size"]=-1;yield x
    x=case(op="reserve",reserve=["unqualified"]);yield x
    x=case(op="reserve",reserve=["model"]*257);yield x

def run(binary,values):
    raw=("".join(json.dumps(v,ensure_ascii=False)+"\n" for v in values)).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw,timeout=120).splitlines()]

def main():
    ap=argparse.ArgumentParser();ap.add_argument("--fixture-netns",action="store_true",required=True);ap.parse_args()
    libs={k:Path(os.environ["VIDEOROLL_"+k.upper()+"_RLIB"]).resolve() for k in ("serde_json","serde","uuid")}
    values=list(cases());actual=[]
    with tempfile.TemporaryDirectory(prefix="vr-agent-serial-virtual-oracle-") as tmp:
        src=Path(tmp)/"main.rs";binary=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs['serde_json'].parent}",
                        *[f"--extern={k}={v}" for k,v in libs.items()],"-o",str(binary)],check=True,timeout=90)
        for at in range(0,len(values),16):
            batch=values[at:at+16]
            # Rust receives the synthetic record, verifies its actual compact
            # encoded byte length, and executes the real source methods.
            # C receives only metadata/size (no record/encoding claim).
            rv=[dict(v,fictional_record=materialize(v)) for v in batch]
            cv=[{k:x for k,x in v.items() if k not in ("padding","pending_null","pending_missing")} for v in batch]
            expected,got=run(binary,rv),run(C,cv)
            assert len(expected)==len(got)==len(batch)
            for i,(a,b) in enumerate(zip(expected,got)):
                assert a==b,(at+i,repr(batch[i])[:350],repr(a)[:350],repr(b)[:350])
            actual.extend(got)
    assert actual[0]["status"]==actual[1]["status"]==actual[2]["status"]=="ok"
    assert actual[3]["status"]==actual[4]["status"]=="invalid"
    for i,v in enumerate(values):
        if v.get("padding") is not None:
            expected="invalid" if v["op"]=="validate" and v["shape"]["revision"]!=1 else (
                "ok" if v["encoded_size"]<=262144 else "unavailable")
            assert actual[i]["status"]==expected
    h=list(held());assert run(C,h)==[{"ok":False}]*len(h)
    assert json.loads(subprocess.check_output([str(C)],input=b'{"op":"\xff"}\n'))=={"ok":False}
    reservations=sum(len(v["reserve"]) for v in values if v["op"]=="reserve")
    print(f"PASS {len(values)} exact source-extracted Rust/C virtual bookkeeping cases ({reservations} reservation events), "
          f"{len(h)+1} conservative holds; source measured synthetic size, no actual checkpoint/encoding/model/query/DB")

if __name__=="__main__":main()
