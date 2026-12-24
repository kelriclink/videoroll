#!/usr/bin/env python3
"""Pure synthetic RAG cue sampling/evidence context vs original source."""
import hashlib
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile
from uuid import UUID

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_rag_context_driver"
SRC=(ROOT/"rust/src/rag.rs").read_text()
HELPERS=SRC[SRC.index("fn prompt_from_hits("):SRC.index("fn embedding_endpoint(")]
EARLY=SRC[SRC.index("if (!settings.enabled && !original.enabled) || cues.is_empty()"):SRC.index("let mut query = SearchKnowledge",SRC.index("if (!settings.enabled && !original.enabled) || cues.is_empty()"))]
EARLY=EARLY.replace("return Ok(ResearchContext {","return (String::new(),ResearchContext {")
MERGE=SRC[SRC.index("let mut seen = HashSet::new();",SRC.index("// Stable exact-term-first merge.")):SRC.index("let gate = original.enabled",SRC.index("// Stable exact-term-first merge."))]
RUST=r'''
use serde_json::{Value,json};
use uuid::Uuid;
use sha2::Digest;
use std::{collections::HashSet,io::{self,BufRead}};
mod subtitles{pub struct SubtitleCue{pub text:String}}
struct SearchHit{id:Uuid,kind:String,source_ref:Option<String>,content:String}
struct ResearchContext{evidence_ids:Vec<Uuid>,prompt:String,digest:String}
struct Original{enabled:bool,top_k:usize}
struct Settings{enabled:bool,max_items:usize,max_context_chars:usize}
'''+HELPERS+r'''
fn hits(v:&Value)->Vec<SearchHit>{
 v.as_array().unwrap().iter().map(|r|SearchHit{
    id:Uuid::parse_str(r["id"].as_str().unwrap()).unwrap(),
    kind:r["kind"].as_str().unwrap().into(),
    source_ref:r["source_ref"].as_str().map(str::to_owned),
    content:r["content"].as_str().unwrap().into()
 }).collect()
}
fn prepare(v:&Value)->(String,ResearchContext){
 let original=Original{enabled:v["original_enabled"].as_bool().unwrap(),
     top_k:v["original_top_k"].as_u64().unwrap() as usize};
 let settings=Settings{enabled:v["native_enabled"].as_bool().unwrap(),
     max_items:v["native_max_items"].as_u64().unwrap() as usize,
     max_context_chars:v["max_context_chars"].as_u64().unwrap() as usize};
 let all:Vec<_>=v["cues"].as_array().unwrap().iter().map(|x|subtitles::SubtitleCue{text:x.as_str().unwrap().into()}).collect();
 let cues=&all;
 '''+EARLY+r'''
 let mut hits_out=Vec::new();
 if original.enabled{hits_out=hits(&v["exact"]);hits_out.extend(hits(&v["vector"]));}
 if settings.enabled{hits_out.extend(hits(&v["native"]));}
 let mut hits=hits_out;
 '''+MERGE+r'''
 (source,prepared)
}
fn main(){
 for line in io::stdin().lock().lines(){
    let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
    let (sample,r)=prepare(&v);
    println!("{}",json!({"ok":true,"sample":sample,"prompt":r.prompt,
       "evidence_ids":r.evidence_ids,"digest":r.digest}));
 }
}
'''


def hit(n,content="synthetic",kind="term",source=None,id=None):
    return {"id":id or str(UUID(int=n)),"kind":kind,"source_ref":source,"content":content}


def case(cues=None,exact=None,vector=None,native=None,original_enabled=True,native_enabled=True,
         original_top_k=8,native_max_items=8,max_context_chars=3600):
    return {"cues":["synthetic cue"] if cues is None else cues,"exact":exact or [],
        "vector":vector or [],"native":native or [],"original_enabled":original_enabled,
        "native_enabled":native_enabled,"original_top_k":original_top_k,"native_max_items":native_max_items,
        "max_context_chars":max_context_chars}


def cases():
    yield case(exact=[hit(1)],original_enabled=False,native_enabled=False)
    yield case(cues=[],exact=[hit(1)])
    yield case(cues=[" ","\u3000","\u0085"],exact=[hit(1)])
    yield case()
    yield case(cues=["   Hello ","电路\n技术","\u3000","😀","\0x "],exact=[hit(1,"词条\0正文")])
    a=hit(1,"exact wins",source=None)
    a2=hit(1,"vector duplicate",source="")
    b=hit(2,"vector unique",kind="passage",source="")
    c=hit(2,"native duplicate")
    d=hit(3,"native unique",source="synthetic-source")
    yield case(exact=[a],vector=[a2,b],native=[c,d])
    yield case(exact=[a],vector=[a2,b],native=[c,d],original_enabled=False)
    yield case(exact=[a],vector=[a2,b],native=[c,d],native_enabled=False)
    yield case(exact=[a],vector=[b],native=[d],original_top_k=1,native_max_items=2,native_enabled=False)
    yield case(exact=[a],vector=[b],native=[d],original_top_k=1,native_max_items=0,native_enabled=False)
    yield case(exact=[a],native=[d],original_top_k=0,native_max_items=0)
    yield case(exact=[hit(17,"one",id="00000000-0000-0000-0000-00000000000a"),
                      hit(18,"duplicate",id="UrN:UuId:00000000-0000-0000-0000-00000000000A")])
    yield case(cues=[f"  cue {i:03d}  " if i%6 else " " for i in range(100)])
    for n in (1,8,16,17,24,31,32,33,40,48,49,50,70,128):
        yield case(cues=[f" cue{i} " for i in range(n)])
    yield case(cues=["😀"*2999,"next"," another"])
    yield case(cues=["😀"*3001,"later"])
    yield case(cues=["\u3000"*2000+"字"*2999,"文"])
    yield case(exact=[hit(1,"字😀"*1000),hit(2,"second")],max_context_chars=20)
    yield case(exact=[hit(1,"字😀"*1000),hit(2,"second")],max_context_chars=500)
    yield case(exact=[hit(1,"word"*500),hit(2,"word"*500),hit(3,"third")],max_context_chars=8000)
    yield case(exact=[hit(1,"no room",source="界"*9000),hit(2,"must skip")],max_context_chars=300)
    yield case(exact=[hit(1,"",source="\0"),hit(2,"\0",kind="\0")],max_context_chars=300)
    yield case(exact=[hit(i,"",source="") for i in range(1,45)],original_top_k=100,native_max_items=100,max_context_chars=99999)
    rng=random.Random(47273)
    alphabet=["","A","中","Ω","😀"," ","\n","\r","\t","\u3000","\u0085","\0","!","："]
    def word(maxn):return "".join(rng.choice(alphabet) for _ in range(rng.randrange(maxn)))
    for i in range(100):
        def group():
            return [hit(rng.randrange(1,30),word(90),rng.choice(("term","passage",word(8))),
                        rng.choice((None,"",word(20)))) for _ in range(rng.randrange(0,15))]
        yield case(cues=[word(80) for _ in range(rng.randrange(0,80))],exact=group(),vector=group(),native=group(),
            original_enabled=rng.choice((False,True)),native_enabled=rng.choice((False,True)),
            original_top_k=rng.choice((0,1,8,20,30,100)),native_max_items=rng.choice((0,1,8,20,100)),
            max_context_chars=rng.choice((0,300,500,1100,3600,8000,10000)))


def run(binary,fixtures):
    data=("".join(json.dumps(v,ensure_ascii=False)+"\n" for v in fixtures)).encode()
    return [json.loads(line) for line in subprocess.check_output([str(binary)],input=data).splitlines()]


def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-rag-context-oracle-") as tmp:
        src=Path(tmp)/"main.rs";rust=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
            *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in ("SERDE_JSON","UUID","SHA2","HEX")],
            "-o",str(rust)],check=True)
        want,got=run(rust,fixtures),run(C,fixtures)
        assert len(want)==len(got)==len(fixtures)
        for i,(a,b) in enumerate(zip(want,got)):
            assert a==b,(i,a,b)
        assert all(got[i]["digest"]=="" for i in range(3))
        assert got[3]["digest"]==hashlib.sha256(b"").hexdigest()
        assert got[5]["evidence_ids"]==[str(UUID(int=i)) for i in (1,2,3)]
        assert "exact wins" in got[5]["prompt"] and "vector duplicate" not in got[5]["prompt"]
        assert any(len(v["prompt"])>8000 for v in got) # original intro may overshoot
        assert any(len(v["sample"])==3000 for v in got)
    held=[case(cues=["x"*(1024*1024+1)]),case(exact=[hit(1,"x"*(1024*1024+1))]),
          case(exact=[hit(i) for i in range(257)]),case(exact=[hit(1,id="not-uuid")])]
    assert run(C,held)==[{"ok":False}]*len(held)
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C RAG sample/context/digest vectors +4 conservative holds; no retrieval/model/DB")


if __name__=="__main__":
    main()
