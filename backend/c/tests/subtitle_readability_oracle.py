#!/usr/bin/env python3
"""Original Rust adaptive readability profile/display vs pure C synthetic."""
import argparse
import json
import os
from pathlib import Path
import random
import re
import struct
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_readability_fixture"
MAX=(1<<64)-1
WHITE=[*range(9,14),32,0x85,0xa0,0x1680,*range(0x2000,0x200b),0x2028,0x2029,0x202f,0x205f,0x3000]

def ranges():
    rust=(ROOT/"rust/src/media/readability_unicode.rs").read_text()
    c=(ROOT/"backend/c/src/services/readability_unicode_table.h").read_text()
    table={}
    for k in ("WIDE","PUNCT"):
        a=re.findall(r"\((0x[0-9a-f]+), (0x[0-9a-f]+)\)",rust.split("const "+k)[1].split("];")[0])
        b=re.findall(r"\{(0x[0-9a-f]+), (0x[0-9a-f]+)\}",c.split(k+"[][2]")[1].split("};")[0])
        assert a==b and a,(k,len(a),len(b))
        table[k]=[(int(x,16),int(y,16)) for x,y in a]
    return table

def extracted():
    src=(ROOT/"rust/src/media/readability.rs").read_text()
    core=src[src.index('#[path = "readability_unicode.rs"]'):src.index("fn percentile(")]
    subs=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=subs[subs.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):subs.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    validate=subs[subs.index("pub fn validate("):subs.index("pub fn readability(")]
    assert "dur / pieces.len() as u64 >= 550" in core and "source.sort_by_key" in core
    return """use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
#[derive(Debug)]
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
"""+cue+validate+core+"""
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){
        Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic readability JSON invalid"})
    };
    if v["op"]=="width" {return json!({"status":200,"body":v["text"].as_str().unwrap().chars().map(|c|(width(c)*100.).round() as u32).collect::<Vec<_>>()});}
    let cues:Vec<SubtitleCue>=serde_json::from_value(v["cues"].clone()).unwrap();
    let p=profile(&cues,v["lang"].as_str().unwrap());
    if v["op"]=="profile" {return json!({"status":200,"body":p});}
    match optimize(&cues,v["bilingual"].as_bool().unwrap(),p){
        Ok((display,stats))=>json!({"status":200,"body":{"profile":p,"display":display,"stats":stats}}),
        Err(AppError::Invalid(detail))=>json!({"status":400,"detail":detail})
    }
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
def cue(a,b,text,**extra):return dict(start_ms=a,end_ms=b,text=text,**extra)
def profile(cues,lang="en"):return dict(op="profile",cues=cues,lang=lang)
def optimize(cues,lang="en",bilingual=False):return dict(op="optimize",cues=cues,lang=lang,bilingual=bilingual)
def width(s):return dict(op="width",text=s)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    table=ranges()
    with tempfile.TemporaryDirectory(prefix="vr-readability-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-readability-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        (root/"src/readability_unicode.rs").write_bytes((ROOT/"rust/src/media/readability_unicode.rs").read_bytes())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-readability-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,held=False,error=None,profile_values=None,stats=None,times=None):
            if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
            cases.append(dict(name=name,raw=raw,held=held,error=error,profile_values=profile_values,stats=stats,times=times))
        # Every interval boundary, neighboring scalar and midpoint, all
        # ASCII and exact White_Space, plus deterministic arbitrary Unicode.
        rng=random.Random(50)
        points=set(range(128))|set(WHITE)
        for rs in table.values():
            for a,b in rs:points.update((a-1,a,a+1,(a+b)//2,b-1,b,b+1))
        points.update(rng.randrange(0,0x110000) for _ in range(4096))
        points=sorted(x for x in points if 0<=x<=0x10ffff and not 0xd800<=x<=0xdfff)
        for i in range(0,len(points),1024):case("width boundary "+str(i),width("".join(map(chr,points[i:i+1024]))))
        ws="".join(map(chr,WHITE))
        case("empty profile en",profile([]),profile_values=(28.,17.,0.9,0.75))
        case("empty profile zh prefix",profile([],ws+"ZH-CN"+ws),profile_values=(23.,18.,0.9,0.75))
        case("ja prefix no separator restriction",profile([],"JAPANESE"),profile_values=(23.,18.,0.9,0.75))
        case("ko prefix",profile([]," ko-KR "),profile_values=(23.,18.,0.9,0.75))
        case("nonprefix",profile([],"en-ZH"),profile_values=(28.,17.,0.9,0.75))
        case("high median",profile([cue(0,1000,"x"*24)]),profile_values=(28.,19.,0.9,0.75))
        case("low median",profile([cue(0,1000,"x"*11)]),profile_values=(28.,15.5,0.9,0.75))
        case("upper median of even",profile([cue(0,1000,"a"),cue(1000,2000,"b"*24)]),profile_values=(28.,19.,0.9,0.75))
        case("invalid duration ignored median but short count",profile([cue(100,50,"x"*30),cue(0,1000,"y"*17)]),profile_values=(28.,17.,1.,0.75))
        case("one fifth short exactly not above",profile([cue(0,500,"x")]+[cue(i*1000,(i+1)*1000,"x"*17) for i in range(1,5)]),profile_values=(28.,17.,0.9,0.75))
        case("CPS floor 250ms",profile([cue(0,1,"x"*6)]),profile_values=(28.,19.,1.,0.75))
        case("profile raw whitespace reading",profile([cue(0,1000,ws+"中😀\0"+ws)]))
        case("empty optimize",optimize([]),stats={"input_segments":0,"output_segments":0})
        case("gap extension original example",optimize([cue(0,450,"very long caption that needs more time"),cue(550,1500,"next")]),stats={"extended_segments":1},times=[(0,500),(550,1500)])
        case("gap max extension cap",optimize([cue(0,100,"x"*35),cue(3000,4000,"next")]),stats={"extended_segments":1},times=[(0,850),(3000,4000)])
        case("extension 10ms unchanged",optimize([cue(0,900,"x"*35),cue(960,1800,"next")]),stats={"extended_segments":0},times=[(0,900),(960,1800)])
        case("extension 11ms",optimize([cue(0,900,"x"*35),cue(961,1800,"next")]),stats={"extended_segments":1},times=[(0,911),(961,1800)])
        case("overlap not shortened",optimize([cue(0,1000,"abc"),cue(900,1500,"def")]),times=[(0,1000),(900,1500)])
        case("raw validate before blank drop",optimize([cue(1,1,ws)]),error="invalid timing for cue 0")
        case("raw byte cap before clean",optimize([cue(0,1000," "*20001)]),error="cue 0 too long")
        case("first raw timing before later length",optimize([cue(1,1,"x"),cue(2,3," "*20001)]),error="invalid timing for cue 0")
        case("clean/drop/stable and secondary",optimize([cue(1000,2000,"  α "+ws+"😀\0 ",secondary_text="原文"+ws+"二"),cue(0,1000,ws),cue(1000,2000,"second",secondary_text=ws)]),stats={"input_segments":2,"output_segments":2},times=[(1000,2000),(1000,2000)])
        text="这是一段相当长的中文字幕，需要在显示的时候进行平衡断行"
        sec="This is a synthetic long source subtitle that should also be balanced for display."
        case("secondary present despite false bilingual",optimize([cue(1000,4000,text,secondary_text=sec)],"zh",False),stats={"split_segments":0},times=[(1000,4000)])
        case("bilingual true no aux split",optimize([cue(0,10000,text*8)],"zh",True),stats={"split_segments":0},times=[(0,10000)])
        case("mono punctuation split weighted durations",optimize([cue(0,20000,(text+"。")*5)],"zh"),stats={"split_segments":1})
        case("mono duration rejects split",optimize([cue(0,449,text*10)],"zh"),stats={"split_segments":0},times=[(0,449)])
        case("equal timing stable order",optimize([cue(0,1000,"z",confidence=-0.0),cue(0,1000,"a",confidence=1)]),times=[(0,1000),(0,1000)])
        case("wrap punctuation balance",optimize([cue(0,2000,"alpha, beta gamma. delta epsilon; zeta")]))
        case("wrap hard scalar midpoint",optimize([cue(0,1000,"中"*80)],"zh",True))
        case("width arbitrary Unicode emoji and combining",optimize([cue(0,4000,("é👩‍🚀αβ\u0301𠀀\u2027"*20),secondary_text="日本語😀"),cue(4500,6000,"next")],"zh"))
        case("weighted huge u64 timing",optimize([cue(0,MAX,"alpha, beta gamma. delta epsilon. "*25)]))
        case("end extension saturating u64",optimize([cue(MAX-900,MAX-600,"x"*35),cue(MAX-100,MAX,"next")]))
        case("final wrap increases raw length beyond cap",optimize([cue(0,1000,"x"*20000)],"en",True),error="cue 0 too long")
        case("typed optional confidence duplicate last",raw='{"op":"optimize","cues":[{"start_ms":1,"start_ms":0,"end_ms":1000,"text":"old","text":"new","confidence":-0}],"lang":"en","bilingual":false}')
        alphabet="abcd ilI.,'\x60!|:; MW@#%& 123 日本語中文ひらがなカタカナ ΑБé，。！？{}\\\t\r\n\u3000\u0085\0😀𠀀\u0301"
        for i in range(180):
            rows=[]
            for j in range(rng.randrange(0,8)):
                a=rng.randrange(0,20000);b=rng.randrange(0,20000)
                if rng.randrange(8):a,b=sorted((a,b))
                if a==b:b+=1
                t="".join(rng.choices(alphabet,k=rng.randrange(0,300)))
                aux="".join(rng.choices(alphabet,k=rng.randrange(0,140))) if rng.randrange(2) else None
                rows.append(cue(a,b,t,secondary_text=aux,confidence=rng.choice([None,-0.0,0.25,1,-1])))
            lang=rng.choice(["zh-CN","JA","en","ko-KR","fr"," "+ws+"ZH"+ws])
            case("generated profile "+str(i),profile(rows,lang))
            case("generated optimize "+str(i),optimize(rows,lang,bool(rng.randrange(2))))
        case("invalid JSON",raw='{"op":')
        case("unsupported language Unicode case mapping",profile([],"Ko"),held=True)
        case("typed wrong optional",optimize([cue(0,1,"x",confidence="x")]),held=True)
        case("typed unsupported numeric",raw='{"op":"optimize","cues":[{"start_ms":0,"end_ms":1,"text":"x","confidence":1e2}],"lang":"en","bilingual":false}',held=True)
        case("raw primary profile cap",profile([cue(0,1,"x"*65537)]),held=True)
        case("secondary clean cap",optimize([cue(0,1,"x",secondary_text="x"*65537)]),held=True)
        case("input cue cap",profile([cue(0,1,"x")]*10001),held=True)
        case("input byte cap",optimize([cue(0,1,"x",secondary_text="x"*(8*1024*1024))]),held=True)
        case("width cap",width("x"*65537),held=True)
        case("whole unknown numeric",raw='{"op":"width","text":"x","ignored":18446744073709551616}',held=True)
        case("whole depth",raw='{"op":"width","text":"x","ignored":'+'['*128+'0'+']'*128+'}',held=True)
        case("whole nodes",dict(op="width",text="x",ignored=[0]*1000001),held=True)
        passed=held=0
        for q in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=q["raw"].encode(),capture_output=True,check=True,timeout=45).stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual["status"])
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([q["raw"]]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert same(actual,expected),(q["name"],actual,expected)
            if q["error"]:assert actual=={"status":400,"detail":q["error"]},(q["name"],actual,q["error"])
            if q["profile_values"] is not None:
                assert tuple(actual["body"][k] for k in ("max_line_units","target_cps","min_display_seconds","max_gap_extension_seconds"))==q["profile_values"]
            if q["stats"]:
                assert all(actual["body"]["stats"][k]==v for k,v in q["stats"].items()),(q["name"],actual["body"]["stats"])
            if q["times"]:
                assert [(r["start_ms"],r["end_ms"]) for r in actual["body"]["display"]]==q["times"],(q["name"],actual["body"]["display"])
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic readability cases;",len(points),"Unicode width boundary/scalar probes;",sum(map(len,table.values())),"exact source table ranges;",held,"explicit holds",flush=True)
if __name__=="__main__":main()
