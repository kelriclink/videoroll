#!/usr/bin/env python3
"""Source-extracted generic knowledge post-embedding synthetic bind row oracle."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_knowledge_write_row_driver"
A=(ROOT/"rust/src/subtitle_knowledge_write_v1.rs").read_text()
UP=A[A.index("#[derive(Debug, Deserialize)]\npub struct Upsert"):A.index("pub async fn create(")]
START=A.index("let kind = body.item_type.as_str();",A.index("pub async fn create("))
PRE=A[START:A.index("let text = embedding::embed_text(",START)]
START=A.index("let term = body.term.trim().to_owned();",START)
POST=A[START:A.index("let mut tx = state.db.pool.begin()",START)]
START=A.index("let id = if ",START)+len("let id = if ")
DEDUPE=A[START:A.index(" {",START)]
# Assert the precise source bind-preservation expressions. The oracle models
# only independent fictional update flags; does not execute or emulate SQL.
assert "embedding=COALESCE($12::vector,embedding)" in A
assert "embedding_model=CASE WHEN $13::text<>'' THEN $13 ELSE embedding_model END" in A
assert "embedding_text_hash=CASE WHEN $14::text<>'' THEN $14 ELSE embedding_text_hash END" in A

RUST=r'''
use serde::Deserialize;
use serde_json::{Value,json};
use std::io::{self,BufRead};
#[allow(dead_code)]
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
'''+UP+r'''
fn project(v:Value)->Value{
    let mut body:Upsert=serde_json::from_value(v["body"].clone()).unwrap();
    body.confidence=f64::from_bits(u64::from_str_radix(v["body"]["confidence_bits"].as_str().unwrap(),16).unwrap());
    if validate(&body).is_err(){return json!({"ok":false});}
'''+PRE+POST+r'''
    let eligible='''+DEDUPE+r''';
    let update=eligible&&v["virtual_existing"].as_bool().unwrap();
    let literal=v["binding"]["literal"].as_str();
    let model=v["binding"]["model"].as_str().unwrap();
    let hash=v["binding"]["hash"].as_str().unwrap();
    json!({"ok":true,"confidence_bits":format!("{:016x}",body.confidence.to_bits()),
      "row":{"item_type":kind,"term":term,"normalized_term":normalized,"translation":translation,
             "target_lang":lang,"domain":domain,"aliases":alias_list,"title":title,"content":content,
             "description":description,"sources":sources,"confidence":body.confidence,"status":status,
             "created_by":created_by,"embedding":literal,"embedding_model":model,"embedding_text_hash":hash},
      "dedupe_eligible":eligible,"virtual_mode":if update{"update"}else{"insert"},
      "retain_embedding":update&&literal.is_none(),"retain_embedding_model":update&&model.is_empty(),
      "retain_embedding_hash":update&&hash.is_empty()})
}
fn main(){
    for line in io::stdin().lock().lines(){
        let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
        println!("{}",project(v));
    }
}
'''

def bits(x):return struct.pack(">d",x).hex()
def body(**kw):
    b=dict(item_type="term",target_lang=" zh ",term=" PCB-Width_TEST ",translation=" 合成译文 ",
           domain=" fixture-domain ",aliases=[" PCB ", "PCB", " ", "\u3000A\u00a0"],
           title=" fixture title ",content=" fixture content ",description=" fixture description ",
           sources=[{"marker":"fixture-source","nested":{"n":1,"flag":True}},{"marker":"fixture-source"}],
           confidence_bits=bits(1.0),status=" approved ",created_by=" manual ")
    b.update(kw);return b
def binding(l=False,m=False,h=False):
    return dict(literal="fixture-vector-marker" if l else None,
                model="fixture-model-marker" if m else "",hash="fixture-hash-marker" if h else "")
def case(b=None,existing=False,bind=None):
    return dict(body=body() if b is None else b,virtual_existing=existing,binding=binding() if bind is None else bind)

def cases():
    yield case()
    yield case(existing=True)
    yield case(body(term=" -__-- ",target_lang="\u3000 \t",status="",created_by="\u0085"),existing=True)
    yield case(body(item_type="document",term="  Foo_BAR  ",translation="",title=" T ",content="",aliases=[]),existing=True)
    yield case(body(item_type="document",term="",translation="",title="",content=" D ",target_lang="",status="",created_by=""))
    yield case(body(term="İ ΟΣ_Α\u3000中",translation="  译文😀  ",aliases=["\u0085 A\u2028","A","","A","😀"],
                    description="  😀  ",confidence_bits=bits(-0.0)),existing=True,bind=binding(True,True,True))
    yield case(body(term=" \u200bX ",target_lang=" en-US ",status=" auto_approved ",created_by=" fixture "),
               bind=binding(True,True,True))
    yield case(body(term=" A ",sources=[{},{"array":[1,-2,True,None,{"text":"中😀"}]},{}],confidence_bits=bits(0.0)))
    yield case(body(confidence_bits="0000000000000001"))
    yield case(body(item_type="other"))
    yield case(body(term="\u3000"))
    yield case(body(translation=""))
    yield case(body(item_type="document",title="",content="\n"))
    yield case(body(confidence_bits=bits(1.5)))
    yield case(body(confidence_bits=bits(-0.1)))
    yield case(body(confidence_bits="7ff8000000000000"))
    yield case(body(confidence_bits="7ff0000000000000"))
    yield case(body(sources=[{"marker":"valid"},None]))
    yield case(body(sources=[{"a":1},["not object"]]))
    for kind in ("term","document"):
        for existing in (False,True):
            for l in (False,True):
                for m in (False,True):
                    for h in (False,True):
                        yield case(body(item_type=kind),existing=existing,bind=binding(l,m,h))
    for whitespace in ("\t","\n","\v","\f","\r"," ","\u0085","\u00a0","\u1680",
                       *map(chr,range(0x2000,0x200b)),"\u2028","\u2029","\u202f","\u205f","\u3000"):
        yield case(body(term=whitespace+"A"+whitespace+"B"+whitespace,
                        target_lang=whitespace,status=whitespace,created_by=whitespace,aliases=[whitespace,"X",whitespace+"X"+whitespace]),
                   existing=True,bind=binding(True,False,True))
    yield case(body(aliases=["X"]*1024,sources=[{"fixture":i} for i in range(500)]))
    rng=random.Random(5601)
    words=["","x"," PCB_2 ","中","İ","ΟΣ","ＡＢＣ","é","_","-","a\u0301","\u3000"]
    display=[""," \t ","中文😀","  synthetic  ","\u2028fixture\u2029","ＡＢＣ","é"]
    for i in range(200):
        kind=rng.choice(["term","document","other"])
        b=body(item_type=kind,term=rng.choice(words),translation=rng.choice(display),title=rng.choice(display),
               content=rng.choice(display),description=rng.choice(display),domain=rng.choice(display),
               target_lang=rng.choice([""," zh "," en ","\u3000"]),status=rng.choice([""," pending ","approved"]),
               created_by=rng.choice(["","fixture-marker"," manual "]),
               aliases=rng.choices(display,k=rng.randrange(0,8)),
               sources=[{"marker":rng.choice(display),"n":rng.randrange(-100,100)} for _ in range(rng.randrange(0,4))],
               confidence_bits=bits(rng.choice([-0.0,0.0,0.5,1.0,-1.0,1.1])))
        yield case(b,existing=rng.choice([True,False]),bind=binding(*[rng.choice([True,False]) for _ in range(3)]))

def held():
    yield case(body(term="\u1e9e"))
    yield case(body(term="A\0B"))
    yield case(body(title="synthetic\0title"))
    yield case(body(aliases=["x\0y"]))
    yield case(body(sources=[{"marker":"x\0y"}]))
    yield case(body(sources=[{"floating":0.1}]))
    yield case(body(sources=[{"integer":9007199254740992}]))
    nested=0
    for _ in range(18):nested=[nested]
    yield case(body(sources=[{"nested":nested}]))
    yield case(body(aliases=["X"]*1025))
    yield case(body(content="x"*(1024*1024+1)))
    yield case(body(aliases=[None]))
    yield case(bind=dict(literal="not-qualified",model="",hash=""))
    yield case(bind=dict(literal=None,model="not-qualified",hash=""))
    yield case(bind=dict(literal=None,model="",hash="not-qualified"))

def run(binary,values):
    raw=("".join(json.dumps(x,ensure_ascii=False)+"\n" for x in values)).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw,timeout=120).splitlines()]

def main():
    ap=argparse.ArgumentParser();ap.add_argument("--fixture-netns",action="store_true",required=True);ap.parse_args()
    libs={k:Path(os.environ["VIDEOROLL_"+k.upper()+"_RLIB"]).resolve() for k in ("serde_json","serde")}
    values=list(cases());actual=[]
    with tempfile.TemporaryDirectory(prefix="vr-knowledge-write-row-oracle-") as tmp:
        src=Path(tmp)/"main.rs";binary=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs['serde_json'].parent}",
                        *[f"--extern={k}={v}" for k,v in libs.items()],"-o",str(binary)],check=True,timeout=90)
        for at in range(0,len(values),24):
            part=values[at:at+24];want,got=run(binary,part),run(C,part)
            assert len(want)==len(got)==len(part)
            for i,(a,b) in enumerate(zip(want,got)):
                assert a==b,(at+i,repr(part[i])[:250],repr(a)[:400],repr(b)[:400])
            actual.extend(got)
    assert actual[0]["row"]["normalized_term"]=="pcb width test"
    assert actual[0]["row"]["aliases"]==["PCB","PCB","A"]
    assert actual[1]["virtual_mode"]=="update" and actual[1]["retain_embedding"] and actual[1]["retain_embedding_hash"]
    assert actual[2]["row"]["normalized_term"]=="" and actual[2]["virtual_mode"]=="insert"
    assert actual[3]["virtual_mode"]=="insert" and actual[3]["row"]["normalized_term"]=="foo bar"
    assert actual[4]["row"]["target_lang"]=="zh" and actual[4]["row"]["created_by"]=="manual"
    assert actual[5]["confidence_bits"]=="8000000000000000"
    assert actual[17]==actual[18]=={"ok":False}
    negative=list(held());assert run(C,negative)==[{"ok":False}]*len(negative)
    assert json.loads(subprocess.check_output([str(C)],input=b'{"body":{"term":"\xff"}}\n'))=={"ok":False}
    print(f"PASS {len(values)} exact source-extracted Rust/C generic knowledge bind row cases + "
          f"{len(negative)+1} explicit holds; no actual model/hash/SQL/DB/lookup/persistence")

if __name__=="__main__":main()
