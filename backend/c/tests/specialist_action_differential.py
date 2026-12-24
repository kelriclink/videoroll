#!/usr/bin/env python3
"""Pure inert specialist decisions vs original Rust source."""
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_specialist_action_driver"
A=(ROOT/"rust/src/agent_tools.rs").read_text()
T=(ROOT/"rust/src/media/translation_context.rs").read_text()
QUERY=A[A.index("#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]"):A.index("    pub(super) async fn knowledge(")]+"}\n"
ACTION=A[A.index("#[derive(Deserialize)]",A.index("// The specialist can request")):A.index("#[cfg(test)]",A.index("// The specialist can request"))]
MENTIONS=T[T.index("pub fn mentions("):T.index("fn field(",T.index("pub fn mentions("))]
NORM=T[T.index("fn norm("):T.index("fn memory_id(",T.index("fn norm("))]
CLEAN=T[T.index("fn clean("):T.index("fn terminal(")]
RUST=r'''
use serde::Deserialize;
use serde_json::{Value,json};
use std::io::{self,BufRead};
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
struct VerifiedTerm{source:String,target:String,note:String}
mod media {pub mod translation_context {
 use unicode_normalization::UnicodeNormalization;
 '''+CLEAN+NORM+MENTIONS+r'''
}}
mod tools {
 use super::*;
 '''+QUERY+ACTION+r'''
}
fn main(){
 for line in io::stdin().lock().lines(){
  let row:Value=serde_json::from_str(&line.unwrap()).unwrap();
  let result=match tools::specialist_decision(row["value"].clone(),row["term"].as_str().unwrap(),row["can_search"].as_bool().unwrap()){
   Ok(tools::SpecialistDecision::Search(q))=>json!({"search":q}),
   Ok(tools::SpecialistDecision::Finish(None))=>json!({"finish":null}),
   Ok(tools::SpecialistDecision::Finish(Some(t)))=>json!({"finish":{"source":t.source,"target":t.target,"note":t.note}}),
   Err(AppError::Invalid(e))=>json!({"error":e})
  };
  println!("{}",result);
 }
}
'''
def case(value,term="Rust compiler",can_search=True):
    return dict(value=value,term=term,can_search=can_search)
def search(query,**kw):
    return dict(action="search_knowledge",query=query,**kw)
def finish(target,**kw):
    return dict(action="finish",target=target,**kw)
def cases():
    yield case(search("  Rust compiler context  "))
    yield case(search("Rust  compiler"))
    yield case(search("unrelated"))
    yield case(search("Rust compiler context",other=1))
    yield case(search("Rust compiler context"),can_search=False)
    yield case(search(""),term="",can_search=False)
    yield case(search(""),term="")
    yield case(search("Rust compiler context"),term="")
    yield case(dict(action="search_web",query="Rust compiler"))
    yield case({"target":"  编译器  "},can_search=False)
    yield case(finish("\u00a0🧪\u3000",note=" raw "+"文"*185),term=" source ")
    yield case(finish(" \t\n "),term="raw\x00source")
    yield case(finish("a\x00b"))
    yield case(finish("x"*160))
    yield case(finish("x"*161))
    yield case(finish("a\u0085b"))
    yield case(finish("a\u2028b"))
    yield case(finish("x",note=None))
    yield case({"target":"x","other":1})
    yield case({"target":"x","action":None})
    yield case({"target":"x","query":"extra"})
    yield case({"action":"finish","target":"x","query":"extra"})
    yield case({"action":"search_knowledge","query":"x","target":None})
    yield case(None)
    yield case(17)
    yield case("str")
    yield case(search("Ｒｕｓｔ compiler context"),term="Rust")
    yield case(search("STRASSE detail"),term="Straße")
    yield case(search("RustCompiler"),term="Rust")
    yield case(search("xRust compiler"),term="Rust")
    yield case(search("rust\u00a0compiler"),term="Rust compiler")
    yield case(search("Rust\ncompiler context"))
    yield case(search("Ｒｕｓｔ"+" "*245+" context"),term="Rust")
    yield case(search("\u0085Rust context\u0085"),term="Rust")
    yield case(search("Rust context"),term="\u0085Rust\u0085")
    yield case(search("Ος detail"),term="ΟΣ")
    yield case(search("Ος"),term="ΟΣ")
    yield case(search("x"*250),term="x")
    yield case(search("x"*251),term="x")
    rng=random.Random(20261225)
    terms=["Rust","RUST","ＡＢＣ","Straße","ΣΣ","ος","éé","éé","İ","中","🧪","space term","", " x ","a\x00b","foo_bar"]
    opts=["",None,17," target ","🧪"*160,"\x00","\u2028","a\t","a\u0085b"]
    for _ in range(200):
        term=rng.choice(terms);kind=rng.randrange(4)
        if kind==0:
            value=search(rng.choice([term,term+" context","pre "+term+" end",rng.choice(terms),None]))
        elif kind==1:
            value=finish(rng.choice(opts),note=rng.choice(opts))
        elif kind==2:
            value={"target":rng.choice(opts)}
            if rng.randrange(2):value["note"]=rng.choice(opts)
        else:value=rng.choice([{"action":"unknown"},{"other":1},{"action":[]},{}])
        yield case(value,term,rng.choice([True,False]))
def run(binary,fixtures):
    raw="".join(json.dumps(x,ensure_ascii=False)+"\n" for x in fixtures).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw).splitlines()]
def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-specialist-action-oracle-") as tmp:
        src=Path(tmp)/"main.rs";binary=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
            *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in ("SERDE_JSON","SERDE","UNICODE_NORMALIZATION")],
            "-o",str(binary)],check=True)
        expected,actual=run(binary,fixtures),run(C,fixtures)
        assert len(expected)==len(actual)==len(fixtures)
        for i,(a,b) in enumerate(zip(expected,actual)):
            assert a==b,(i,a,b)
        assert actual[0]=={"search":"Rust compiler context"}
        assert actual[5]=={"error":"specialist lookup limit reached"}
        assert actual[11]=={"finish":None}
        assert actual[10]["finish"]["source"]==" source " and len(actual[10]["finish"]["note"])==180
    held=[case(["x"]),case(finish("x",note="x"*(1024*1024+1))),
          case({str(i):i for i in range(257)}),case(finish("x"),term="x"*(1024*1024+1))]
    assert run(C,held)==[{"held":True}]*len(held)
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C specialist action vectors +4 conservative holds; no search/model/DB/dispatch")
if __name__=="__main__":
    main()
