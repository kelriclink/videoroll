#!/usr/bin/env python3
"""Synthetic agent term acceptance vs original Rust source; no model or lookup."""
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_agent_terms_driver"
A=(ROOT/"rust/src/agent.rs").read_text()
T=(ROOT/"rust/src/media/translation_context.rs").read_text()
Q=(ROOT/"rust/src/media/translation_quality.rs").read_text()
K=(ROOT/"rust/src/subtitle_knowledge_write_v1.rs").read_text()
TERMS=A[A.index("fn terms_from_result("):A.index("// Suppress suggestions")]
RETAIN=A[A.index("    terms.retain(|m| {",A.index("async fn suppress_conflicts")):A.index("    let settings",A.index("async fn suppress_conflicts"))].replace("task.glossary","glossary")
MENTIONS=T[T.index("pub fn mentions("):T.index("fn field(",T.index("pub fn mentions("))]
NORM=T[T.index("fn norm("):T.index("fn memory_id(",T.index("fn norm("))]
CLEAN=T[T.index("fn clean("):T.index("fn terminal(")]
QUALITY_NORM=Q[Q.index("fn norm("):Q.index("// Decimal arithmetic")]
GLOSSARY=Q[Q.index("pub(crate) fn glossary_key("):Q.index("// Drop lower-priority memory entries")]
KEY=K[K.index("pub(crate) fn normalize_term("):K.index("fn validate(",K.index("pub(crate) fn normalize_term("))]
RUST=r'''
use serde_json::{Value,json};
use std::{collections::HashSet,io::{self,BufRead}};
mod subtitle_knowledge_write_v1 {'''+KEY+r'''}
mod media {
 pub mod translation_context {
 use unicode_normalization::UnicodeNormalization;
 '''+CLEAN+NORM+MENTIONS+r'''
 }
 pub mod translation_quality {
 use serde_json::Value;
 use unicode_normalization::UnicodeNormalization;
 '''+QUALITY_NORM+GLOSSARY+r'''
 }
}
#[derive(Clone)]
struct VerifiedTerm{source:String,target:String,note:String}
'''+TERMS+r'''
fn value(terms:&[VerifiedTerm])->Value{
 json!(terms.iter().map(|t|json!({"source":t.source,"target":t.target,"note":t.note})).collect::<Vec<_>>())
}
fn main(){
 for line in io::stdin().lock().lines(){
  let row:Value=serde_json::from_str(&line.unwrap()).unwrap();
  let mut terms=terms_from_result(&row["result"],row["source"].as_str().unwrap());
  let accepted=value(&terms);let glossary=&row["glossary"];
 '''+RETAIN+r'''
  println!("{}",json!({"accepted":accepted,"survivors":value(&terms)}));
 }
}
'''

def term(source,target="T",note=""):
    return dict(source=source,target=target,note=note)

def case(source="",terms=None,glossary=None,**kw):
    return dict(source=source,result=kw.get("result",dict(terms=terms)),glossary=glossary)

def cases():
    yield case()
    yield case("PCB traces",result=[])
    yield case("source",result={"terms":42})
    yield case("PCB traces have copper",[
        term(" PCB "," 印制板 ","  untrimmed note  "),term("missing"),term("pcb","duplicate"),
        term("traces"),term("cop"),term("", "T"),term("copper","")])
    yield case("aPCB PCB2 PCB. PCB- x PCB_ 中PCB文",[term("PCB"),term("PCB2"),term("PCB-"),term("PCB_")])
    yield case("ＡＢＣ Straße ΟΣ σ ς 電路测试 \x00x",[term("abc"),term("ABC"),term("ＡＢＣ"),
        term("Straße"),term("STRASSE"),term("ΟΣ"),term("ος"),term("οσ"),term("ς"),
        term("電路"),term("测试"),term("\x00"),term("x")])
    yield case("A B C",[None,1,[],{},{"source":"A","target":7},term("A",note=["x"]),term("B"),term("C")],{"a":7,"B":None})
    yield case("alpha-beta alpha_beta alpha beta",[term("alpha-beta"),term("alpha_beta"),term("alpha beta")],{"ＡＬＰＨＡ＿ＢＥＴＡ":"t"})
    yield case("a b",[term("\u00a0a\u3000","\u0085T\u2028", "🧪"*181),term("b","t","\x00x")])
    yield case("x"*100+" "+"y"*101+" z",[term("x"*100,"中"*160),term("y"*101),term("z","中"*161)])
    yield case("A"+" "*4001+"late",[term("late"),term("A")])
    yield case("a"*4000+" late",[term("late"),term("a")])
    yield case("token",[None]*59+[term("token"),term("ignored")])
    yield case("token",[None]*60+[term("token")])
    many=[f"k{i:02d}" for i in range(35)]
    yield case(" ".join(many),[term(t) for t in many],{k:"T" for k in many[:25]})
    yield case(" ".join(many),[term(t) for t in many],None)
    yield case("ＡＢＣ Straße",[term("ABC"),term("ＡＢＣ"),term("Straße")],{"strasse":"x","abc":"y"})
    rng=random.Random(20261224)
    words=["A","b","c","ABC","PCB-2","PCB_2","ＡＢＣ","电路","Straße","Σ","ς","é","é","İ","i","ος","οσ","Ω","-","_","🧪","x\x00y"]
    for _ in range(180):
        chosen=rng.choices(words,k=rng.randrange(0,35))
        source=" ".join(chosen)
        rows=[term(rng.choice(words),rng.choice(["T"," 译法 ","","🧪","\x00"]),rng.choice(["",None," note ","中文"*100])) for _ in range(rng.randrange(0,74))]
        glossary={rng.choice(words):rng.choice(["T",None,7]) for _ in range(rng.randrange(0,8))}
        yield case(source,rows,glossary)

def run(binary,fixtures):
    raw="".join(json.dumps(x,ensure_ascii=False)+"\n" for x in fixtures).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw).splitlines()]

def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-agent-terms-oracle-") as tmp:
        src=Path(tmp)/"main.rs";binary=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
            *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in ("SERDE_JSON","UNICODE_NORMALIZATION")],
            "-o",str(binary)],check=True)
        expected,actual=run(binary,fixtures),run(C,fixtures)
        assert len(expected)==len(actual)==len(fixtures)
        for i,(a,b) in enumerate(zip(expected,actual)):
            assert a==b,(i,a,b)
        assert len(actual[14]["accepted"])==25 and not actual[14]["survivors"]
        assert actual[13]==dict(accepted=[],survivors=[])
        assert len(actual[8]["accepted"][0]["note"])==180
    held=[case("x"*(1024*1024+1),[]),case("abc",result={str(i):i for i in range(257)}),
          case("abc",[term("abc",note="x"*(1024*1024+1))]),
          case("abc",[term("abc")],{str(i):"x" for i in range(257)})]
    assert run(C,held)==[{"held":True}]*len(held)
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C agent term acceptance +4 conservative holds; no model/retrieval/DB")
if __name__=="__main__":
    main()
