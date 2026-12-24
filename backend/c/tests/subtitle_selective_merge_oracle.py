#!/usr/bin/env python3
"""Synthetic original Rust selective snapshot/merge vs dormant C core.
Only caller-supplied fake cues and translations; no real asset/worker/model/DB.
"""
import argparse
import copy
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_selective_merge_fixture"

def extracted():
    sub=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=sub[sub.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):sub.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    validate=sub[sub.index("pub fn validate("):sub.index("pub fn readability(")]
    src=(ROOT/"rust/src/subtitle_retranslate_v1.rs").read_text()
    constants=src[src.index("const MAX_SNAPSHOT:"):src.index("const MAX_RETRANSLATE:")]
    snapshot=src[src.index("#[derive(Debug)]\npub(crate) struct Snapshot"):src.index("fn selected(")]
    parser=src[src.index("fn parse_snapshot("):src.index("pub(crate) fn source_job(")]
    merge=src[src.index("pub(crate) fn merge("):src.index("async fn request(")]
    assert "pub confidence: Option<f64>" in cue and "cue.text.len() > 20_000" in validate
    assert "metadata.get(\"translation\")" in parser and "indices.len() != replacements.len()" in merge
    return """use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
#[allow(dead_code)]
enum AppError {Invalid(String),Conflict(String)}
type AppResult<T>=Result<T,AppError>;
"""+cue+validate+constants+snapshot+parser+merge+"""
fn run(input:&Value)->Value {
    let idx:Vec<usize>=serde_json::from_value(input["indices"].clone()).unwrap();
    let repl:Vec<String>=serde_json::from_value(input["replacements"].clone()).unwrap();
    match parse_snapshot(input["snapshot"].as_str().unwrap().as_bytes()).and_then(|s|merge(&s,&idx,&repl)){
        Ok(edited)=>json!({"status":200,"body":edited}),
        Err(AppError::Invalid(detail))=>json!({"status":400,"detail":detail}),
        Err(AppError::Conflict(detail))=>json!({"status":409,"detail":detail}),
    }
}
fn main(){
    use std::io::Read;
    let mut input=String::new();std::io::stdin().read_to_string(&mut input).unwrap();
    let cases:Value=serde_json::from_str(&input).unwrap();
    println!("{}",json!(cases.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));
}
"""

def shape(v):
    if isinstance(v,dict):return {k:shape(x) for k,x in v.items()}
    if isinstance(v,list):return [shape(x) for x in v]
    if type(v) is float:return (float,struct.pack("!d",v))
    return type(v)

def cue(a,b,text,**extra):
    return dict(start_ms=a,end_ms=b,text=text,**extra)

def aligned(cues,**extra):
    return dict(translation=True,source=copy.deepcopy(cues),translated=copy.deepcopy(cues),**extra)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-selective-merge-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-selective-merge-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-selective-merge-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,indices=(1,),replacements=("new",),held=False):
            raw=json.dumps(value,ensure_ascii=False,separators=(",",":")) if raw is None else raw
            cases.append(dict(name=name,snapshot=raw,indices=list(indices),replacements=list(replacements),held=held))
        maxu=18446744073709551615
        base=aligned([cue(1000,2000," first ",secondary_text="副\0",confidence=1.25,ignored="drop"),
                      cue(100,1200,"second",confidence=None),
                      cue(maxu-1,maxu,"third",secondary_text=None,confidence=maxu)],
                     unknown_metadata={"opaque":[0,True,False,None]})
        ws=" \t\n\r\v\f\u0085\u00a0\u1680"+"".join(chr(cp) for cp in range(0x2000,0x200b))+"\u2028\u2029\u202f\u205f\u3000"
        case("selective typed preservation",base,indices=(2,),replacements=(ws+"中文\0😀  x\u200b\ufeff"+ws,))
        case("sequential repeated unsorted helper",base,indices=(3,1,3),replacements=("a"," b ","final"))
        case("max u64 timings and confidence",base,indices=(3,),replacements=("keep",))
        case("zero confidence float",aligned([cue(0,1,"x",confidence=-0.0)]))
        case("integer negative confidence",aligned([cue(0,1,"x",confidence=-9223372036854775808)]))
        case("missing and null optional fields",aligned([cue(0,1,"x"),cue(1,2,"y",secondary_text=None,confidence=None)]))
        case("empty secondary string",aligned([cue(0,1,"x",secondary_text="")]))
        case("blank source not allowed",aligned([cue(0,1,ws)]))
        case("nonwhite formats are content",aligned([cue(0,1,"\ufeff\u200b")]),replacements=("\ufeff",))
        case("duplicate last Value and unknown fields",raw='{"translation":false,"translation":true,"source":[{"start_ms":9,"start_ms":0,"end_ms":1,"text":"s","confidence":null}],"translated":[{"start_ms":0,"end_ms":1,"text":"old","text":"last","secondary_text":"s","confidence":0.5,"unknown":true}]}')
        case("raw scalar 6000",base,replacements=("x"*6000,))
        case("raw scalar 6001 incl whitespace",base,replacements=("x"*5999+"  ",))
        case("5000 emoji exactly 20k bytes",base,replacements=("😀"*5000,))
        case("5001 emoji final validation",base,replacements=("😀"*5001,))
        case("oversized earlier replacement overwritten before validate",base,indices=(1,1),replacements=("😀"*6000,"ok"))
        case("empty replacement",base,replacements=("",))
        case("whitespace only replacement",base,replacements=(ws,))
        case("zero index",base,indices=(0,))
        case("out of range index",base,indices=(4,))
        case("u64 index out of range",base,indices=(maxu,))
        case("missing replacement",base,indices=(1,2),replacements=("x",))
        case("empty selection",base,indices=(),replacements=())
        case("untranslated",{**base,"translation":False})
        case("missing source",{"translation":True,"translated":[]})
        case("missing translated",{"translation":True,"source":[]})
        case("both empty",aligned([]))
        case("source shape conflict before timeline",{"translation":True,"source":[cue(4,3,"x")],"translated":[]})
        case("translated typed error before source timing",{"translation":True,"source":[cue(4,3,"x")],"translated":[{"text":"x"}]})
        case("invalid timing",aligned([cue(2,1,"x")]))
        case("source long text",aligned([cue(0,1,"x"*20001)]))
        case("translated long text",{"translation":True,"source":[cue(0,1,"x")],"translated":[cue(0,1,"x"*20001)]})
        case("misaligned timing",{"translation":True,"source":[cue(0,2,"x")],"translated":[cue(0,3,"y")]})
        case("typed negative timing",aligned([cue(-1,2,"x")]))
        case("typed float timing",aligned([cue(0.0,2,"x")]))
        case("typed negative zero timing",raw='{"translation":true,"source":[{"start_ms":-0,"end_ms":1,"text":"x"}],"translated":[{"start_ms":0,"end_ms":1,"text":"y"}]}')
        case("typed secondary wrong",aligned([cue(0,1,"x",secondary_text=42)]))
        case("typed confidence wrong",aligned([cue(0,1,"x",confidence="0.5")]))
        case("nonobject cue",aligned([False]))
        case("invalid snapshot JSON",raw='{"translation":true,}')
        case("8MiB raw limit",raw=" "*((8*1024*1024)+1))
        case("5001 cues shape",aligned([cue(0,1,"x")]*5001))
        case("5000 cues boundary",aligned([cue(i,i+1,"x") for i in range(5000)]),indices=(5000,))
        case("positional cue hold",aligned([[0,1,"x",None,0.5]]),held=True)
        case("confidence exponent hold",raw='{"translation":true,"source":[{"start_ms":0,"end_ms":1,"text":"x"}],"translated":[{"start_ms":0,"end_ms":1,"text":"y","confidence":1e-3}]}',held=True)
        case("confidence long decimal hold",aligned([cue(0,1,"x",confidence=0.12345678901234567)]),held=True)
        case("ignored unqualified whole Value",raw='{"translation":true,"source":[{"start_ms":0,"end_ms":1,"text":"x"}],"translated":[{"start_ms":0,"end_ms":1,"text":"y"}],"unknown":1e2}',held=True)
        case("overwritten unqualified whole Value",raw='{"translation":true,"source":[{"start_ms":0,"end_ms":1,"text":"x"}],"translated":[{"start_ms":0,"end_ms":1,"text":"y"}],"unknown":1e309,"unknown":1}',held=True)
        case("timing outside u64 hold",aligned([cue(maxu+1,maxu+2,"x")]),held=True)
        case("depth hold",raw='{"translation":true,"source":[],"translated":[],"unknown":'+"["*128+"0"+"]"*128+"}",held=True)
        # Conservative bounded output estimated before allocating: the
        # optional secondary text is valid, large and never edited.
        case("output estimate hold",aligned([cue(0,1,"x",secondary_text="x"*(3*1024*1024))]),held=True)
        oracle=json.loads(subprocess.check_output([str(rust)],input=json.dumps(cases,ensure_ascii=False).encode(),timeout=60))
        assert len(cases)==len(oracle)
        passed=held=0;outputs={}
        for q,expected in zip(cases,oracle):
            proc=subprocess.run([str(DRIVER)],input=json.dumps(q,ensure_ascii=False).encode(),
                                capture_output=True,check=True,timeout=20)
            actual=json.loads(proc.stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual["status"])
                held+=1;continue
            assert actual==expected and shape(actual)==shape(expected),(q["name"],actual["status"],expected["status"])
            if actual["status"]==200:
                assert all(set(r) in ({"start_ms","end_ms","text","secondary_text"},
                                      {"start_ms","end_ms","text","secondary_text","confidence"}) for r in actual["body"])
                outputs[q["name"]]=actual["body"]
            passed+=1
        a=outputs["selective typed preservation"]
        assert a[0]["text"]==" first " and a[0]["secondary_text"]=="副\0" and a[1]["text"]=="中文\0😀  x\u200b\ufeff"
        assert a[1]["secondary_text"] is None and "confidence" not in a[1]
        assert a[2]["end_ms"]==maxu and a[2]["confidence"]==float(maxu)
        assert outputs["sequential repeated unsorted helper"][2]["text"]=="final"
        assert outputs["oversized earlier replacement overwritten before validate"][0]["text"]=="ok"
        assert len(outputs["5000 cues boundary"])==5000
        print("PASS",passed,"exact Rust/C selective snapshot and pure merge cases;",held,"explicit unqualified holds",flush=True)

if __name__=="__main__":
    main()
