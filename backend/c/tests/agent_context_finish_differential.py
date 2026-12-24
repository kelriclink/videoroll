#!/usr/bin/env python3
"""Source-extracted agent final-context differential, synthetic inert text only."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile
from uuid import UUID

ROOT = Path(__file__).resolve().parents[3]
C = ROOT / "backend/c/.deps/cmake-debug/vr_agent_context_finish_driver"
A = (ROOT / "rust/src/agent.rs").read_text()
P = (ROOT / "rust/src/agent_parallel.rs").read_text()
T = (ROOT / "rust/src/media/translation_context.rs").read_text()
G = (ROOT / "rust/src/rag.rs").read_text()
SOURCE = A[A.index("fn research_source("):A.index("fn search_uri(")]
TERMS = A[A.index("fn terms_from_result("):A.index("// Suppress suggestions")]
MERGE = A[A.index("fn merge_result("):A.index("// Persist attempts")]
MENTIONS = T[T.index("pub fn mentions("):T.index("fn field(", T.index("pub fn mentions("))]
NORM = T[T.index("fn norm("):T.index("fn memory_id(", T.index("fn norm("))]
CLEAN = T[T.index("fn clean("):T.index("fn terminal(")]
CONTEXT = G[G.index("#[derive(Debug, Default, Serialize, Deserialize, Clone)]\npub struct ResearchContext"):
            G.index("fn prompt_from_hits(")]
WEB_START = A.index("#[derive(Debug, Clone, Serialize, Deserialize)]\npub struct WebEvidence")
WEB = A[WEB_START:A.index("#[derive(Debug, Clone, Serialize, Deserialize)]\nstruct ToolStep")]
SERIAL_START = A.index("let mut seen = combined", A.index("let mut combined = merge_result("))
SERIAL = A[SERIAL_START:A.index("\n\n", SERIAL_START)]
PARALLEL_START = P.index("let mut seen=base.evidence_ids", P.index("base=merge_result("))
PARALLEL = P[PARALLEL_START:P.index("let mut tx=fenced", PARALLEL_START)]

RUST = r'''
use serde::{Serialize,Deserialize};
use serde_json::{Value,json};
use uuid::Uuid;
use sha2::{Digest,Sha256};
use std::{collections::HashSet,io::{self,BufRead}};
struct SubtitleCue{text:String}
struct SearchHit{id:Uuid,content:String}
mod media {
 pub mod translation_context {
 use unicode_normalization::UnicodeNormalization;
 '''+CLEAN+NORM+MENTIONS+r'''
 }
}
'''+WEB+CONTEXT+SOURCE+TERMS+MERGE+r'''
fn serial(mut combined:ResearchContext,documents:Vec<SearchHit>)->ResearchContext{
'''+SERIAL+r'''
 combined
}
fn parallel(mut base:ResearchContext,documents:Vec<SearchHit>)->ResearchContext{
'''+PARALLEL+r'''
 base
}
fn main(){
 for line in io::stdin().lock().lines(){
    let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
    let cues:Vec<_>=v["cues"].as_array().unwrap().iter().map(|s|SubtitleCue{text:s.as_str().unwrap().into()}).collect();
    let source=research_source(&cues);
    let mode=v["mode"].as_str().unwrap();
    if mode=="sample"{
        println!("{}",json!({"ok":true,"sample":source}));continue;
    }
    let initial=ResearchContext{
      evidence_ids:serde_json::from_value(v["base"]["ids"].clone()).unwrap(),
      prompt:v["base"]["prompt"].as_str().unwrap().into(),
      digest:"ignored-base-marker".into()
    };
    let web:Vec<WebEvidence>=serde_json::from_value(v["web"].clone()).unwrap();
    let documents:Vec<_>=v["docs"].as_array().unwrap().iter().map(|r|SearchHit{
      id:Uuid::parse_str(r["id"].as_str().unwrap()).unwrap(),content:r["content"].as_str().unwrap().into()
    }).collect();
    let merged=merge_result(initial,&source,&v["final"],&web);
    let result=if mode=="serial"{serial(merged,documents)}else if mode=="parallel"{parallel(merged,documents)}else{merged};
    println!("{}",json!({"ok":true,"sample":source,"context":result}));
 }
}
'''

def uid(i):
    return str(UUID(int=i))


def term(source, target="译法", **extra):
    return dict(source=source,target=target,**extra)


def web(i=1, title="synthetic title", snippet="synthetic excerpt"):
    return dict(title=title,url=f"fixture:{i}",snippet=snippet)


def doc(i, text="synthetic document"):
    return dict(id=uid(i),content=text)


def case(cues=(),mode="merge",final=None,base="",ids=(),webs=(),docs=()):
    return dict(cues=list(cues),mode=mode,final=final,base=dict(prompt=base,ids=list(ids)),
                web=list(webs),docs=list(docs))


def cases():
    for n in (0,1,2,23,24,25,47,48,49,100):
        yield case([f"  Cue {i}  " for i in range(n)],mode="sample")
    yield case(["\u3000 A \u00a0","\u0085","\0","\u2028X\r\n","  "],mode="sample")
    yield case(["😀"*3599+"中","X"],mode="sample")
    yield case(["😀"*3600+"X"],mode="sample")
    yield case()
    yield case(["PCB board"],final={"summary":"A synthetic explanation","terms":[term("PCB"),term("missing")]})
    yield case([" PCB board ","电路测试"],final={"summary":"\0 raw\n","terms":[term(" PCB "," 中 \u3000"),term("pcb","duplicate"),term("电路","例")]},
               base="base\0\n",ids=[uid(2),uid(2),uid(1)])
    yield case(["A"],final={"summary":42,"terms":[term("A","T"),term("missing"),None]})
    yield case(["A"],final=["not object"])
    yield case(final={"summary":"😀"*1801},base="base")
    yield case(final={"summary":" \n\0 "})
    yield case(webs=[web(i,title=f"T{i}",snippet="中"*701) for i in range(1,6)])
    yield case(webs=[web(title="😀"*6000,snippet="not all printed"),web(2)])
    yield case(webs=[web(title="\0 title\n",snippet="x\0y\n")])
    for remaining in (99,100,101):
        wrapper="\n【公开检索资料 1】"+" (fixture:1)：\n"
        title="X"*(4000-remaining-len(wrapper))
        yield case(webs=[web(title=title,snippet=""),web(2,title="second",snippet="S"*710),web(3)])
    tokens=[f"k{i:02d}" for i in range(32)]
    yield case([" ".join(tokens)],final={"terms":[term(t,"中"*160) for t in tokens]},
               webs=[web(1),web(2)],base="base")
    yield case(["PCB"],final={"terms":[None]*59+[term("PCB"),term("PCB","later")]})
    yield case(["PCB"],final={"terms":[None]*60+[term("PCB")]})
    yield case(base="😀"*12001,final={"summary":"truncated"})
    yield case(base="x"*11999,final={"summary":"Y"})
    for mode in ("merge","serial","parallel"):
        for remaining in (0,1,99,100,101,149,800,1000):
            yield case(mode=mode,base="中"*(12000-remaining),ids=[uid(2),uid(2),uid(1)],
                       docs=[doc(2,"duplicate"),doc(3,"X"*800),doc(3,"duplicate"),doc(4,"\0🐟")])
        for count in (0,48,49,50,51,200):
            yield case(mode=mode,ids=[uid(i) for i in range(count)],docs=[doc(250),doc(251),doc(250),doc(252)])
    yield case(mode="serial",docs=[doc(1,"中"*651),doc(2,"x\0y")])
    yield case(mode="parallel",docs=[doc(1,"中"*651),doc(2,"x\0y")])
    rng=random.Random(5301)
    words=["A","B","PCB","CPU","电路","测试","a-b","x_y","A1","A\0B"]
    for i in range(180):
        cues=[" ".join(rng.choices(words,k=rng.randrange(0,9))) for _ in range(rng.randrange(0,70))]
        final={"summary":rng.choice([None,"",42,"😀"*1900,"synthetic\0摘要"]),
               "terms":[term(rng.choice(words),rng.choice(["T","  中  ","","😀","\0"])) for _ in range(rng.randrange(0,40))]}
        yield case(cues,mode=rng.choice(["merge","serial","parallel"]),final=final,
                   base=rng.choice(["","base","中"*rng.randrange(0,12005)]),
                   ids=[uid(x) for x in rng.choices(range(60),k=rng.randrange(0,53))],
                   webs=[web(j,title="T"*rng.randrange(0,1500),snippet="中"*rng.randrange(0,901))
                         for j in range(rng.randrange(0,7))],
                   docs=[doc(rng.randrange(60),rng.choice(["","X"*651,"\0合成😀"])) for _ in range(rng.randrange(0,12))])


def held():
    yield case(["x"*(1024*1024+1)],mode="sample")
    yield case([None],mode="sample")
    yield case(["Σ"],final={"terms":[term("Σ")]})  # deliberately unqualified mentions domain
    yield case(["ABC"],final={"terms":[term("é")]})
    yield case(base="x"*(1024*1024+1))
    yield case(final={"summary":"x"*(1024*1024+1)})
    yield case(ids=["not UUID"])
    yield case(ids=[uid(i) for i in range(257)])
    yield case(docs=[doc(i) for i in range(257)])
    yield case(webs=[web() for _ in range(257)])
    yield case(webs=[{"title":None,"url":"fixture:1","snippet":"s"}])
    yield case(docs=[{"id":uid(1),"content":None}])
    yield case(final={str(i):i for i in range(257)})


def run(binary,values):
    raw=("".join(json.dumps(x,ensure_ascii=False)+"\n" for x in values)).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw,timeout=120).splitlines()]


def main():
    ap=argparse.ArgumentParser();ap.add_argument("--fixture-netns",action="store_true",required=True);ap.parse_args()
    keys=("SERDE_JSON","SERDE","UUID","SHA2","HEX","UNICODE_NORMALIZATION")
    libs={k.lower():Path(os.environ[f"VIDEOROLL_{k}_RLIB"]).resolve() for k in keys}
    values=list(cases());actual=[]
    with tempfile.TemporaryDirectory(prefix="vr-agent-finish-oracle-") as tmp:
        src=Path(tmp)/"main.rs";binary=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs['serde_json'].parent}",
                        *[f"--extern={k}={v}" for k,v in libs.items()],"-o",str(binary)],check=True,timeout=90)
        for at in range(0,len(values),24):
            part=values[at:at+24];want,got=run(binary,part),run(C,part)
            assert len(want)==len(got)==len(part)
            for i,(a,b) in enumerate(zip(want,got)):
                assert a==b,(at+i,repr(part[i])[:200],repr(a)[:350],repr(b)[:350])
                if "context" in b:
                    r=b["context"];assert hashlib.sha256(r["prompt"].encode()).hexdigest()==r["digest"]
            actual.extend(got)
    assert actual[1]["sample"]=="Cue 0\nCue 0"
    assert actual[5]["sample"].splitlines()[24]=="Cue 1"
    assert actual[7]["sample"].splitlines()[24]=="Cue 24"
    assert actual[14]["context"]["prompt"].endswith("PCB → 译法\n")
    for rem in (99,100,101):
        ss=case(mode="serial",base="X"*(12000-rem),docs=[doc(1,"A")])
        pp=case(mode="parallel",base="X"*(12000-rem),docs=[doc(1,"A")])
        x,y=run(C,[ss,pp])
        assert x["context"]["evidence_ids"]==[uid(1)]
        assert ("动态检索" in x["context"]["prompt"])==(rem>100)
        assert y["context"]["evidence_ids"]==([uid(1)] if rem>=100 else [])
        assert ("子Agent检索" in y["context"]["prompt"])==(rem>=100)
    negative=list(held())
    assert run(C,negative)==[{"ok":False}]*len(negative)
    assert json.loads(subprocess.check_output([str(C)],input=b'{"cues":["\xff"],"mode":"sample"}\n'))=={"ok":False}
    print(f"PASS {len(values)} exact source-extracted Rust/C agent final-context cases + 6 dynamic threshold checks + "
          f"{len(negative)+1} conservative holds; no actual corpus/query/model/web")


if __name__=="__main__":
    main()
