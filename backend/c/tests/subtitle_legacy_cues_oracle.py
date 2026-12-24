#!/usr/bin/env python3
"""Synthetic original legacy resume conversion body vs dormant C core.
No actual files, key/digest lookup, worker, model, DB or transport.
"""
import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_legacy_cues_fixture"

def extracted():
    sub=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=sub[sub.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):sub.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    validate=sub[sub.index("pub fn validate("):sub.index("pub fn readability(")]
    src=(ROOT/"rust/src/subtitle_resume_v1.rs").read_text()
    conflict=src[src.index("fn conflict("):src.index("pub(crate) async fn asset_digest(")]
    start=src.index("    let rows: Vec<Value> =",src.index("async fn snapshot("))
    end=src.index("    Ok((\n        Artifact",start)
    conversion=src[start:end]
    assert "v * 1000.).round() as u64" in conversion and "validate(&cues)?" in conversion
    assert 'row["secondary_text"]' in conversion and "w[0].start_ms > w[1].start_ms" in conversion
    return """use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
enum AppError {Invalid(String),Conflict(String)}
type AppResult<T>=Result<T,AppError>;
"""+cue+validate+conflict+"""
fn convert(bytes:&[u8])->AppResult<Vec<SubtitleCue>>{
"""+conversion+"""
    Ok(cues)
}
fn run(raw:&str)->Value{
    match convert(raw.as_bytes()){
        Ok(cues)=>json!({"status":200,"body":cues}),
        Err(AppError::Invalid(detail))=>json!({"status":400,"detail":detail}),
        Err(AppError::Conflict(detail))=>json!({"status":409,"detail":detail}),
    }
}
fn main(){
    use std::io::Read;
    let mut input=String::new();std::io::stdin().read_to_string(&mut input).unwrap();
    let rows:Vec<String>=serde_json::from_str(&input).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
"""

def same(x,y):
    if type(x) is not type(y):return False
    if isinstance(x,dict):return x.keys()==y.keys() and all(same(x[k],y[k]) for k in x)
    if isinstance(x,list):return len(x)==len(y) and all(same(a,b) for a,b in zip(x,y))
    if type(x) is float:return struct.pack("!d",x)==struct.pack("!d",y)
    return x==y

def cue(start,end,text,**extra):
    return dict(start=start,end=end,text=text,**extra)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-legacy-cues-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-legacy-cues-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-legacy-cues-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,held=False):
            raw=json.dumps(value,ensure_ascii=False,separators=(",",":")) if raw is None else raw
            cases.append(dict(name=name,raw=raw,held=held))
        ws=" \t\n\r\v\f\u0085\u00a0\u1680"+"".join(chr(cp) for cp in range(0x2000,0x200b))+"\u2028\u2029\u202f\u205f\u3000"
        case("raw text, equal starts, overlaps",[
            cue(0,1.25,ws+"合成😀\0 x"+ws,secondary_text="  原文\0  ",confidence=0.25,ignored="drop"),
            cue(0,2,"second",secondary_text=ws,confidence=1),
            cue(1.1,3,"third ",confidence=-0.0)])
        case("round half and adjacent decimals",[
            cue(0.00049999999999,0.0005,"one"),
            cue(0.0005,0.0015,"two"),
            cue(0.0015,0.0025,"three"),
            cue(0.0025,0.00449999999999,"four"),
            cue(0.00349999999999,0.00350000000001,"five"),
            cue(0.1235,0.1255,"six")])
        case("48h inclusive and negative zero",[cue(-0.0,0.01,"zero"),cue(172799.999,172800,"end")])
        case("optional confidence/drop and secondary typing",[
             cue(0,1,"a",secondary_text=1,confidence="0.5"),cue(1,2,"b",secondary_text=False,confidence=-1),
             cue(2,3,"c",confidence=1.0001),cue(3,4,"d",secondary_text="",confidence=None),
             cue(4,5,"e",confidence=True),cue(5,6,"f",confidence=18446744073709551615),
             cue(6,7,"g",secondary_text=None,confidence=0)])
        case("negative zero confidence",raw='[{"start":0,"end":1,"text":"x","confidence":-0}]')
        case("nonspace format chars remain",[cue(0,1,"\ufeff\u200b\u180e",secondary_text="\ufeff")])
        case("last duplicate",raw='[{"start":8,"start":0,"end":1,"text":"old","text":" new ","secondary_text":false,"secondary_text":" raw ","confidence":0,"confidence":0.5}]')
        case("primary 20k bytes exactly",[cue(0,1,"😀"*5000)])
        case("secondary 20k bytes exactly",[cue(0,1,"x",secondary_text="😀"*5000)])
        case("blank long secondary dropped",[cue(0,1,"x",secondary_text=" "*20001)])
        case("primary too long",[cue(0,1,"😀"*5001)])
        case("secondary too long",[cue(0,1,"x",secondary_text="😀"*5001)])
        case("secondary too long before stamp",[cue("bad",None,"x",secondary_text="😀"*5001)])
        case("empty primary before stamp",[cue("bad",None,ws)])
        case("later blank before earlier invalid timeline",[cue(2,1,"bad time"),cue(0,1,ws)])
        case("later secondary before earlier final timing",[cue(1,0,"bad time"),cue(0,1,"x",secondary_text="x"*20001)])
        case("later invalid stamp before earlier final length",[cue(0,1,"x"*20001),cue("bad",2,"x")])
        case("later invalid stamp before earlier order",[cue(5,6,"x"),cue(1,2,"y"),cue(0,"bad","z")])
        case("later invalid timing before earlier order",[cue(5,6,"x"),cue(1,2,"y"),cue(4,3,"z")])
        case("order conflict",[cue(5,6,"x"),cue(1,2,"y")])
        case("same rounded endpoint invalid",[cue(0.10001,0.10002,"x")])
        case("start negative",[cue(-0.01,1,"x")])
        case("end above range",[cue(0,172800.000001,"x")])
        case("start type string",[cue("0",1,"x")])
        case("end type bool",[cue(0,True,"x")])
        case("missing start",[{"end":1,"text":"x"}])
        case("nonobject row",[None])
        case("root invalid",{"start":0,"end":1,"text":"x"})
        case("empty rows",[])
        case("empty raw",raw="")
        case("invalid JSON",raw='[{"start":0,}]')
        # 100k rows is allowed, equal starts deliberately preserve order.
        unit='{"start":0,"end":0.001,"text":"x"}'
        case("100000 rows boundary",raw="["+",".join([unit]*100000)+"]")
        case("100001 rows conflict",raw="["+",".join([unit]*100001)+"]")
        case("input cap hold",raw=" "*((8*1024*1024)+1),held=True)
        case("exponent timing hold",raw='[{"start":1e0,"end":2,"text":"x"}]',held=True)
        case("long decimal timing hold",[cue(0.00049999999999999994,1,"x")],held=True)
        case("unqualified confidence hold",raw='[{"start":0,"end":1,"text":"x","confidence":1e-3}]',held=True)
        case("ignored unqualified whole Value",raw='[{"start":0,"end":1,"text":"x","unknown":1e2}]',held=True)
        case("overwritten invalid whole Value",raw='[{"start":0,"end":1,"text":"x","unknown":1e309,"unknown":0}]',held=True)
        case("depth hold",raw='[{"start":0,"end":1,"text":"x","unknown":'+"["*128+"0"+"]"*128+"}]",held=True)
        case("node hold",[cue(0,1,"x",unknown=[0]*1000000)],held=True)
        # Valid raw cue strings, large conservative escaped-size budget.
        case("output estimate hold",[cue(0,1,"x",secondary_text="s"*20000)]*300,held=True)
        # Compare one at a time rather than retaining many large Rust
        # outputs during the 100k and byte-limit boundary fixtures.
        passed=held=0;small={}
        for q in cases:
            expected=json.loads(subprocess.check_output([str(rust)],input=json.dumps([q["raw"]],ensure_ascii=False).encode(),timeout=60))[0]
            actual=json.loads(subprocess.run([str(DRIVER)],input=q["raw"].encode(),capture_output=True,check=True,timeout=30).stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual["status"])
                held+=1;continue
            assert same(actual,expected),(q["name"],actual["status"],expected["status"])
            if actual["status"]==200:
                assert all(set(row) in ({"start_ms","end_ms","text","secondary_text"},
                                        {"start_ms","end_ms","text","secondary_text","confidence"}) for row in actual["body"])
                if q["name"]=="100000 rows boundary":assert len(actual["body"])==100000
                else:small[q["name"]]=actual["body"]
            passed+=1
        a=small["raw text, equal starts, overlaps"]
        assert a[0]["text"]==ws+"合成😀\0 x"+ws and a[0]["secondary_text"]=="  原文\0  "
        assert a[1]["secondary_text"] is None and type(a[1]["confidence"]) is float
        assert small["48h inclusive and negative zero"][-1]["end_ms"]==172800000
        assert [r["start_ms"] for r in small["round half and adjacent decimals"]]==[0,1,2,3,3,124]
        print("PASS",passed,"exact original Rust/C legacy snapshot conversion cases;",held,"explicit unqualified holds",flush=True)

if __name__=="__main__":
    main()
