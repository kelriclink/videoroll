#!/usr/bin/env python3
"""Exact source helpers with supplied fictional output metadata; no media or actual manifests."""
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile

SOURCE=Path(__file__).resolve().parents[3]/"rust/src/media/dubbing.rs"

def extracted():
    s=SOURCE.read_text()
    a=s.index("fn validate_echo_manifest(")
    b=s.index("async fn validate_echo_output(",a)
    c=s.index("    if (actual - duration).abs() > 1.0 {",b)
    d=s.index("    validate_echo_manifest(&rows, duration)\n}",c)
    wrapper=s[c:d]+ "    validate_echo_manifest(&rows, duration)\n}\n"
    old="    let bytes = fs::metadata(manifest).await?.len();"
    assert wrapper.count(old)==1
    wrapper=wrapper.replace(old,"    let bytes = reported_bytes;")
    old="serde_json::from_slice(&fs::read(manifest).await?)"
    assert wrapper.count(old)==1
    wrapper=wrapper.replace(old,"serde_json::from_slice(manifest_text.as_bytes())")
    return r'''
use serde_json::{Value,json};
enum AppError {Unavailable(String),Invalid(String)}
type AppResult<T>=Result<T,AppError>;
'''+s[a:b]+r'''
fn virtual_output(info:&Value,duration:f64,reported_bytes:u64,manifest_text:&str)->AppResult<()>{
    let actual=echo_duration(info)?;
'''+wrapper+r'''
fn response(r:AppResult<()>) -> Value {match r {
    Ok(())=>json!({"status":200}),
    Err(AppError::Unavailable(s))=>json!({"status":503,"detail":s}),
    Err(AppError::Invalid(s))=>json!({"status":400,"detail":s})
}}
fn main(){
 let cases:Vec<String>=serde_json::from_reader(std::io::stdin()).unwrap();
 let result=cases.iter().map(|raw|{
    let r:Value=serde_json::from_str(raw).unwrap();
    match r["op"].as_str().unwrap(){
        "duration"=>match echo_duration(&r["info"]){
            Ok(v)=>json!({"status":200,"duration":v}),Err(e)=>response(Err(e))
        },
        "manifest"=>response(validate_echo_manifest(&r["rows"],r["duration"].as_f64().unwrap())),
        "virtual_output"=>response(virtual_output(&r["info"],r["duration"].as_f64().unwrap(),
                    r["reported_bytes"].as_u64().unwrap(),r["manifest_text"].as_str().unwrap())),
        _=>panic!()
    }
 }).collect::<Vec<_>>();
 println!("{}",serde_json::to_string(&result).unwrap());
}
'''

def info(d="2",streams=None):
    if streams is None:streams=[dict(codec_type="audio"),dict(codec_type="video")]
    return dict(format=dict(duration=d),streams=streams)
def row(a=0,b=1,t="MARKER"):
    return dict(start=a,end=b,text=t)
def duration(v):return dict(op="duration",info=v)
def manifest(rows,d=2):return dict(op="manifest",rows=rows,duration=d)
def virtual(v,rows,d=2,size=64,raw=None):
    return dict(op="virtual_output",info=v,duration=d,reported_bytes=size,
                manifest_text=json.dumps(rows,ensure_ascii=False) if raw is None else raw)
def main():
    assert len(sys.argv)==3 and sys.argv[1]=="--fixture-netns"
    links=json.loads(subprocess.check_output(["ip","-json","link","show"],text=True))
    assert [link["ifname"] for link in links]==["lo"]
    assert json.loads(subprocess.check_output(["ip","-json","route","show"],text=True))==[]
    driver=Path(sys.argv[2]).resolve();cases=[]
    def case(label,req=None,raw=None,hold=False,known=None):
        cases.append((label,raw if raw is not None else json.dumps(req,ensure_ascii=False,separators=(",",":")),hold,known))
    def error(msg,code=503):return dict(status=code,detail=msg)
    bad_duration=error("Index-Echo media duration invalid")
    bad_streams=error("Index-Echo requires video and audio streams")
    bad_rows=error("Index-Echo returned no translated segments")
    bad_timing=error("Index-Echo segment missing translation or has invalid timing")
    valid=dict(status=200)
    case("valid duration",duration(info()),known=dict(status=200,duration=2))
    for d in (None,False,True,2,[],{}, "", "0","-0","-1","+0","nan","NaN","INF","+Infinity","-inf"," 2","2 ","\t2","2\0","０.５","2x","2e","--1","+","..","0x2","2_0"):
        case("invalid duration "+repr(d),duration(info(d)),known=bad_duration)
    for d in (".5","+2.","2.0","0002","0.125","123456789012345","0.00000000000001"):
        case("valid decimal "+d,duration(info(d)))
    for d in ("1e2","1E-10","1234567890123456","0.1234567890123456"):
        case("duration lexical hold "+d,duration(info(d)),hold=True)
    for stream in ([],False,{},[None],[dict(codec_type="video")],[dict(codec_type="audio")],
       [dict(codec_type="Audio"),dict(codec_type="video")],[dict(codec_type="audio"),dict(codec_type="Video")],
       ["audio","video"],[dict(codec_type="audio\0"),dict(codec_type="video")]):
        case("stream type "+repr(stream),duration(info("2",stream)),known=bad_streams)
    case("invalid duration precedes missing streams",duration(info("0",[])),known=bad_duration)
    for v in (None,[],1,False,{"format":2},{"streams":[]},{}):
        case("malformed info "+repr(v),duration(v),known=bad_duration)
    case("stream duplicates and litter",duration(info("2",[None,False,{},dict(codec_type="video"),dict(codec_type="audio"),dict(codec_type="audio")])),known=dict(status=200,duration=2))
    case("last keys",raw='{"op":"duration","info":{"format":{"duration":"0","duration":"2"},"streams":[{"codec_type":"video","codec_type":"audio"},{"codec_type":"video"}]}}',known=dict(status=200,duration=2))
    for rows in (None,False,{},[],1,"MARKER"):
        case("no segments "+repr(rows),manifest(rows),known=bad_rows)
    for r in (None,False,1,"MARKER",[],{},row(None),row("0"),row(True),row(-1),row(0,None),row(0,"1"),row(0,False),row(1,1),row(1,0),row(0,2.51),row(0,1,None),row(0,1,1),row(0,1,False),row(0,1,""),row(0,1,"\u0085\u3000\t\n")):
        case("bad segment "+repr(r),manifest([r]),known=bad_timing)
    for t in ("MARKER"," \u0085甲\u3000","\0","\u200b","\u001c"," 😀 "):
        case("nonblank "+repr(t),manifest([row(0,1,t)]),known=valid)
    case("source end exact tolerance",manifest([row(0,2.5)]),known=valid)
    case("source end over tolerance",manifest([row(0,2.5001)]),known=bad_timing)
    for x in (0.9799,0.98,0.9801,0.984375,0.9794921875,1.0,1.01):
        case("overlap tolerance "+repr(x),manifest([row(0,1),row(x,2)]))
    case("previous can decrease on small permitted overlap",manifest([row(0,1),row(0.99,0.995),row(0.979,1.1)]))
    case("no full coverage requirement",manifest([row(1.5,1.6)]),known=valid)
    case("duplicate row fields",raw='{"op":"manifest","duration":2,"rows":[{"start":-1,"start":0,"end":1,"text":"","text":"MARKER"}]}',known=valid)
    case("raw exponent hold",raw='{"op":"manifest","duration":2,"rows":[{"start":1e-1,"end":1,"text":"MARKER"}]}',hold=True)
    case("precision hold",raw='{"op":"manifest","duration":2,"rows":[{"start":0.1234567890123456,"end":1,"text":"MARKER"}]}',hold=True)
    case("virtual success",virtual(info(),[row()]),known=valid)
    for d in ("0","1","1.0001","2.9999","3","3.0001","4"):
        case("virtual delta "+d,virtual(info(d),[row()]))
    case("virtual invalid duration precedence",virtual(info("0",[]),None,size=33554433,raw="{"),known=bad_duration)
    case("virtual missing stream precedence",virtual(info("2",[]),None,size=33554433,raw="{"),known=bad_streams)
    case("virtual duration mismatch precedence",virtual(info("4"),None,size=33554433,raw="{"),known=error("Index-Echo output duration differs from source"))
    case("virtual file size bound exact",virtual(info(),[row()],size=33554432),known=valid)
    case("virtual size before malformed",virtual(info(),None,size=33554433,raw="{"),known=error("Index-Echo manifest exceeds limit",400))
    for raw in ("{","[] trailing","[1,]","null","[]","[{}]","{}",'{"x":1}'):
        case("virtual supplied malformed/empty "+raw,virtual(info(),None,raw=raw))
    case("virtual inner exponent hold",virtual(info(),None,raw='[{"start":0e0,"end":1,"text":"MARKER"}]'),hold=True)
    case("whole input unknown numeric hold",raw='{"op":"duration","info":{"format":{"duration":"2"},"streams":[]},"ignored":1e0}',hold=True)
    case("outer wrong shape held",None,raw="[]",hold=True)
    rng=random.Random(61)
    for i in range(500):
        data=[];prev=0
        d=rng.choice([0.25,1,2,4,16])
        for _ in range(rng.randrange(0,15)):
            st=prev+rng.choice([-2,-0.03125,-0.015625,0,0.015625,0.125,0.5])
            en=st+rng.choice([-0.25,0,0.015625,0.125,0.5,1,4])
            t=rng.choice(["MARKER","甲","\u0085\u3000","\0","",None,"😀"])
            data.append(row(st,en,t));prev=en
        if i%2:case("generated rows "+str(i),manifest(data,d))
        else:case("generated virtual "+str(i),virtual(info(str(d+rng.choice([0,0.25,1,1.25]))),data,d,rng.choice([0,64,33554432,33554433])))
    # Holds are outside oracle domain, rather than fabricated original errors.
    with tempfile.TemporaryDirectory(prefix="vr-echo-metadata-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-echo-metadata-oracle"\nversion="0.0.0"\nedition="2024"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        expected=iter(json.loads(subprocess.run([str(p/"target/debug/vr-echo-metadata-oracle")],input=json.dumps([raw for _,raw,hold,_ in cases if not hold]).encode(),capture_output=True,check=True,timeout=40).stdout))
        passed=held=positive=0
        for label,raw,hold,known in cases:
            actual=json.loads(subprocess.run([str(driver)],input=raw.encode(),capture_output=True,check=True,timeout=15).stdout)
            if hold:
                assert actual==dict(status=503,held=True),(label,actual);held+=1;continue
            wanted=next(expected)
            assert actual==wanted,(label,actual,wanted)
            if known is not None:assert actual==known,(label,actual,known)
            if "duration" in wanted:assert struct.pack("!d",actual["duration"])==struct.pack("!d",wanted["duration"]),(label,actual,wanted)
            passed+=1;positive+=actual["status"]==200
        print("PASS",passed,"exact original Rust/C virtual Echo metadata cases;",positive,"positive fabricated metadata projections;",held,"explicit qualification holds",flush=True)

if __name__=="__main__":main()
