#!/usr/bin/env python3
"""Original ICU4X ASS layout vs C ICU76 qualified synthetic strings."""
import argparse
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_ass_layout_fixture"
MAX=(1<<64)-1
WHITE=[*range(9,14),32,0x85,0xa0,0x1680,*range(0x2000,0x200b),0x2028,0x2029,0x202f,0x205f,0x3000]
RANGES=[(0,0x7f),(0xa0,0x17f),(0x370,0x4ff),(0x3000,0x30ff),(0x3400,0x4dbf),(0x4e00,0x9fff),(0xff01,0xff5e)]

def extracted():
    src=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=src[src.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):src.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    stamp=src[src.index("fn format_ass("):src.index("pub fn parse_srt(")]
    validate=src[src.index("pub fn validate("):src.index("pub fn readability(")]
    layout=src[src.index("fn escape_ass_text("):src.index("pub fn to_ass(")]
    assert 'v.round_ties_even() as u32' in layout and 'text.replace(\'\\r\', "")' in layout
    return """use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
#[derive(Debug)]
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
"""+cue+stamp+validate+layout+"""
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){
        Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic ASS JSON invalid"})
    };
    let result=match v["op"].as_str().unwrap(){
        "width"=>Ok(json!(v["text"].as_str().unwrap().chars().map(|c|(char_width_units(c)*100.).round() as u32).collect::<Vec<_>>())),
        "layout"=>video_ass(&serde_json::from_value::<Vec<SubtitleCue>>(v["cues"].clone()).unwrap(),
            v["width"].as_u64().unwrap() as u32,v["height"].as_u64().unwrap() as u32,
            v["bilingual"].as_bool().unwrap(),v["primary_percent"].as_u64().unwrap() as u32,
            v["secondary_percent"].as_u64().unwrap() as u32).map(|x|json!(x)),
        _=>unreachable!()
    };
    match result{Ok(body)=>json!({"status":200,"body":body}),Err(AppError::Invalid(detail))=>json!({"status":400,"detail":detail})}
}
fn main(){
    use std::io::Read;let mut input=String::new();std::io::stdin().read_to_string(&mut input).unwrap();
    let rows:Vec<String>=serde_json::from_str(&input).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
"""
def cue(a,b,text="synthetic",**extra):return dict(start_ms=a,end_ms=b,text=text,**extra)
def layout(cues,width=1920,height=1080,bilingual=True,primary=100,secondary=100):
    return dict(op="layout",cues=cues,width=width,height=height,bilingual=bilingual,primary_percent=primary,secondary_percent=secondary)
def probe(s):return dict(op="width",text=s)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-ass-layout-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-ass-layout-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\nicu_properties="=2.4.0"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=240)
        rust=root/"target/debug/vr-ass-layout-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,held=False,error=None,contains=(),not_contains=(),width_points=None):
            if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
            cases.append(dict(name=name,raw=raw,held=held,error=error,contains=contains,not_contains=not_contains,width_points=width_points))
        # Exhaustive property comparison over every qualified input scalar.
        domain=sorted(set(WHITE).union(*(range(a,b+1) for a,b in RANGES)))
        for i in range(0,len(domain),4096):
            points=domain[i:i+4096]
            case("width exhaustive "+str(i),probe("".join(map(chr,points))),width_points=points)
        ws="".join(map(chr,WHITE))
        text="这是一段很长的合成中文字幕用于验证自动换行以及安全边距"
        english="This is a synthetic long English auxiliary subtitle for layout verification."
        for w,h,size,mx,mv in [(1080,1920,56,59,115),(720,1280,37,40,77),(1920,1080,58,100,59),(1080,1080,58,56,59),(3840,2160,117,200,119)]:
            case(f"original layout geometry {w}x{h}",layout([cue(0,1000,text,secondary_text=english)],w,h),
                contains=(f"PlayResX: {w}\nPlayResY: {h}\nWrapStyle: 2",f"Style: Default,Noto Sans CJK SC,{size},",f",2,{mx},{mx},{mv},1",r"\N{\rSecondary}"))
        case("scaled independently",layout([cue(0,1000,text,secondary_text=english)],1920,1080,True,150,125),
            contains=("Style: Default,Noto Sans CJK SC,87,","Style: Secondary,Noto Sans CJK SC,49,"))
        case("min virtual canvas",layout([cue(0,1000,"short")],0,1,False),contains=("PlayResX: 320\nPlayResY: 320","Style: Default,Noto Sans CJK SC,32,"),not_contains=("Style: Secondary,",))
        case("max canvas and scale",layout([cue(0,1000,"x",secondary_text="y")],16384,16384,True,300,25))
        case("dimensions just around portrait",layout([cue(0,1000,"x")],500,501))
        case("empty cues header only",layout([]),not_contains=("Dialogue:",))
        case("empty primary and auxiliary",layout([cue(0,1000,ws,secondary_text=ws)]),not_contains=("Dialogue:",))
        case("aux only",layout([cue(0,1000,ws,secondary_text="aux")]),contains=(r"Default,,0,0,0,,{\rSecondary}aux",),not_contains=(r"{\rDefault}",))
        case("bilingual false ignores unsupported aux",layout([cue(0,1000,"main",secondary_text="😀")],bilingual=False),contains=("main\n",),not_contains=("😀",r"{\rDefault}"))
        case("bilingual true blank aux no primary tag",layout([cue(0,1000,"x",secondary_text=ws)]),contains=(",,x\n",),not_contains=(r"{\rDefault}",))
        case("override escape and trusted style tags",layout([cue(0,1000,r"你好{\pos(0,0)}"+ "\rX\nsecond",secondary_text=r"{\fs999}evil")]),contains=("（／pos(0,0)）X",r"{\rDefault}",r"{\rSecondary}","（／fs999）evil"),not_contains=(r"{\pos(0,0)}",r"{\fs999}"))
        case("unicode whitespace runs and CR",layout([cue(0,1000,"abc\rdef\t\u3000\u0085ghi\n  jkl  ",secondary_text="a\r\nb")]),contains=("abcdef ghi",r"\N{\rDefault}jkl",r"\N{\rSecondary}a\N{\rSecondary}b"))
        case("NUL preserved",layout([cue(0,1000,"x\0y")]),contains=("x\0y",))
        case("non-ASCII widths",layout([cue(0,1000,"ÀéÑ αβЖж ひらがな カタカナ ，。！？ ＡＭ")],320,400,True,300,300))
        case("long unbroken token scalar split",layout([cue(0,1000,"中"*100,secondary_text="MW"*100)],320,640,True,300,300))
        case("many narrow and wide characters",layout([cue(0,1000,"i"*150+" M"*150+"W"*150)],700,320,False,200,100))
        case("centisecond ties even near zero",layout([cue(5,15,"a"),cue(25,35,"b")]),contains=("0:00:00.00,0:00:00.02","0:00:00.02,0:00:00.04"))
        case("centisecond full u64",layout([cue(MAX-100,MAX,"x")]))
        case("timing error before scale and dimensions",layout([cue(1,1,"x")],20000,20000,True,1,1),error="invalid timing for cue 0")
        case("raw primary byte validation before trim",layout([cue(0,1," "*20001)]),error="cue 0 too long")
        case("scale before dimensions",layout([],20000,20000,True,24,301),error="invalid subtitle font scale")
        case("canvas maximum",layout([],16385,4000),error="invalid ASS canvas dimensions")
        case("scale lower boundary",layout([cue(0,1,"x")],160,120,True,25,25))
        case("raw primary exactly 20k bytes",layout([cue(0,1,"中"*6666+"xx")]))
        case("secondary no semantic length cap",layout([cue(0,1,"x",secondary_text="中"*7000)]))
        case("typed duplicate last",raw='{"op":"layout","cues":[{"start_ms":1,"start_ms":0,"end_ms":1000,"text":"old","text":"new","confidence":0.2}],"width":320,"height":320,"bilingual":false,"primary_percent":100,"secondary_percent":100}',contains=("new\n",))
        rng=random.Random(48)
        alphabet="abc ilI.,'\x60!|:; MW@#%& 123 日本語中文ひらがなカタカナ ΑБé，。！？{}\\\t\r\n\u3000\u0085\0"
        for i in range(128):
            rows=[]
            for j in range(rng.randrange(0,6)):
                a=rng.randrange(0,100000);b=a+rng.randrange(1,100000)
                t="".join(rng.choices(alphabet,k=rng.randrange(0,500)))
                sec="".join(rng.choices(alphabet,k=rng.randrange(0,300))) if rng.randrange(2) else None
                rows.append(cue(a,b,t,secondary_text=sec))
            case("generated layout "+str(i),layout(rows,rng.randrange(0,16385),rng.randrange(0,16385),bool(rng.randrange(2)),rng.randrange(25,301),rng.randrange(25,301)))
        case("invalid JSON",raw='{"op":')
        case("unsupported text scalar",layout([cue(0,1,"x😀")]),held=True)
        case("unsupported selected aux",layout([cue(0,1,"x",secondary_text="😀")]),held=True)
        case("unsupported width",probe("😀"),held=True)
        case("typed positional cue",layout([[0,1,"x",None,None]]),held=True)
        case("typed confidence wrong",layout([cue(0,1,confidence="x")]),held=True)
        case("typed dimensions out of u32",layout([],MAX,320),held=True)
        case("input byte boundary",layout([cue(0,1,"x",secondary_text="x"*(8*1024*1024))]),held=True)
        case("output budget bound",layout([cue(0,1,"x",secondary_text="x"*(2*1024*1024))]),held=True)
        case("width probe cap",probe("x"*100001),held=True)
        case("whole number hold",raw='{"op":"width","text":"x","ignored":1e2}',held=True)
        case("whole depth",raw='{"op":"width","text":"x","ignored":'+'['*128+'0'+']'*128+'}',held=True)
        case("whole nodes",dict(op="width",text="x",ignored=[0]*1000001),held=True)
        passed=held=width_count=0
        for q in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=q["raw"].encode(),capture_output=True,check=True,timeout=30).stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual["status"])
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([q["raw"]]).encode(),capture_output=True,check=True,timeout=30).stdout)[0]
            if q["width_points"] is not None:
                assert actual["status"]==200 and expected["status"]==200,(q["name"],actual["status"],expected["status"])
                assert len(actual["body"])==len(expected["body"])==len(q["width_points"])
                mismatch=[(hex(cp),a,b) for cp,a,b in zip(q["width_points"],actual["body"],expected["body"]) if a!=b]
                assert not mismatch,(q["name"],mismatch)
                width_count+=len(q["width_points"])
            assert actual==expected,(q["name"],actual,expected)
            if q["error"]:assert actual=={"status":400,"detail":q["error"]},(q["name"],actual,q["error"])
            for s in q["contains"]:assert s in actual["body"],(q["name"],s,actual["body"])
            for s in q["not_contains"]:assert s not in actual["body"],(q["name"],s,actual["body"])
            passed+=1
        assert width_count==len(domain)
        print("PASS",passed,"exact original Rust/C synthetic ASS cases;",width_count,"qualified Unicode scalar widths;",held,"explicit holds",flush=True)
if __name__=="__main__":main()
