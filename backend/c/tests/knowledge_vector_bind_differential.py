#!/usr/bin/env python3
"""Synthetic internal knowledge-create vector bind tuple; exact original
Rust source text/hash/literal/model-key and fallback. No DB/SQL/inference,
real config/provider/model/credentials, host/files or live receipt.
"""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_knowledge_vector_bind_test"
INFER=(REPO/"rust/src/subtitle_embedding_infer_v1.rs").read_text()
WRITE=(REPO/"rust/src/subtitle_knowledge_write_v1.rs").read_text()
TEXT=INFER[INFER.index("pub fn embed_text("):INFER.index("pub async fn embed(")]
LITERAL=INFER[INFER.index("fn vector_component("):INFER.index("#[cfg(test)]",INFER.index("fn vector_component("))]
CREATE=WRITE[WRITE.index("    let text = embedding::embed_text("):WRITE.index("    let term = body.term.trim().to_owned();")]
assert "&body.aliases," in CREATE and 'kind == "term" && config.provider == "openai"' in CREATE
CREATE=CREATE.replace("embedding::","").replace("embed(&config, &text).await","outcome").replace('tracing::warn!("term knowledge Embedding unavailable: {err}");','let _=err;')
ORACLE='''use serde_json::{Value,json};use sha2::{Digest,Sha256};use std::io::{self,BufRead};
pub struct Settings{provider:String,model:String}
struct Body{term:String,translation:String,domain:String,title:String,content:String,description:String,aliases:Vec<String>}
#[derive(Debug)] enum AppError{Unavailable}
'''+TEXT+LITERAL+'''
fn run(v:&Value)->Result<Value,AppError>{
 let f=|k:&str|v[k].as_str().unwrap().to_owned();
 let body=Body{term:f("term"),translation:f("translation"),domain:f("domain"),title:f("title"),content:f("content"),description:f("description"),aliases:serde_json::from_value(v["aliases"].clone()).unwrap()};
 let config=Settings{provider:f("provider"),model:f("model")};let kind=v["kind"].as_str().unwrap();
 let outcome=if v["outcome"]==json!(0){Ok(v["vector_bits"].as_array().unwrap().iter().map(|x|f32::from_bits(x.as_u64().unwrap() as u32)).collect::<Vec<_>>())}else{Err(AppError::Unavailable)};
'''+CREATE+'''
 Ok(json!({"ready":true,"status":0,"literal":literal,"embedding_model":model,"embedding_text_hash":hash}))
}
fn main(){for line in io::stdin().lock().lines(){let v:Value=serde_json::from_str(&line.unwrap()).unwrap();println!("{}",run(&v).unwrap_or_else(|_|json!({"ready":false,"status":502,"detail":"upstream temporarily unavailable"})));}}
'''
assert all(x not in ORACLE for x in ("fs::",".await","local_inference::","std::env","sqlx","providers::","endpoint("))
def bits(f):return struct.unpack("<I",struct.pack("<f",f))[0]
BASE=dict(validated=True,load_qualified=True,provider="local",model="synthetic-model",dims=2,outcome=0,vector_bits=[bits(1),bits(-0.5)],kind="term",term="PCB",translation="走线",domain="electronic",title="",content="",description="",aliases=[" alias ","","x:"])
DOC=dict(BASE,kind="document",term="",translation="",title="文档",content="synthetic content")

def cases():
    yield BASE
    yield DOC
    for provider in ("local","openai"):
        for body in (BASE,DOC):
            yield dict(body,provider=provider,outcome=1,vector_bits=None)
            yield dict(body,provider=provider,outcome=0,model=" 中:synthetic ")
            for aliases in ([],[""],["\u3000",""," a ","\u0085x\u202f"],["a"," a ","a"],["a","x:"],["x:","a"],["a\u0000b","\u0000"],["a\n b","🙂"]):
                yield dict(body,provider=provider,aliases=aliases,description="colon: ")
    for v in ([bits(1)],[bits(-1)],[bits(0.0),bits(-0.0),bits(1)], [bits(1e-20),bits(-1e10)], [1,0x7f7fffff],[0x80000001,0x00800000], [bits(0.125),bits(1.25)], [bits(1)]*4096):
        yield dict(BASE,dims=len(v),vector_bits=v)
    yield dict(BASE,provider="openai",vector_bits=[bits(0),bits(-0.0)])
    yield dict(DOC,provider="openai",dims=1,vector_bits=[bits(0)])
    yield dict(BASE,term=" term: ",translation=" trans: ",domain=" end: ",aliases=["all:"],title=" t:",content=" body:",description=" d:")
    yield dict(BASE,term=" \u0085术语\u202f",translation=" 汉化\n",domain="\u200bdomain",content="a\u0000b")
    yield dict(DOC,title=" \u3000标题\u3000 ",content="\n说明\n结束:")
    yield dict(BASE,model="")


def run(exe,rows):
    data="".join(json.dumps(r,separators=(",",":"),ensure_ascii=False)+"\n" for r in rows).encode()
    return [json.loads(line) for line in subprocess.check_output([str(exe)],input=data,timeout=30).splitlines()]

def main():
    rows=list(cases());serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-knowledge-vector-bind-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={serde.parent}",*[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in ("SERDE_JSON","SHA2","HEX")],"-o",str(rust)],check=True)
        a,b=run(rust,rows),run(C,rows);assert len(a)==len(b)==len(rows)
        for i,(expected,actual) in enumerate(zip(a,b)):assert expected==actual,(i,rows[i],expected,actual)
        assert any(x.get("literal") is None and x.get("ready") for x in b) and any(x.get("status")==502 for x in b)
    holds=[dict(BASE,validated=False),dict(BASE,load_qualified=False),dict(BASE,kind="invalid"),dict(BASE,term=" "),dict(DOC,title="",content="\u3000"),dict(BASE,provider="unknown"),dict(BASE,model="a\u0000b"),dict(BASE,model="x"*4097),dict(BASE,dims=0),dict(BASE,dims=4097),dict(BASE,outcome=90),dict(BASE,vector_bits=None),dict(BASE,vector_bits=[bits(1)]),dict(BASE,vector_bits=[bits(0),bits(-0.0)]),dict(BASE,vector_bits=[0x7f800000,bits(1)]),dict(BASE,vector_bits=[0x7fa00000,bits(1)]),dict(BASE,aliases=[None]),dict(BASE,aliases=["x"]*4097),dict(BASE,content="x"*(1024*1024+1))]
    assert run(C,holds)==[dict(ready=False,status=0,detail="fixture hold")]*len(holds)
    ignored=[dict(BASE,provider="openai",outcome=1,vector_bits=[0x7fa00000]),dict(DOC,outcome=1,vector_bits=[0x7f800000])]
    a=run(C,ignored);assert a[0]==dict(ready=True,status=0,literal=None,embedding_model="",embedding_text_hash="") and a[1]["status"]==502
    print(f"PASS {len(rows)} exact original knowledge-create vector bind tuples/outcomes, {len(holds)} conservative holds, {len(ignored)} ignored failed vectors; no model/config/SQL")
if __name__=="__main__":main()
