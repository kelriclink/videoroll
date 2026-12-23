#!/usr/bin/env python3
"""Exact source Rust oracle for manual context memory delta and cue indices."""
import json
import os
import pathlib
import random
import subprocess
import tempfile

ROOT=pathlib.Path(__file__).resolve().parents[3]
C=pathlib.Path(os.environ.get("VIDEOROLL_C_CONTEXT_DELTA_TEST",
                             ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_context_delta_test"))
def source():
    t=(ROOT/"rust/src/subtitle_management_v1.rs").read_text()
    a=t.index("fn collapsed(");b=t.index("async fn task_quality",a)
    memory=t[a:b]
    t=(ROOT/"rust/src/subtitle_context_write_v1.rs").read_text()
    a=t.index("fn term_map(");b=t.index("async fn affected_indices",a)
    terms=t[a:b]
    a=t.index("    Ok(rows\n",b);b=t.index("\n}\npub(crate) async fn save_context",a)
    expr=t[a:b]
    assert expr.startswith("    Ok(") and expr.endswith(")")
    affected=expr.replace("    Ok(","    ",1)[:-1]
    return """
use serde_json::{Value,json};
use std::{collections::BTreeMap,io::Read};
""" + memory + terms + """
fn affected(rows:Vec<Value>,terms:&[String])->Vec<usize>{
""" + affected + """
}
fn main(){
    let mut data=String::new();
    std::io::stdin().read_to_string(&mut data).unwrap();
    let value:Value=serde_json::from_str(&data).unwrap();
    let before=context_memory(&value["before"]);let after=context_memory(&value["after"]);
    let changed=changed_source_terms(&before,&after);
    let rows=value["rows"].as_array().cloned().unwrap_or_default();
    let indices=affected(rows,&changed);
    println!("{}",json!({"before":before,"after":after,"changed_terms":changed,"affected_indices":indices}));
}
"""
def main():
    cases=[]
    def case(before,after,rows=None):
        cases.append(dict(before=before,after=after,rows=rows))
    case({"characters":[{"name":"Alice","target_name":"爱丽丝"}]},
         {"characters":[{"name":"Alice","target_name":"艾丽斯"}],
          "terminology":[{"source":"PCB","target":"印刷电路板"}]},
         [{"text":"Alice here"},{"text":"PCBA"},None,{"secondary_text":"PCB"},
          {"text":" PCB! "},{"text":"xAlice"},{"text":"Alice_"}])
    case({},{"terminology":[{"source":"aaa","target":"x"},{"source":"PCB","target":"板"},
                             {"source":"电路板","target":"板"},{"source":"ＡＢＣ","target":"全角"},
                             {"source":"a\u0000b","target":"nul"},{"source":"İ","target":"i"},
                             {"source":"ΟΣ","target":"sigma"},{"source":"foo bar","target":"space"}]},
         [{"text":s} for s in ["aaaaa","aaaa aa","PCBA","pre-PCB","PCB_","电路板需要检修",
          "ABC","ＡＢＣ","a\u0000b","i\u0307","ΟΣ","ος","οσ","afoo bar","foo bar!", "foo  bar"]])
    case({"characters":[{"name":"Alice","aliases":["ALT"],"target_name":"A"},
                         {"name":"ALICE","aliases":["alt"],"target_name":"B"}]},
         {"characters":[{"name":"Alice","aliases":["ALT"],"target_name":"A"},
                         {"name":"ALICE","aliases":["alt"],"target_name":"B"}]},[{"text":"Alice ALT"}])
    case({"characters":[{"name":"A","aliases":["X"],"role":"old","notes":"note","target_name":"1"}],
          "ambiguities":[{"term":"X","resolution":"old"}],"terminology":[{"source":"X","target":"old"}]},
         {"characters":[{"name":"a","aliases":["x"],"role":"new","notes":"note","target_name":"2"}],
          "ambiguities":[{"term":"X","resolution":"new"}],"terminology":[{"source":"x","target":"new"}]},
         [{"text":"A X"},{"text":"x"},{"secondary_text":"a"},{"text":"a"}])
    case({"topic":"old","style_notes":"old"},{"topic":"new","style_notes":"new"},[{"text":"old new"}])
    case({"terminology":[{"source":"PCB","target":"板"}]},{},[[],{},{"text":"pcb"},{"text":"xpcb"},
                                                            {"secondary_text":"pcb"},{"text":"pcb."}])
    for value in [None,{},[],True,"test",{"characters":{}},{"ambiguities":[None,{}]}]:
        case(value,value,[{},5,{"secondary_text":"A"}])
    names=["A","a","PCB","PCBA","İ","i\u0307","电路板","ＡＢＣ","ABC","ΟΣ","ος","οσ",
           "X Y","x_y","foo+","🦀","a\u0000b","ß","SS","Straße","strasse","A\u0085B","  "]
    rng=random.Random(20261223)
    def memory():
        return dict(characters=[{"name":rng.choice(names),"target_name":rng.choice(names),
                    "role":rng.choice(["r",""," n "]),"notes":rng.choice([None,"n","x"]),
                    "aliases":[rng.choice(names) for _ in range(rng.randrange(0,6))]} for _ in range(rng.randrange(0,10))],
                    terminology=[{"source":rng.choice(names),"target":rng.choice(names),
                                  "meaning":rng.choice(["x",""," y "])} for _ in range(rng.randrange(0,12))],
                    ambiguities=[{"term":rng.choice(names),"resolution":rng.choice(names)} for _ in range(rng.randrange(0,8))])
    for _ in range(200):
        before=memory();after=memory()
        rows=[{"text":" ".join(rng.choices(names,k=rng.randrange(0,8))),
               "secondary_text":rng.choice(names)} for _ in range(rng.randrange(0,24))]
        case(before,after,rows)
    with tempfile.TemporaryDirectory(prefix="vr-context-delta-oracle-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir()
        (p/"src/main.rs").write_text(source())
        (p/"Cargo.toml").write_text('[package]\nname="context-delta-source-oracle"\nversion="0.0.0"\nedition="2021"\n'
                                    '[dependencies]\nserde_json="=1.0.154"\n')
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        oracle=p/"target/debug/context-delta-source-oracle"
        for i,item in enumerate(cases):
            data=json.dumps(item,ensure_ascii=False)
            expect=json.loads(subprocess.check_output([str(oracle)],input=data,text=True,timeout=5))
            got=json.loads(subprocess.check_output([str(C)],input=data,text=True,timeout=5))
            assert got==expect,(i,expect,got)
        # Pure helper deliberately fails closed for extreme aggregate matching
        # cost rather than blocking a future writer holding a job row lock.
        many={"characters":[{"name":"character"+str(i),"target_name":"x",
                "aliases":["alias"+str(i)+"-"+str(j) for j in range(8)]} for i in range(32)],
              "terminology":[{"source":"term"+str(i),"target":"x"} for i in range(64)]}
        raw=json.dumps({"before":{},"after":many,"rows":[{"text":"z"*(1024*1024)}]})
        guard=subprocess.check_output([str(C)],input=raw,text=True,timeout=5)
        assert guard=="context affected indices exceed work budget\n",guard[:100]
    print(f"PASS {len(cases)} extracted original Rust/C normalized context delta + cue indices, aggregate work guard")
if __name__=="__main__":main()
