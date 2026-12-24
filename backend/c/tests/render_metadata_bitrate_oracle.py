#!/usr/bin/env python3
"""Original Rust synthetic render metadata/adaptive bitrate comparisons."""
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

def extracted():
    media=ROOT/"rust/src/media"
    ff=(media/"ffmpeg.rs").read_text()
    opt=(media/"render_optimization.rs").read_text()
    devices=(media/"render_devices.rs").read_text()
    info=ff[ff.index("#[derive(Debug, Clone)]\nstruct RenderInfo"):ff.index("fn vaapi_device_args")]
    adaptive=ff[ff.index("fn adaptive_av1_bitrate"):ff.index("fn vaapi_encoder_args")]
    normalize=devices[devices.index("pub(crate) fn normalized_codec"):devices.index("impl LocalDeviceProfiles {",devices.index("pub(crate) fn normalized_codec"))]
    opt=opt[opt.index("pub(crate) fn parse_rational"):opt.index("pub(crate) fn timestamp_us")]
    assert "source.saturating_mul(3).div_ceil(2)" in adaptive and "v.as_u64().map(|n| n as u32)" in info
    return r'''use serde_json::{Value,json};
enum AppError{Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
struct RenderProfile{video_codec:String,video_crf:Option<u8>,rate_control:Option<String>}
'''+"mod render_opt{"+opt+"}\nmod devices{"+normalize+"}\n"+info+adaptive+r'''
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic event cache JSON invalid"})};
    let probe=&v["probe"];
    let op=v["op"].as_str().unwrap();
    if op=="render_info"{
        return match render_info(probe){
            Ok(x)=>json!({"status":200,"body":{"width":x.width,"height":x.height,"duration_seconds":x.duration_seconds,"frame_rate":x.frame_rate,"pixel_format":x.pixel_format,"bit_depth":x.bit_depth}}),
            Err(AppError::Unavailable(detail))=>json!({"status":503,"detail":detail})
        };
    }
    let p=&v["profile"];
    let profile=RenderProfile{video_codec:p["video_codec"].as_str().unwrap().into(),
        video_crf:p["video_crf"].as_u64().map(|n|n as u8),rate_control:p["rate_control"].as_str().map(str::to_owned)};
    let body=match op{"adaptive_av1"=>adaptive_av1_bitrate(&profile,probe),"adaptive_nvenc"=>adaptive_nvenc_bitrate(&profile,probe),_=>unreachable!()};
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

MISSING=object()
def video(**fields):
    return dict(codec_type="video",width=1920,height=1080,avg_frame_rate="30/1",bit_rate="2000000")|fields
def probe(stream=MISSING,duration="10",extra_format=None):
    if stream is MISSING:stream=video()
    return {"format":{"duration":duration}|(extra_format or {}),"streams":stream if isinstance(stream,list) else [stream]}
def profile(codec="av1",q=None,rc=None):return {"video_codec":codec,"video_crf":q,"rate_control":rc}
def req(op,probe,p=None):
    r={"op":op,"probe":probe}
    if p is not None:r["profile"]=p
    return r

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--fixture-netns",action="store_true",required=True)
    parser.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    cases=[]
    def case(name,op=None,p=None,prof=None,*,raw=None,held=False,known=MISSING):
        if raw is None:raw=json.dumps(req(op,p,prof),ensure_ascii=False,separators=(",",":"))
        cases.append((name,raw,held,known))
    I="render_info";A="adaptive_av1";N="adaptive_nvenc"
    info0=dict(width=1920,height=1080,duration_seconds=10.0,frame_rate="30/1",pixel_format="yuv420p",bit_depth=8)
    case("ordinary info",I,probe(),known=info0)
    for p in (None,{},[],{"streams":None},{"streams":[]},{"streams":{}},
              probe([None,False,{},video(codec_type="Video"),video(codec_type="audio")])):
        case("missing first literal video "+repr(p),I,p,known={"detail":"ffprobe video stream missing"})
    case("duration precedence before invalid dimensions",I,probe(video(width=0),duration="bad"),known={"detail":"ffprobe video duration missing"})
    case("dimension invalid",I,probe(video(width=0)),known={"detail":"ffprobe video dimensions invalid"})
    case("first invalid video not rescued by second",I,probe([video(width=0),video()]),known={"detail":"ffprobe video dimensions invalid"})
    case("first literal video only",I,probe([video(codec_type="audio",width=9),video(width=3,height=5),video(width=1)]),known=info0|{"width":3,"height":5})
    for value in ("0","-1","NaN","-Infinity","inf"," 1","1 ","\u30001","1\0","1,2","1e","",None,False,{},[],0,-1):
        case("invalid duration "+repr(value),I,probe(duration=value),known={"detail":"ffprobe video duration missing"})
    for value in ("+10","10.",".25","1.2345",10,0.125,10.25,999999999999999,18446744073709551615):
        case("positive string or numeric duration "+repr(value),I,probe(duration=value))
    for value in ("3",False,None,0,-1,3.0,"+3",[]):
        case("invalid width typed "+repr(value),I,probe(video(width=value)),known={"detail":"ffprobe video dimensions invalid"})
    case("u64 max dimensions clamp",I,probe(video(width=18446744073709551615,height=4294967296)),known=info0|{"width":4294967295,"height":4294967295})
    for avg,r,expected in (("bad","25/1","25/1"),("0/1","bad","30/1"),(None,"1/2","1/2"),
                           (" +25/1\u3000","60/1"," +25/1\u3000"),("1 /2","1/ 2","30/1"),
                           ("NaN/1","30/1","30/1"),("1/0","1/2/3","30/1"),("30/1\0","24/1","24/1"),
                           ("  +1.5/.5 \u0085","bad","  +1.5/.5 \u0085"),(30,30,"30/1")):
        case("rate fallback "+repr((avg,r)),I,probe(video(avg_frame_rate=avg,r_frame_rate=r)),known=info0|{"frame_rate":expected})
    for pix,raw,depth in (("p010le",None,10),(" p012LE\u3000",None,12),("P016le",None,16),("p012p010",None,10),
                          ("p16le p10le",None,10),("p12p14p16",None,16),("p14p9",None,14),("p9",None,9),
                          ("rgb48be",None,16),("BGRA64LE",None,16),("xrgb48",None,8),("p010",8,8),
                          ("p010","9",9),("p010","+11",11),("p010"," 9",10),("p012","4294967304",12),
                          ("p012",4294967304,8),("p012",18446744073709551615,12),("p012",4294967312,16),
                          ("p012",7,12),("p012",17,12),("p012",8.0,12),("p012",-1,12),
                          ("p010",False,10),("x\0P010",None,10),("合成",None,8),("",None,8),
                          (None,13,13),(15,None,8),("rgb48p010",None,10)):
        expected=pix if isinstance(pix,str) else "yuv420p"
        case("depth "+repr((pix,raw)),I,probe(video(pix_fmt=pix,bits_per_raw_sample=raw)),known=info0|{"pixel_format":expected,"bit_depth":depth})
    orig=probe(video(avg_frame_rate="30000/1001",bit_rate="653796"),duration="93.221")
    case("original AV1 adaptive",A,orig,profile(),known=995000)
    case("original NVENC auto",N,probe(),profile("hevc",23,"auto"),known=3000000)
    case("minimum pixel/rate clamp",A,probe(video(width=1,height=1,avg_frame_rate="1/1",bit_rate=1)),profile(),known=250000)
    case("source cap",A,probe(video(bit_rate=120000000)),profile(),known=120000000)
    case("huge pixel-rate saturating floor",A,probe(video(width=18446744073709551615,height=18446744073709551615,avg_frame_rate="240/1",bit_rate=1)),profile(),known=120000000)
    case("NVENC h264 floor",N,probe(video(bit_rate=1)),profile("h264",None,"auto"),known=1991000)
    case("NVENC hevc floor",N,probe(video(bit_rate=1)),profile("hevc",None,"auto"),known=1493000)
    case("ceiling headroom and 1k output",A,probe(video(width=10,height=10,bit_rate=200001)),profile(),known=301000)
    case("container bitrate never used",A,probe(video(bit_rate=None),extra_format={"bit_rate":"12345678"}),profile(),known=None)
    case("first video missing rate",A,probe([video(bit_rate=None),video(bit_rate=3000000)]),profile(),known=None)
    for v in (None,False,"0",0,-1,"-1",120000001,"120000001","bad"," 1000000","1000000 ","1000000.0",1000000.0,"1000000\0",{},[]):
        case("invalid source rate "+repr(v),A,probe(video(bit_rate=v)),profile(),known=None)
    for v in (1,"+1000000","00001000000","120000000",1000000):
        case("valid source rate "+repr(v),A,probe(video(bit_rate=v)),profile())
    for fps in ("240/1","239.99/1","241/1","240.01/1","bad","0/1","1/0","30/1","0.01/1"):
        case("fps boundary "+fps,A,probe(video(avg_frame_rate=fps)),profile(),known=None if fps in ("241/1","240.01/1") else MISSING)
    for codec in ("av1","AV1","av1 ","hevc","h265","h264","avc","H265","avc\0",""):
        for q in (None,0,23,255):
            for rc in (None,"auto","AUTO","cqp","vbr","cbr",""):
                p=profile(codec,q,rc)
                case("AV1 profile "+repr(p),A,orig,p,known=995000 if codec=="av1" and q is None and rc in (None,"auto") else None)
                good=codec in ("hevc","h265","h264","avc") and rc=="auto"
                case("NVENC profile "+repr(p),N,probe(),p,known=3000000 if good else None)
    case("absent profile option fields",A,orig,{"video_codec":"av1"},known=995000)
    case("AV1 invalid metadata returns null",A,{},profile(),known=None)
    case("NVENC invalid duration returns null",N,probe(duration="bad"),profile("hevc",23,"auto"),known=None)
    rng=random.Random(53)
    for i in range(180):
        width=rng.choice([1,640,1280,1920,3840,7680,4294967295,4294967296,"1920",None])
        height=rng.choice([1,360,720,1080,2160,4320,4294967296,0,None])
        stream=video(width=width,height=height,avg_frame_rate=rng.choice(["24/1","30000/1001","60/1","120/1","240/1","15.5/1","bad","0/1"]),
                     r_frame_rate=rng.choice(["30/1","240/1",None,"bad"]),bit_rate=rng.choice([1,"250001",999999,120000000,"120000001","bad"]),
                     bits_per_raw_sample=rng.choice([None,8,4294967306,"10","9","0"]),pix_fmt=rng.choice(["p010","P012LE","bgra64","p14","yuv420p",None]))
        p=probe([video(codec_type="audio"),stream],duration=rng.choice(["10","1.25",0.125,10.25,"bad"]))
        case("generated metadata "+str(i),I,p)
        case("generated adaptive "+str(i),rng.choice([A,N]),p,profile(rng.choice(["av1","hevc","h265","h264","avc"]),None,"auto"))
    case("invalid JSON",raw='{"op":')
    case("valid exponent duration unsupported",I,probe(duration="1e1"),held=True)
    case("valid exponent rate unsupported",I,probe(video(avg_frame_rate="3e1/1")),held=True)
    case("long decimal duration unsupported",I,probe(duration="0.1234567890123456"),held=True)
    case("long average numerator unsupported",I,probe(video(avg_frame_rate="1234567890123456/1")),held=True)
    case("raw exponent value hold",raw='{"op":"render_info","probe":{"format":{"duration":1e1},"streams":[]}}',held=True)
    case("profile invalid typed quality",A,orig,profile(q=256),held=True)
    case("profile missing codec",A,orig,{},held=True)
    case("profile wrong rate control type",N,orig,profile("hevc",23,1),held=True)
    case("input cap",I,{"text":"x"*(8*1024*1024)},held=True)
    with tempfile.TemporaryDirectory(prefix="vr-render-metadata-oracle-") as t:
        root=Path(t);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-render-metadata-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-render-metadata-oracle"
        passed=held=0
        for label,raw,hold,known in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=raw.encode(),capture_output=True,check=True,timeout=45).stdout)
            if hold:
                assert actual["status"]==503 and "body" not in actual,(label,actual)
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([raw]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert same(actual,expected),(label,actual,expected)
            if known is not MISSING:
                found={"detail":actual["detail"]} if "detail" in actual else actual["body"]
                assert same(found,known),(label,found,known)
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic render metadata/adaptive bitrate cases;",held,"explicit unqualified holds",flush=True)

if __name__=="__main__":
    main()
