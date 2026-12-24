#!/usr/bin/env python3
"""Offline native RAG lexical score vs original Rust tokens/lexical."""
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_rag_lexical_score_fixture"
SRC=(ROOT/"rust/src/rag.rs").read_text()
SOURCE=SRC[SRC.index("fn tokens("):SRC.index("fn cosine(")]
# Reuse exact source function, and expose independent token/intersection
# counts as test evidence (not additional native retrieval behavior).
RUST=r'''
use std::{collections::HashSet,io::{self,BufRead}};
use serde_json::{Value,json};
'''+SOURCE+r'''
fn main(){
 for line in io::stdin().lock().lines(){
    let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
    let query=v["query"].as_str().unwrap();let doc=v["doc"].as_str().unwrap();
    let score=lexical(query,doc,&v["keywords"]);
    let q=tokens(query);
    let mut d=HashSet::new();let mut exact=false;
    if !q.is_empty(){
       d=tokens(&doc.chars().take(10000).collect::<String>());
       if let Some(items)=v["keywords"].as_array(){
          for value in items{if let Some(s)=value.as_str(){d.extend(tokens(s));}}
       }
       exact=doc.to_lowercase().contains(&query.to_lowercase());
    }
    println!("{}",json!({"ok":true,"score":score,"query_tokens":q.len(),
       "document_tokens":d.len(),"hits":q.intersection(&d).count(),"exact_substring":exact}));
 }
}
'''


def case(query,doc,keywords=None):
    return {"query":query,"doc":doc,"keywords":[] if keywords is None else keywords}


def cases():
    yield case("","anything",["x"])
    yield case(" ", "中文", ["foo"])
    yield case("GPU","GPU")
    yield case("GPU","graphics processing unit")
    yield case("GPU","graphics processing unit",["GPU","gpu","gpu",{},False,17])
    yield case("Gpu","The gPu device")
    yield case("电路测试","原理电路与测试记录")
    yield case("电路","电 路")
    yield case("电路","电路")
    yield case("x","x")
    yield case("é","é")
    yield case("é e","E")
    yield case("㐀㐁","㐀 㐁")
    yield case("𠀀","𠀀")
    yield case("あいう","あい")
    yield case("ΩΣ","ωσ")
    yield case("ΟΣ","ος")
    yield case("ΟΣa","οσa")
    yield case("İ","i\u0307")
    yield case("Straße","STRAẞE")
    yield case("Ⅳ","ⅳ")
    yield case("²","²")
    yield case("१२३","१२")
    yield case("a","a中")
    yield case("in","in中")
    yield case("in","in ")
    yield case("in中","in 中")
    yield case("the","the")
    yield case("the ","the")
    yield case("the中","the中")
    yield case("that and this","that and this")
    yield case("alpha\0beta","before ALPHA\0BETA after")
    yield case("word  word","word word")
    yield case("needle","x"*10001+"needle")
    yield case("needle","x"*8001+"needle")
    yield case("needle","x"*7998+" needle")
    yield case("İ"*8001,"İ"*8001)
    yield case("a "*3999+"needle","needle")
    yield case("the","a",["the ","the","the中","中the"])
    yield case("word","word",{"not":"array"})
    yield case("word","word",None)
    # Unique tokens cardinality break, independent union for each keyword.
    many=" ".join(f"w{i:04d}" for i in range(2800))
    cjk="".join(chr(0x4e00+i) for i in range(1800))
    yield case("w0000 w2499 w2500 w2799",many)
    yield case(many,many)
    yield case(cjk,cjk[::-1])
    yield case("w2799",many,[many,"w2799"])
    yield case("needle", "😀"*10000+"needle", ["needle"])
    yield case("ω", "😀"*9999+"Ωx")
    rng=random.Random(45012)
    tokens=["PCB","GPU","and","that","you","in","the","a","X","ΩΣ","Σ","İ","Straße","²","Ⅳ","𠀀",
            "电","路","测试","㐀","あ","१२","😀","\u3000","\0"," ","\n","-","_","!","/","é","ա","ᾈ","\u0301"]
    def text(maximum):return "".join(rng.choice(tokens) for _ in range(rng.randrange(maximum)))
    for _ in range(180):
        yield case(text(25),text(65),[text(18),None,{},text(18),17])


def run(binary,items):
    data=("".join(json.dumps(v,ensure_ascii=False)+"\n" for v in items)).encode()
    return [json.loads(line) for line in subprocess.check_output([str(binary)],input=data).splitlines()]


def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-rag-score-oracle-") as tmp:
        src=Path(tmp)/"main.rs";rust=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
                        f"--extern=serde_json={lib}","-o",str(rust)],check=True)
        want,got=run(rust,fixtures),run(C,fixtures)
        assert len(want)==len(got)==len(fixtures)
        for i,(a,b) in enumerate(zip(want,got)):
            assert a==b,(i,{k:str(v)[:140] for k,v in fixtures[i].items()},a,b)
        assert got[2]["score"]==1.0 and got[3]["score"]==0.0
        assert got[4]["hits"]==1 and got[4]["exact_substring"] is False
        assert got[33]["exact_substring"] is True
    # Pure conservative holds; unassigned ICU codepoint not assumed safe
    # across Rust Unicode table versions. Empty q skips document/keywords.
    held=[case("word","x"*(1024*1024+1)),case("word","word",["x"]*1025),
          case("word","\u0378"),case("word",None),case(None,"word")]
    assert run(C,held)==[{"ok":False}]*len(held)
    assert run(C,[case("",None,["x"]*1025)])==[{"ok":True,"score":0.0,"query_tokens":0,
        "document_tokens":0,"hits":0,"exact_substring":False}]
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C native lexical scores and token counts +5 conservative holds; no vector/model/DB")


if __name__=="__main__":
    main()
