#!/usr/bin/env python3
"""Source-extracted synthetic postfetch evidence DTO differential."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile
from uuid import UUID

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_agent_evidence_projection_driver"
TOOLS=(ROOT/"rust/src/agent_tools.rs").read_text()
A=(ROOT/"rust/src/agent.rs").read_text()
P=(ROOT/"rust/src/agent_parallel.rs").read_text()
G=(ROOT/"rust/src/rag.rs").read_text()
HIT=G[G.index("#[derive(Debug, Serialize, Deserialize, Clone)]\npub struct SearchHit"):
      G.index("#[derive(Debug, Serialize, Deserialize, Clone)]\n#[serde(default)]\npub struct RagConfig")]
WEB=A[A.index("#[derive(Debug, Clone, Serialize, Deserialize)]\npub struct WebEvidence"):
      A.index("#[derive(Debug, Clone, Serialize, Deserialize)]\npub struct VerifiedTerm")]
START=TOOLS.index("let mut seen = HashSet::new();",TOOLS.index("pub(super) async fn knowledge("))
INITIAL=TOOLS[START:TOOLS.index("lease(db, task.job).await?;",START)]
START=A.index("let result = json!({",A.index("documents.extend(rows.iter().cloned());"))
SERIAL=A[START:A.index("tool_history.push(",START)]
START=P.index("knowledge.extend(rows);")
EXTRA=P[START:P.index("knowledge.truncate(10);",START)+len("knowledge.truncate(10);")]
START=P.index("if let Some(page)=page{")
PAGE=P[START:P.index("\n        }\n        if allow_wiki",START)]
START=P.index("web.extend(wiki);")
WIKI=P[START:P.index("\n        }",START)]

RUST=r'''
use std::{collections::HashSet,io::{self,BufRead}};
use serde::{Serialize,Deserialize};
use serde_json::{Value,json};
use uuid::Uuid;
'''+HIT+WEB+r'''
enum AppError{Invalid(String)}
fn hit(v:&Value)->SearchHit {
    let s=|key|v[key].as_str().unwrap().to_owned();
    SearchHit{id:Uuid::parse_str(&s("id")).unwrap(),kind:s("kind"),title:s("title"),
        source_ref:v["source_ref"].as_str().map(str::to_owned),content:s("content"),
        scope:s("scope"),score:f64::from_bits(u64::from_str_radix(&s("score_bits"),16).unwrap())}
}
fn hits(v:&Value)->Vec<SearchHit>{v.as_array().unwrap().iter().map(hit).collect()}
fn entry(h:&SearchHit)->Value{json!({"hit":h,"score_bits":format!("{:016x}",h.score.to_bits())})}
fn entries(rows:Vec<SearchHit>)->Value{json!({"ok":true,"hits":rows.iter().map(entry).collect::<Vec<_>>()})}
fn initial(v:&Value)->Vec<SearchHit>{
    let mut rows=if v["original_enabled"].as_bool().unwrap(){hits(&v["exact"])}else{Vec::new()};
    if v["native_enabled"].as_bool().unwrap(){rows.extend(hits(&v["native"]));}
'''+INITIAL+r'''
    rows
}
fn serial(rows:Vec<SearchHit>)->Value{
    let query="fixture-query-marker".to_string();
'''+SERIAL+r'''
    json!({"ok":true,"result":result,"score_bits":rows.iter().map(|r|format!("{:016x}",r.score.to_bits())).collect::<Vec<_>>()})
}
fn extra(mut knowledge:Vec<SearchHit>,rows:Vec<SearchHit>)->Vec<SearchHit>{
'''+EXTRA+r'''
    knowledge
}
fn web(v:&Value)->Result<Vec<WebEvidence>,AppError>{
    let mut web:Vec<WebEvidence>=serde_json::from_value(v["initial"].clone()).unwrap();
    if v["allow_web"].as_bool().unwrap()&&v["page_enabled"].as_bool().unwrap()&&!web.is_empty(){
        let hit=&web[0];
        let page:Option<WebEvidence>=serde_json::from_value(v["page"].clone()).unwrap();
'''+PAGE+r'''
    }
    if v["allow_wiki"].as_bool().unwrap(){
        let wiki:Vec<WebEvidence>=serde_json::from_value(v["wiki"].clone()).unwrap();
'''+WIKI+r'''
    }
    Ok(web)
}
fn main(){
    for line in io::stdin().lock().lines(){
        let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
        let result=match v["op"].as_str().unwrap(){
            "initial"=>entries(initial(&v)),
            "extra"=>entries(extra(hits(&v["initial"]),hits(&v["extra"]))),
            "serial"=>serial(hits(&v["rows"])),
            "web"=>match web(&v){Ok(rows)=>json!({"ok":true,"web":rows}),Err(AppError::Invalid(e))=>json!({"ok":false,"error":e})},
            _=>panic!("invalid operation")
        };
        println!("{}",result);
    }
}
'''

def uid(i):return str(UUID(int=i))
def bits(x):return struct.pack(">d",x).hex()
def hit(i=1,**kw):
    r=dict(id=uid(i),kind="term",title=" synthetic title ",source_ref="fixture-source",
           content="synthetic document",scope="global",score_bits=bits(1.0));r.update(kw);return r
def initial(exact=(),native=(),ee=True,ne=True):
    return dict(op="initial",original_enabled=ee,native_enabled=ne,exact=list(exact),native=list(native))
def extra(a=(),b=()):return dict(op="extra",initial=list(a),extra=list(b))
def serial(rows=()):return dict(op="serial",rows=list(rows))
MARKERS=["","fixture-marker-A","fixture-marker-a","fixture-marker-B","fixture-marker-C","fixture-marker-D","fixture-marker-A\0tail"]
def w(i=1,title="synthetic title",snippet="synthetic snippet"):return dict(title=title,url=MARKERS[i],snippet=snippet)
def web(a=(),b=(),page=None,aw=True,pe=True,ak=True):
    return dict(op="web",initial=list(a),wiki=list(b),page=page,allow_web=aw,page_enabled=pe,allow_wiki=ak)

def cases():
    yield initial()
    yield initial([hit(1),hit(2)], [hit(2,title="later"),hit(3),hit(4),hit(5),hit(6)])
    yield initial([hit(i) for i in range(10)], [hit(20)])
    yield initial([hit(1)], [hit(2)],ee=False)
    yield initial([hit(1)], [hit(2)],ne=False)
    yield initial([hit(1)], [hit(2)],ee=False,ne=False)
    x=initial(ee=False,ne=False);x["exact"]=False;x["native"]=None;yield x
    yield initial([hit(1,title="中"*199+"\0x",content="😀"*649+"\0x",source_ref=None,score_bits=bits(-0.0)),
                   hit(2,title="e\u0301"*101,content="x"*651,source_ref="",scope="\0task",kind="document")])
    yield initial([hit(1,title="a"*199),hit(2,title="a"*200),hit(3,title="a"*201),
                  hit(4,content="b"*649),hit(5,content="b"*650)])
    yield extra([hit(1,title="x"*201,content="😀"*651),hit(1,title="duplicate")],
                [hit(1,title="later"),hit(2,source_ref=None),hit(3,source_ref="")])
    yield extra([hit(i) for i in range(8)],[hit(i) for i in range(4,16)])
    yield extra([hit(i) for i in range(12)],[hit(100)])
    yield extra()
    yield serial([hit(1,title="x"*201,content="😀"*651,source_ref=None,score_bits=bits(-0.0)),
                  hit(1,title="raw duplicate",source_ref=""),hit(3,title="中",content="\0x")])
    yield serial()
    special_bits=[0,0x8000000000000000,1,0x8000000000000001,0x0010000000000000,
                  0x3ff0000000000001,0x7fefffffffffffff,0xffefffffffffffff]
    yield serial([hit(i,score_bits=f"{x:016x}") for i,x in enumerate(special_bits)])
    yield web()
    yield web([w(1),w(1,title="later"),w(2)],ak=False)
    yield web([w(1),w(1,title="later"),w(2)],ak=True)
    yield web([w(1),w(2),w(1)], [w(2,title="later"),w(3),w(3,title="later"),w(6),w(0)])
    yield web([w(1),w(1,title="duplicate")],[w(1,title="wiki")],page=w(1,title="replacement",snippet="\0合成"))
    yield web([w(1)],[w(2)],page=w(2,title="mismatch"))
    yield web([w(1)],[w(2)],page=w(2,title="ignored"),aw=False)
    yield web([w(1)],[w(2)],page=w(2,title="ignored"),pe=False)
    yield web([],[w(1)],page=w(2,title="ignored"))
    yield web([w(6)],page=w(6,title="NUL match"))
    yield web([w(6)],page=w(1,title="NUL mismatch"))
    yield web([w(0)],page=w(0,title="empty match"))
    x=web([w(1)],ak=False,aw=False);x["wiki"]="invalid";x["page"]=7;yield x
    # A mismatching page must be diagnosed before even inspecting wiki.
    x=web([w(1)],page=w(2));x["wiki"]="invalid";yield x
    rng=random.Random(5401)
    for i in range(200):
        def rows():
            return [hit(rng.randrange(0,13),kind=rng.choice(["term","passage",""]),
                        title=rng.choice(["", "中"*201, "A\0B","x"*200]),
                        content=rng.choice(["","😀"*651,"X\0Y","z"*650]),
                        source_ref=rng.choice([None,"","fixture-source\0"]),
                        scope=rng.choice(["global","task",""]),
                        score_bits=bits(rng.choice([0.0,-0.0,1.0,-1.0,0.5])))
                    for _ in range(rng.randrange(0,14))]
        op=i%4
        if op==0:yield initial(rows(),rows(),ee=rng.choice([True,False]),ne=rng.choice([True,False]))
        elif op==1:yield extra(rows(),rows())
        elif op==2:yield serial(rows())
        else:
            a=[w(rng.randrange(len(MARKERS)),title="A"+str(j)) for j in range(rng.randrange(0,12))]
            b=[w(rng.randrange(len(MARKERS)),title="B"+str(j)) for j in range(rng.randrange(0,12))]
            page=rng.choice([None,w(rng.randrange(len(MARKERS)),title="page")])
            yield web(a,b,page,aw=rng.choice([True,False]),pe=rng.choice([True,False]),ak=rng.choice([True,False]))

def held():
    yield initial([hit(id="bad")])
    yield initial([hit(score_bits="7ff8000000000000")])
    yield initial([hit(score_bits="7ff0000000000000")])
    yield initial([hit(source_ref=2)])
    yield initial([hit(title=None)])
    yield initial([hit(title="x"*(1024*1024+1))])
    yield initial([hit(i) for i in range(257)])
    yield extra([hit(i) for i in range(257)],[])
    yield serial([hit(score_bits="nonhex")])
    yield web([dict(title="synthetic",url="not-qualified",snippet="s")])
    yield web([w(1,title=None)])
    yield web([w(1)],page=dict(title="synthetic",url="not-qualified",snippet="s"))
    yield web([w(1)],b=[dict(title="synthetic",url="not-qualified",snippet="s")])
    yield web([w(1) for _ in range(257)])
    yield web([w(1,snippet="x"*(1024*1024+1))])

def run(binary,values):
    raw=("".join(json.dumps(v,ensure_ascii=False)+"\n" for v in values)).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw,timeout=120).splitlines()]

def main():
    ap=argparse.ArgumentParser();ap.add_argument("--fixture-netns",action="store_true",required=True);ap.parse_args()
    libs={k:Path(os.environ["VIDEOROLL_"+k.upper()+"_RLIB"]).resolve() for k in ("serde_json","serde","uuid")}
    values=list(cases());actual=[]
    with tempfile.TemporaryDirectory(prefix="vr-agent-evidence-oracle-") as tmp:
        src=Path(tmp)/"main.rs";binary=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs['serde_json'].parent}",
                        *[f"--extern={k}={v}" for k,v in libs.items()],"-o",str(binary)],check=True,timeout=90)
        for at in range(0,len(values),32):
            v=values[at:at+32];want,got=run(binary,v),run(C,v)
            assert len(want)==len(got)==len(v)
            for i,(a,b) in enumerate(zip(want,got)):
                assert a==b,(at+i,repr(v[i])[:200],repr(a)[:400],repr(b)[:400])
            actual.extend(got)
    assert [h["hit"]["id"] for h in actual[1]["hits"]]==[uid(i) for i in range(1,6)]
    assert actual[1]["hits"][1]["hit"]["title"]==" synthetic title "
    assert actual[7]["hits"][0]["hit"]["title"]=="中"*199+"\0"
    assert actual[7]["hits"][0]["hit"]["content"]=="😀"*649+"\0"
    assert actual[7]["hits"][0]["score_bits"]=="8000000000000000"
    assert len(actual[9]["hits"][0]["hit"]["title"])==201
    assert actual[13]["result"]["results"][0]["title"]=="x"*201
    assert actual[13]["result"]["results"][0]["content"]=="😀"*650
    assert actual[13]["result"]["results"][0]["source"] is None
    assert len(actual[17]["web"])==3 and len(actual[18]["web"])==2
    assert actual[20]["web"][0]["title"]=="replacement"
    assert actual[21]==actual[26]==actual[29]==dict(ok=False,error="page receipt source mismatch")
    h=list(held());assert run(C,h)==[{"ok":False}]*len(h)
    assert json.loads(subprocess.check_output([str(C)],input=b'{"op":"serial","rows":[{"id":"\xff"}]}\n'))=={"ok":False}
    print(f"PASS {len(values)} exact source-extracted Rust/C synthetic agent evidence cases + {len(h)+1} conservative holds; no URI/query/retrieval/DB/model")

if __name__=="__main__":main()
