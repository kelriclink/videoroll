#!/usr/bin/env python3
"""Original Rust ASR timing parser/refine vs pure C for synthetic timing only."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_asr_timing_fixture"
MAX=(1<<64)-1

def extracted():
    src=(ROOT/"rust/src/media/asr_timing.rs").read_text()
    core=src[src.index("const MIN_MS"):src.index("#[cfg(test)]")]
    cues=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=cues[cues.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):cues.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    assert "clone_from_slice(&original)" in core and "end_ms / 2 + cues[i].start_ms / 2" in core
    return """use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
"""+cue+core.replace("pub(super) fn ","fn ")+"""
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){
        Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic timing JSON invalid"})
    };
    let body=match v["op"].as_str().unwrap(){
        "parse"=>json!(parse_spans(&v["value"],v["offset"].as_u64().unwrap(),v["duration"].as_u64().unwrap())),
        "refine"=>{
            let mut cues:Vec<SubtitleCue>=serde_json::from_value(v["cues"].clone()).unwrap();
            let spans:Vec<(u64,u64)>=serde_json::from_value(v["spans"].clone()).unwrap();
            refine(&mut cues,&spans,v["end_limit"].as_u64().unwrap());json!(cues)
        }
        _=>unreachable!()
    };
    json!({"status":200,"body":body})
}
fn main(){
    use std::io::Read;let mut input=String::new();std::io::stdin().read_to_string(&mut input).unwrap();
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
def cue(a,b,text="synthetic",**extra):return dict(start_ms=a,end_ms=b,text=text,**extra)
def span(a,b):return dict(start_ms=a,end_ms=b)
def parse(rows,offset=0,duration=1000,available=True):return dict(op="parse",value=dict(available=available,spans=rows),offset=offset,duration=duration)
def refine(cues,spans,end_limit=MAX):return dict(op="refine",cues=cues,spans=spans,end_limit=end_limit)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-asr-timing-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-asr-timing-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-asr-timing-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,held=False,known=False,body=None,times=None):
            if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
            cases.append(dict(name=name,raw=raw,held=held,known=known,body=body,times=times))
        case("none unavailable",parse([],available=False),known=True)
        case("none nonbool",parse([],available="true"),known=True)
        case("some empty",parse([]),known=True,body=[])
        case("nonarray",parse({"start_ms":1}),known=True)
        case("sort offset clipping and inverted",parse([span(1001,1050),span(100,900),span(300,1020),span(100,800)],10000),known=True,body=[[10100,10800],[10100,10900],[10300,11000],[11001,11000]])
        case("duration zero inverted",parse([span(1,5)],20,0),known=True,body=[[21,20]])
        case("sort duplicates survive",parse([span(8,9),span(0,1),span(8,9)]),known=True,body=[[0,1],[8,9],[8,9]])
        case("50 allowed",parse([span(1000,1050)]),known=True,body=[[1000,1000]])
        case("51 rejected",parse([span(1000,1051)]),known=True)
        case("start equal end",parse([span(100,100)]),known=True)
        case("start after end",parse([span(200,100)]),known=True)
        case("negative",parse([span(-1,100)]),known=True)
        case("float u64 rejected",parse([span(0.0,100)]),known=True)
        case("bool u64 rejected",parse([span(False,100)]),known=True)
        case("negative zero u64 rejected",raw='{"op":"parse","value":{"available":true,"spans":[{"start_ms":-0,"end_ms":100}]},"offset":0,"duration":1000}',known=True)
        case("missing row field",parse([{"end_ms":100}]),known=True)
        case("one bad after valid",parse([span(0,100),span(200,100)]),known=True)
        case("nonobject row",parse([1]),known=True)
        case("2000 allowed",parse([span(0,1)]*2000),known=True,body=[[0,1]]*2000)
        case("2001 none",parse([span(0,1)]*2001),known=True)
        case("duration saturation u64",parse([span(MAX-2,MAX)],0,MAX-1),known=True,body=[[MAX-2,MAX-1]])
        case("offset overflow start",parse([span(MAX-2,MAX)],3,MAX),known=True)
        case("offset overflow end",parse([span(0,10)],MAX-5,100),known=True)
        case("offset exact max",parse([span(0,10)],MAX-10,100),known=True,body=[[MAX-10,MAX]])
        case("duplicate last fields",raw='{"op":"parse","value":{"available":false,"available":true,"spans":[{"start_ms":99,"start_ms":1,"end_ms":2}]},"offset":0,"duration":1000}',known=True,body=[[1,2]])
        case("full payload immutable",refine([cue(1000,2000,"  合成😀\0",secondary_text=" 原文 ",confidence=0.25,unknown=1),cue(2100,3000,"second",secondary_text=None,confidence=None)],[[700,2300],[2300,3200]],4000),times=[[700,1975],[1975,3200]])
        case("no spans no validation",refine([cue(5,4,"bad")],[]),times=[[5,4]])
        case("empty cues",refine([],[[0,100]]),known=True,body=[])
        case("no overlap at touching boundary",refine([cue(1000,2000)],[[0,1000],[2000,3000]]),times=[[1000,2000]])
        case("shift clamps",refine([cue(1000,2000)],[[0,3000]]),times=[[550,2450]])
        case("duration under 120 leaves unchanged",refine([cue(1000,1500)],[[1400,1450]]),times=[[1000,1500]])
        case("duration exactly 120",refine([cue(1000,1500)],[[1200,1320]]),times=[[1200,1320]])
        case("end cap valid shift",refine([cue(1000,2000)],[[800,2300]],1900),times=[[800,1900]])
        case("end cap over shift rolls back",refine([cue(1000,2000),cue(3000,4000)],[[800,2300],[2900,4200]],1400),times=[[1000,2000],[3000,4000]])
        case("nonmonotone scan",refine([cue(1000,2000)],[[1900,2150],[800,1300],[900,2100]]),times=[[800,2150]])
        case("nonmonotone end only",refine([cue(1000,2000)],[[800,2500],[1200,1700]]),times=[[800,2450]])
        case("existing overlaps not clipped by collision repair",refine([cue(1000,2000),cue(1800,2800)],[[800,3000]]),times=[[800,2450],[1350,3000]])
        case("midpoint two odd floors separately",refine([cue(1000,2000),cue(2100,3200)],[[1651,2301]]),times=[[1450,1975],[1975,2750]])
        case("impossible collision rolls back all",refine([cue(1000,1150),cue(1150,1300)],[[1100,1220]]),times=[[1000,1150],[1150,1300]])
        case("sat low near zero",refine([cue(5,200)],[[0,250]]),times=[[0,250]])
        case("sat high near max",refine([cue(MAX-900,MAX-200)],[[MAX-999,MAX]]),times=[[MAX-999,MAX]])
        case("invalid cue causes whole rollback",refine([cue(1000,2000),cue(3000,3000)],[[800,2300]]),times=[[1000,2000],[3000,3000]])
        case("inverted spans direct",refine([cue(1000,2000)],[[1500,1400]]))
        case("typed optional confidence and duplicate last",raw='{"op":"refine","spans":[],"end_limit":10000,"cues":[{"start_ms":0,"end_ms":10,"text":"old","text":"\\u0000new","confidence":0.25,"secondary_text":""},{"start_ms":20,"end_ms":30,"text":" a ","confidence":-0}]}')
        case("numeric confidence projection",refine([cue(0,1,confidence=MAX),cue(1,2,confidence=-9223372036854775808),cue(2,3,confidence=1),cue(3,4)],[]))
        # Deterministic generated timings include pathological order,
        # overlaps, touching intervals, end limits and saturated edges.
        rng=random.Random(46)
        for i in range(128):
            def t():return rng.randrange(0,6000)
            rows=[cue(t(),t(),str(j),confidence=0.25 if j%2 else None) for j in range(rng.randrange(0,12))]
            for row in rows:
                if rng.randrange(4):row["start_ms"],row["end_ms"]=sorted((row["start_ms"],row["end_ms"]))
            if rng.randrange(2):rows.sort(key=lambda row:row["start_ms"])
            spans=[sorted([t(),t()]) for _ in range(rng.randrange(0,12))]
            if rng.randrange(2):spans.sort()
            case("generated refine "+str(i),refine(rows,spans,t() if rng.randrange(3)==0 else MAX))
        for i in range(64):
            rows=[span(rng.randrange(0,1100),rng.randrange(0,1100)) for _ in range(rng.randrange(0,10))]
            case("generated parse "+str(i),parse(rows,rng.randrange(0,1000),rng.randrange(0,1000)))
        case("malformed",raw='{"op":')
        case("unsupported exponent",raw='{"op":"parse","value":{"available":true,"spans":[],"ignored":1e2},"offset":0,"duration":1000}',held=True)
        case("unsupported numeric overflow",raw='{"op":"parse","value":{"available":true,"spans":[],"ignored":18446744073709551616},"offset":0,"duration":1000}',held=True)
        case("typed wrong shape hold",refine([[1,2,"x",None,None]],[]),held=True)
        case("typed wrong secondary hold",refine([cue(0,1,secondary_text=1)],[]),held=True)
        case("count bound",refine([cue(0,1)]*10001,[]),held=True)
        case("span bound",refine([cue(0,1)],[[0,1]]*2001),held=True)
        case("bytes bound",refine([cue(0,1,"x"*(8*1024*1024))],[]),held=True)
        case("output charge bound",refine([cue(0,1,"x"*(6*1024*1024))],[]),held=True)
        case("depth bound",raw='{"op":"parse","value":'+'['*128+'0'+']'*128+',"offset":0,"duration":1000}',held=True)
        case("node bound",parse([{"ignored":[0]*1000001}]),held=True)
        passed=held=0
        for q in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=q["raw"].encode(),capture_output=True,check=True,timeout=30).stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual["status"])
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([q["raw"]]).encode(),capture_output=True,check=True,timeout=30).stdout)[0]
            assert same(actual,expected),(q["name"],actual,expected)
            if q["known"]:assert actual["body"]==q["body"],(q["name"],actual,q["body"])
            if q["times"] is not None:
                assert [[r["start_ms"],r["end_ms"]] for r in actual["body"]]==q["times"],(q["name"],actual,q["times"])
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic ASR timing cases;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":main()
