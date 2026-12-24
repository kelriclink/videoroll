#!/usr/bin/env python3
"""Original ASS cache eligibility/planning Rust/C oracle; synthetic only."""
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
MAX=(1<<64)-1
WHITE=[*range(9,14),32,0x85,0xa0,0x1680,*range(0x2000,0x200b),0x2028,0x2029,0x202f,0x205f,0x3000]
def extracted():
    src=(ROOT/"rust/src/media/render_optimization.rs").read_text()
    core=src[src.index("use std::collections"):src.index("/// Returns a resized ASS script")]
    assert "duration_us.saturating_sub(1)" in core and "high-churn:{savings_ratio:.3}>0.200" in core
    return """use serde_json::{Value,json};
"""+core+"""
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){
        Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic event cache JSON invalid"})
    };
    let text=v["text"].as_str().unwrap();
    let body=match v["op"].as_str().unwrap(){
        "static"=>json!(ass_is_static(text)),
        "rate"=>json!(parse_rational(text)),
        "timestamp"=>json!(timestamp_us(text)),
        "plan"=>{
            let (p,reason)=plan_event_cache(text,v["rate"].as_str().unwrap(),v["duration"].as_f64().unwrap());
            json!({"plan":p.map(|x|json!({"boundaries_us":x.boundaries_us,"output_frame_count":x.output_frame_count,"savings_ratio":x.savings_ratio})),"reason":reason})
        }
        _=>unreachable!()
    };json!({"status":200,"body":body})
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
def call(op,text):return dict(op=op,text=text)
def plan(text,rate="15/1",duration=10):return dict(op="plan",text=text,rate=rate,duration=duration)
def event(a,b,text="synthetic",effect="",prefix="Dialogue: "):
    return f"{prefix}0,{a},{b},Default,,0,0,0,{effect},{text}"
def stamp(us):
    sec,frac=divmod(us,1000000)
    return f"{sec//3600}:{sec//60%60:02}:{sec%60:02}.{frac:06}"
def script(*rows):return "[Script Info]\nPlayResX: 3840\nPlayResY: 2160\n[Events]\n"+"\n".join(rows)+"\n"

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-event-cache-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-event-cache-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-event-cache-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,held=False,known=False,body=None,reason=None,bounds=None,frames=None):
            if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
            cases.append(dict(name=name,raw=raw,held=held,known=known,body=body,reason=reason,bounds=bounds,frames=frames))
        ws="".join(map(chr,WHITE))
        case("static empty",call("static",""),known=True,body=True)
        for tag in (r"\t(",r"\T (",r"\move(",r"\MoVe"+ "\t(",r"\fad"+"\f(",r"\fade"+"\r\n("):
            case("function "+repr(tag),call("static",tag),known=True,body=False)
        for tag in (r"\t\(",r"\t"+ "\v(",r"\t"+"\u3000(",r"\tX(",r"\moving(",r"\pos(1,2)",r"\clip(1,2,3,4)"):
            case("not detected "+repr(tag),call("static",tag),known=True,body=True)
        for tag in (r"\k1",r"\K 1",r"\kf\t9",r"\ko"+ "\f1",r"\kt 2"):
            # The literal backslash-t form in kf test would not be whitespace.
            tag=tag.replace(r"\t9","\t9")
            case("karaoke "+repr(tag),call("static",tag),known=True,body=False)
        for tag in (r"\KF1",r"\KO1",r"\k-1",r"\k+1",r"\k"+ "\v1",r"\k"+ "\u30001",r"\k１"):
            case("karaoke nonmatch "+repr(tag),call("static",tag),known=True,body=True)
        case("function anywhere comment",call("static","Comment: synthetic "+r"\t (x)"),known=True,body=False)
        case("effect exact nonblank",call("static",event("0:0:1","0:0:3",effect=" scroll ")),known=True,body=False)
        case("effect Unicode blank",call("static",event("0:0:1","0:0:3",effect="\u3000\u0085")),known=True,body=True)
        case("effect even invalid timestamp",call("static",event("bad","bad",effect="x")),known=True,body=False)
        case("leading space Dialogue ignored",call("static",event("0:0:1","0:0:3",effect="x",prefix=" Dialogue: ")),known=True,body=True)
        case("lowercase Dialogue ignored",call("static",event("0:0:1","0:0:3",effect="x",prefix="dialogue: ")),known=True,body=True)
        case("malformed fewer fields ignored",call("static","Dialogue: 0,0:0:1,0:0:2,,,,x"),known=True,body=True)
        case("text commas not new fields",call("static",event("0:0:1","0:0:3",text="text,x,y,z")),known=True,body=True)
        for s,expected in [("60/1",60.),("30000/1001",30000./1001),(" "+ws+"15/1"+ws,15.),("+1.5/.5",3.),("1./2",0.5),("1 /2",None),("1/ 2",None),("0/1",None),("-0/1",None),("1/-2",None),("1/0",None),("NaN/1",None),("1/Inf",None),("1/2/3",None),("1./.0",None),("1e/2",None),("1/2.",0.5)]:
            case("rate "+repr(s),call("rate",s),known=True,body=expected)
        for s,expected in [("0:00:01.234567",1234567),("+1:+2:+3.25",3723250000),("0:0:-0",0),("0:0:.5",500000),("0:0:1.",1000000),("0:0:0.0000005",1),("0:0:0.00000049",0),("0:0:0.00000051",1),("0:0:60",None),("0:60:0",None),("0:0:-1",None),("0:0:Inf",None),("0:0:NaN",None),("0:0:1,2",None),("0:0: 1",None),("0:0:1:2",None),(" 0:0:1 "+ws,1000000),("18446744073709551615:0:0",None),("18446744073709551616:0:0",None)]:
            case("timestamp "+repr(s),call("timestamp",s),known=True,body=expected)
        ordinary=script(event("0:0:1","0:0:3"),event("0:0:3","0:0:5"),event("0:0:10","0:0:11"))
        case("complex before rate/duration",plan(script(event("0:0:1","0:0:2",text=r"{\fad (100,100)}x")),"bad",0),reason="complex-or-animated-ass")
        case("rate before duration",plan(ordinary,"bad",0),reason="invalid-overlay-frame-rate")
        case("zero duration before rows",plan(ordinary,"15/1",0),reason="zero-duration-events")
        case("negative duration",plan(ordinary,"15/1",-1),reason="zero-duration-events")
        case("eligible original EOF",plan(ordinary),reason="eligible",bounds=[0,1000000,3000000,5000000],frames=151)
        case("sort/dedupe duplicates invalid and reversed",plan(script(event("0:0:3","0:0:5"),event("0:0:1","0:0:3"),event("0:0:1","0:0:3"),event("0:0:5","0:0:2"),event("bad","0:0:2"),"Dialogue: broken")),reason="eligible",bounds=[0,1000000,3000000,5000000])
        case("strict EOF duration minus one",plan(script(event("0:0:0.999998","0:0:0.999999"),event("0:0:0.999999","0:0:1.000000")),"100/1",1),reason="eligible",bounds=[0,999998],frames=101)
        case("tiny rounds to zero duration_us",raw='{"op":"plan","text":'+json.dumps(ordinary)+',"rate":"15/1","duration":0.0000004}',reason="insufficient-event-boundaries")
        case("tiny duration exponent explicitly unqualified",raw='{"op":"plan","text":'+json.dumps(ordinary)+',"rate":"15/1","duration":4e-07}',held=True)
        case("no valid events",plan("Dialogue: malformed"),reason="insufficient-event-boundaries")
        case("short clip",plan(ordinary,"15/1",5),reason="too-short:76<90")
        case("frames 89 threshold",plan(ordinary,"10/1",8.8),reason="too-short:89<90")
        case("frames 90 threshold",plan(ordinary,"10/1",8.875),reason="eligible",frames=90)
        rows=[event(stamp(i*100000),stamp(i*100000+50000)) for i in range(10)]
        case("churn exactly 0.2 permitted",plan(script(*rows),"10/1",9.9),reason="eligible",frames=100)
        rows=[event(stamp(i*100000+10000),stamp(i*100000+60000)) for i in range(10)]
        case("churn above 0.2",plan(script(*rows),"10/1",9.9),reason="high-churn:0.210>0.200")
        rows=[event(stamp(i*100000),stamp(i*100000+50000)) for i in range(4096)]
        case("8192 unique states accepted",plan(script(*rows),"60/1",1000),reason="eligible",frames=60001)
        rows=[event(stamp(i*100000+10000),stamp(i*100000+60000)) for i in range(4096)]
        case("8193 unique states rejected",plan(script(*rows),"60/1",1000),reason="too-many-states:8193>8192")
        case("CRLF and Unicode end trim",plan((script(event("\u3000\u0085"+"0:0:1","0:0:2"+"\u3000\u0085"))).replace("\n","\r\n")),reason="eligible")
        case("standalone CR not line separator",plan(event("0:0:1","0:0:2")+"\r"+event("0:0:3","0:0:4")),reason="eligible",bounds=[0,1000000,2000000])
        case("raw NUL text retained scanner",plan(script(event("0:0:1","0:0:2","x\0y"))),reason="eligible")
        case("unsupported numeric paired known malformed skip",plan(script(event("0:0:1e1","bad"),event("0:0:1","0:0:2"))),reason="eligible",bounds=[0,1000000,2000000])
        rng=random.Random(51)
        for i in range(180):
            rows=[]
            for j in range(rng.randrange(0,20)):
                a,b=rng.randrange(0,30000000),rng.randrange(0,30000000)
                if rng.randrange(5):a,b=sorted((a,b))
                start=rng.choice([stamp(a),stamp(a),stamp(a),"bad"])
                end=rng.choice([stamp(b),stamp(b),stamp(b),"bad"])
                text=rng.choice(["synthetic","x\0y",r"{\t (x)}",r"{\KF1}x","合成😀",r"{\pos (1,2)}",r"\k-1"])
                rows.append(event(start,end,text, rng.choice(["","", "\u3000","effect"] if i%5==0 else ["",""]),rng.choice(["Dialogue: ","Dialogue: "," Dialogue: "])))
            s=script(*rows)
            case("generated static "+str(i),call("static",s))
            case("generated plan "+str(i),plan(s,rng.choice(["15/1","30000/1001","60/1","10/1","bad"]),rng.choice([0,1.25,8.8,20.,60.,100.])))
        case("invalid JSON",raw='{"op":')
        case("unsupported valid exponent rate",call("rate","1e1/1"),held=True)
        case("unsupported long numeric rate",call("rate","1234567890123456/1"),held=True)
        case("unsupported timestamp exponent",call("timestamp","0:0:1e0"),held=True)
        case("unsupported selected timestamp",plan(script(event("0:0:1e0","0:0:2"))),held=True)
        case("frames overflow explicit hold",plan(ordinary,"15/1",MAX),held=True)
        case("raw boundary cap",plan(("Dialogue:0,0:0:1,0:0:2,,,,,,,x\n")*130000,"15/1",100),held=True)
        case("input bytes",call("static","x"*(8*1024*1024)),held=True)
        case("whole numeric exponent",raw='{"op":"static","text":"","ignored":1e2}',held=True)
        case("whole depth",raw='{"op":"static","text":"","ignored":'+'['*128+'0'+']'*128+'}',held=True)
        case("whole nodes",dict(op="static",text="",ignored=[0]*1000001),held=True)
        passed=held=0
        for q in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=q["raw"].encode(),capture_output=True,check=True,timeout=45).stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual["status"])
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([q["raw"]]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert same(actual,expected),(q["name"],actual,expected)
            if q["known"]:assert actual["body"]==q["body"],(q["name"],actual,q["body"])
            if q["reason"]:assert actual["body"]["reason"]==q["reason"],(q["name"],actual,q["reason"])
            if q["bounds"] is not None:assert actual["body"]["plan"]["boundaries_us"]==q["bounds"],(q["name"],actual,q["bounds"])
            if q["frames"] is not None:assert actual["body"]["plan"]["output_frame_count"]==q["frames"],(q["name"],actual,q["frames"])
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic event-cache cases;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":main()
