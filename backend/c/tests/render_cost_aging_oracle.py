#!/usr/bin/env python3
"""Exact original Rust synthetic render cost and bounded aging arithmetic."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_render_event_cache_fixture"
MISSING=object()
def extracted():
    media=ROOT/"rust/src/media"
    ff=(media/"ffmpeg.rs").read_text()
    admission=(media/"hardware_admission.rs").read_text()
    estimate=ff[ff.index("pub(crate) fn estimated_render_seconds"):ff.index("pub async fn transcode(")]
    score=admission[admission.index("fn render_score"):admission.index("// The durable node admission cap")]
    assert '.clamp(1.,86400.)' in estimate and 'now_ms.saturating_add((seconds.clamp(0.,1200.)*1000.) as i64)' in score
    return r'''use serde_json::{Value,json};
struct RenderProfile{video_codec:String}
'''+estimate+score+r'''
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic event cache JSON invalid"})};
    let body=match v["op"].as_str().unwrap(){
        "estimated_cost"=>{
            let p=RenderProfile{video_codec:v["profile"]["video_codec"].as_str().unwrap().into()};
            json!(estimated_render_seconds(&v["probe"],&p))
        }
        "render_score"=>json!(render_score(v["now_ms"].as_i64().unwrap(),v["seconds"].as_f64().unwrap())),
        _=>unreachable!()
    };
    json!({"status":200,"body":body})
}
fn main(){
    use std::io::Read;let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
    let rows:Vec<String>=serde_json::from_str(&s).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
'''

def same(x,y):
    if type(x) is not type(y):return False
    if isinstance(x,dict):return x.keys()==y.keys() and all(same(x[k],y[k]) for k in x)
    if isinstance(x,list):return len(x)==len(y) and all(same(a,b) for a,b in zip(x,y))
    if type(x) is float:return struct.pack("!d",x)==struct.pack("!d",y)
    return x==y

def stream(**kw):
    return dict(codec_type="video",width=1920,height=1080,avg_frame_rate="30/1")|kw
def probe(duration="10",rows=None):
    return {"format":{"duration":duration},"streams":[stream()] if rows is None else rows}
def cost(p,codec="h264"):
    return {"op":"estimated_cost","probe":p,"profile":{"video_codec":codec}}
def score(now,seconds):
    return {"op":"render_score","now_ms":now,"seconds":seconds}

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--fixture-netns",action="store_true",required=True)
    p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    cases=[]
    def case(label,value=None,*,raw=None,known=MISSING,held=False):
        if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
        cases.append((label,raw,known,held))
    case("default h264",cost({}),known=576.0)
    case("default av1",cost({},"av1"),known=720.0)
    case("ordinary h264",cost(probe()),known=3.2)
    case("ordinary av1",cost(probe(),"av1"),known=4.0)
    for duration in (1,10.0,0.125,False,None,{},[],0,-1,"bad","NaN","Infinity","-Inf","+Inf","0","-1"," 10","10 ","\u300010","10\0","1e",""):
        case("duration fallback "+repr(duration),cost(probe(duration)),known=576.0)
    for duration in ("+10","10.",".25","0.5","0.000001","1000000000","999999999999999"):
        case("valid duration "+duration,cost(probe(duration)))
    for rows in ([],[None],[False],[{}],[stream(codec_type="Video")],[stream(codec_type="audio",width=7680)]):
        case("missing literal video "+repr(rows),cost(probe("10",rows)),known=3.2)
    case("first literal video only",cost(probe("100",[stream(codec_type="audio",width=7680),stream(width=1920,height=1080),stream(width=7680,height=4320)]),"av1"),known=40.0)
    for w,h in ((None,1080),(1920,None),("1920",1080),(False,True),(0,1080),(-1920,1080),
                (-1920,-1080),(0.5,1080),(1920.5,1080.125),(4294967296,4294967296),(18446744073709551615,18446744073709551615),
                (-9223372036854775808,-9223372036854775808),([],{}),(960,540),(959,539),(7680,4320),(7681,4321)):
        case("dimensions typed "+repr((w,h)),cost(probe("100",[stream(width=w,height=h)]),"av1"))
    for avg in ("30/1","15/1","14.9/1","120/1","120.1/1","30000/1001","-30/-1","-30/1","30/-1","+30/+1","0/1","0/0","1/0",
                "Inf/1","1/Inf","NaN/1","-Inf/-Inf","1/2/3","15/ 1"," 15/1","15/1 ","15/1\0","\u300015/1","1e/1",
                "bad",None,30,False,"1./.5"):
        case("signed ratio "+repr(avg),cost(probe("100",[stream(avg_frame_rate=avg,r_frame_rate="120/1")]),"av1"))
    case("r frame rate not fallback",cost(probe("100",[stream(avg_frame_rate="bad",r_frame_rate="120/1")]),"av1"),known=40.0)
    case("negative numerator and denominator valid",cost(probe("100",[stream(avg_frame_rate="-120/-1")]),"av1"),known=160.0)
    case("negative dimension clamp",cost(probe("100",[stream(width=-1920,height=1080)]),"av1"),known=10.0)
    case("both negative dimensions product positive",cost(probe("100",[stream(width=-1920,height=-1080)]),"av1"),known=40.0)
    case("minimum final seconds",cost(probe("0.1",[stream(width=0,height=0,avg_frame_rate="1/1")]),"h264"),known=1.0)
    case("maximum final seconds",cost(probe("1000000000",[stream(width=7680,height=4320,avg_frame_rate="120/1")]),"av1"),known=86400.0)
    case("pixel clamp max",cost(probe("100",[stream(width=18446744073709551615,height=18446744073709551615)]),"av1"),known=640.0)
    case("fps clamp min",cost(probe("100",[stream(avg_frame_rate="1/1")]),"av1"),known=20.0)
    case("fps clamp max",cost(probe("100",[stream(avg_frame_rate="1000/1")]),"av1"),known=160.0)
    for codec in ("av1","AV1","prefixAV1suffix","x\0av1","合成AV1","av10"," av1 ","ＡＶ１","h264","hevc","h265","av\0 1",""):
        case("codec substring "+repr(codec),cost(probe("100"),codec),known=40.0 if "av1" in codec.lower() else 32.0)
    case("original shorter cost first",score(1000,100.0),known=101000)
    case("original longer cost second",score(1000,1000.0),known=1001000)
    case("original long capped aging",score(1000,99999.0),known=1201000)
    case("original later short ticket",score(1201001,0.0),known=1201001)
    for now in (-9223372036854775808,-1000000,-1,0,1,1000,9223372036854775806,9223372036854775807):
        for sec in (-1000000,-1200,-1,-0.0,0,0.0001,0.0009,0.001,0.0019,0.5,1.001,100,1199.999,1200,1200.001,99999999):
            case("score boundary "+repr((now,sec)),score(now,sec))
    case("score exact microseconds truncates zero",raw='{"op":"render_score","now_ms":100,"seconds":0.0000004}',known=100)
    case("score saturation",score(9223372036854775806,1),known=9223372036854775807)
    case("score negative timestamp positive delta",score(-100,0.5),known=400)
    case("score lower clamp",score(100,-0.001),known=100)
    case("score cap",score(0,1200.1),known=1200000)
    rng=random.Random(54)
    for i in range(260):
        duration=rng.choice(["0.1","10","123.45","10000","bad","-1",10,0.5,None])
        w=rng.choice([None,"1920",0,320,960,1920,3840,7680,1920.5,-1920,4294967296])
        h=rng.choice([None,0,240,540,1080,2160,4320,-1080,1080.25])
        avg=rng.choice(["0.1/1","24/1","30000/1001","60/1","120/1","240/1","-30/-1","NaN/1","1/0"," 30/1",None])
        codec=rng.choice(["av1","AV1","notav1suffix","h264","hevc",""])
        case("generated estimate "+str(i),cost(probe(duration,[stream(codec_type="audio"),stream(width=w,height=h,avg_frame_rate=avg)]),codec))
        now=rng.randrange(-9223372036854775808,9223372036854775808)
        sec=rng.randrange(-1000000,2000000)/1000
        case("generated score "+str(i),score(now,sec))
    case("invalid JSON",raw='{"op":')
    case("valid exponent duration hold",cost(probe("1e2")),held=True)
    case("valid exponent ratio hold",cost(probe("10",[stream(avg_frame_rate="3e1/1")])),held=True)
    case("long decimal duration hold",cost(probe("1.234567890123456")),held=True)
    case("long valid ratio hold",cost(probe("10",[stream(avg_frame_rate="1.234567890123456/1")])),held=True)
    case("raw exponent value hold",raw='{"op":"estimated_cost","profile":{"video_codec":"av1"},"probe":{"streams":[{"codec_type":"video","width":1e2}]}}',held=True)
    case("score exponent hold",raw='{"op":"render_score","now_ms":100,"seconds":4e-07}',held=True)
    case("score type overflow hold",score(9223372036854775808,100),held=True)
    case("score type float hold",score(1.0,100),held=True)
    case("score negative zero time hold",raw='{"op":"render_score","now_ms":-0,"seconds":1}',held=True)
    case("score nonfinite typed hold",score(100,"NaN"),held=True)
    case("missing profile codec hold",{"op":"estimated_cost","probe":{},"profile":{}},held=True)
    case("input cap hold",cost({"text":"x"*(8*1024*1024)}),held=True)
    with tempfile.TemporaryDirectory(prefix="vr-render-cost-oracle-") as t:
        root=Path(t);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-render-cost-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-render-cost-oracle"
        passed=held=0
        results={}
        for label,raw,known,hold in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=raw.encode(),capture_output=True,check=True,timeout=45).stdout)
            if hold:
                assert actual["status"]==503 and "body" not in actual,(label,actual["status"])
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([raw]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert same(actual,expected),(label,actual,expected)
            if known is not MISSING:assert same(actual["body"],known),(label,actual["body"],known)
            results[label]=actual.get("body")
            passed+=1
        assert results["original shorter cost first"]<results["original longer cost second"]
        assert results["original long capped aging"]<results["original later short ticket"]
        print("PASS",passed,"exact original Rust/C synthetic render cost/aging cases;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":
    main()
