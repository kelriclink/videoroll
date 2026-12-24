#!/usr/bin/env python3
"""Exact synthetic text/hash vs original Rust embedding helper+alias callsites."""
import hashlib
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_embedding_text_fixture"
SRC=(ROOT/"rust/src/subtitle_embedding_infer_v1.rs").read_text()
COMMON=SRC[SRC.index("pub fn embed_text("):SRC.index("pub fn model_key(")]
REBUILD=(ROOT/"rust/src/subtitle_knowledge_rebuild_v1.rs").read_text()
PROMOTE=(ROOT/"rust/src/subtitle_dictionary_v1.rs").read_text()
R_ALIAS=REBUILD[REBUILD.index("let aliases = row"):REBUILD.index("let text = embedding::embed_text(")]
P_ALIAS=PROMOTE[PROMOTE.index("let aliases: Vec<String> = item"):PROMOTE.index("let embedding_text = crate::subtitle_embedding_infer_v1::embed_text(")]
CREATE=(ROOT/"rust/src/subtitle_knowledge_write_v1.rs").read_text()
assert "&body.aliases," in CREATE[CREATE.index("let text = embedding::embed_text("):CREATE.index("let vector = if text.is_empty()")]
RUST=r'''
use serde_json::{Value,json};
use sha2::{Digest,Sha256};
use std::io::{self,BufRead};
'''+COMMON+r'''
struct Row{aliases:Value}
fn main(){
 for line in io::stdin().lock().lines(){
    let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
    let aliases=match v["mode"].as_str().unwrap(){
      "create"=>match serde_json::from_value::<Vec<String>>(v["aliases"].clone()){
          Ok(a)=>a,Err(_)=>{println!("{}",json!({"ok":false}));continue;}
      },
      "rebuild"=>{let row=Row{aliases:v["aliases"].clone()};
        '''+R_ALIAS+r'''
        aliases
      },
      "promote"=>{let item=&v;
        '''+P_ALIAS+r'''
        aliases
      },
      _=>panic!()
    };
    let f=|key:&str|v[key].as_str().unwrap_or("");
    let text=embed_text(f("kind"),f("term"),f("translation"),f("domain"),&aliases,
                        f("title"),f("content"),f("description"));
    println!("{}",json!({"ok":true,"hash":hash_text(&text),"length":text.len(),"text":text}));
 }
}
'''


def case(mode="create",aliases=None,**fields):
    return {"mode":mode,"aliases":[] if aliases is None else aliases,**fields}


def cases():
    yield case(kind="term",term="  PCB trace  ",translation="走线",domain=" electronics ",
               aliases=["  alias ",""," x "," x "],description="  technical\nnotes ")
    yield case(kind="document",title="记录",content="第1句\n第2句",description="Ω 😀")
    yield case()
    yield case(kind=":",term="  ends:  ",title="　",content="\n",aliases=["",":"])
    yield case(kind="term",translation="\0尾",aliases=["\0","a\0b"],content="\0\n")
    yield case(kind="term",term="\u001c",translation="\u200b",domain="\u0085",title="\ufeff",
               content="\r\n\u00a0\u202f")
    values=[""," ","\u3000"," alias ","x:","\u0085A\u202f","a\0b","y","y"]
    for mode in ("create","rebuild","promote"):
        yield case(mode,values,kind="term",term="题",description=" last: ")
        yield case(mode,["foo"," : "],kind="document",title="a")
        yield case(mode,["  ","foo","  "],kind="term")
        yield case(mode,[None,False,1,{},[]," a ","\u3000","b:"],kind="term")
        yield {"mode":mode,"aliases":{},"kind":"document","title":"synthetic"}
        yield case(mode,[" x\n ","x","x"],kind="term",domain="d")
    rng=random.Random(713)
    alphabet=["","a","双语","Ω","😀"," ","\n","\r","\t","\u00a0","\u3000","\u202f","\u0085",
              "\0",":",",","\u200b","\u001c","\ufeff"]
    def word():return "".join(rng.choice(alphabet) for _ in range(rng.randrange(0,8)))
    for i in range(160):
        mode=("create","rebuild","promote")[i%3]
        aliases=[word() for _ in range(rng.randrange(0,9))]
        if mode!="create" and i%4==0:aliases.extend([None,{},3,False,[]])
        yield case(mode,aliases,**{k:word() for k in ("kind","term","translation","domain","title","content","description")})


def run(binary,cases):
    data=("".join(json.dumps(v,ensure_ascii=False)+"\n" for v in cases)).encode()
    return [json.loads(line) for line in subprocess.check_output([str(binary)],input=data).splitlines()]


def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-embedding-text-oracle-") as tmp:
        src=Path(tmp)/"main.rs";out=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
            *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in ("SERDE_JSON","SHA2","HEX")],
            "-o",str(out)],check=True)
        want,got=run(out,fixtures),run(C,fixtures)
        assert len(want)==len(got)==len(fixtures)
        for i,(a,b) in enumerate(zip(want,got)):
            assert a==b,(i,fixtures[i],a,b)
            if b["ok"]:
                raw=b["text"].encode()
                assert b["length"]==len(raw) and b["hash"]==hashlib.sha256(raw).hexdigest()
        assert got[2]=={"ok":True,"text":"","length":0,"hash":hashlib.sha256(b"").hexdigest()}
    # Pure conservative bounds and invalid caller fields are not a model or
    # Rust behavior claim; ensure no truncated text/hash is returned.
    held=[case(kind="term",term="x"*(1024*1024+1)),
          case(kind="term",aliases=["x"]*4097),
          case(kind="term",term="x"*600000,content="y"*500000),
          case(kind="term",term=None),
          case("unknown",kind="term")]
    assert run(C,held)==[{"ok":False}]*len(held)
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C embedding text/hash cases + {len(held)} conservative bounds/shape holds; no model/network/DB")


if __name__=="__main__":
    main()
