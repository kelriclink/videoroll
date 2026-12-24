#!/usr/bin/env python3
"""Canonical Rust/C SRT codec oracle, synthetic text only."""
import argparse
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_srt_codec_fixture"
MAX=(1<<64)-1

def extracted():
    src=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=src[src.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):src.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    stamp=src[src.index("fn parse_stamp("):src.index("fn format_ass(")]
    codec=src[src.index("pub fn parse_srt("):src.index("/// Normalize an independent Bilibili upload copy")]
    validate=src[src.index("pub fn validate("):src.index("pub fn readability(")]
    assert 'input.split("\\n\\n").enumerate()' in codec and 'cue.text.len() > 20_000' in validate
    return """use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
#[derive(Debug)]
enum AppError{Invalid(String)}
type AppResult<T>=Result<T,AppError>;
"""+cue+stamp+codec+validate+"""
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){
        Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic SRT JSON invalid"})
    };
    let result=match v["op"].as_str().unwrap(){
        "parse"=>parse_srt(v["text"].as_str().unwrap()).map(|x|json!(x)),
        "write"=>to_srt(&serde_json::from_value::<Vec<SubtitleCue>>(v["cues"].clone()).unwrap()).map(|x|json!(x)),
        _=>unreachable!()
    };
    match result{
        Ok(body)=>json!({"status":200,"body":body}),
        Err(AppError::Invalid(detail))=>json!({"status":400,"detail":detail})
    }
}
fn main(){
    use std::io::Read;let mut input=String::new();std::io::stdin().read_to_string(&mut input).unwrap();
    let rows:Vec<String>=serde_json::from_str(&input).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
"""

def parse(text):return dict(op="parse",text=text)
def write(cues):return dict(op="write",cues=cues)
def cue(a,b,text="synthetic",**extra):return dict(start_ms=a,end_ms=b,text=text,**extra)
def p_cue(a,b,text):return cue(a,b,text,secondary_text=None)
def stamp(ms):
    sec,mi=divmod(ms,1000)
    return f"{sec//3600:02}:{sec//60%60:02}:{sec%60:02},{mi:03}"

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-srt-codec-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-srt-codec-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-srt-codec-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,held=False,known=False,body=None,error=None):
            if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
            cases.append(dict(name=name,raw=raw,held=held,known=known,body=body,error=error))
        ws=" \t\n\r\v\f\u0085\u00a0\u1680"+"".join(chr(cp) for cp in range(0x2000,0x200b))+"\u2028\u2029\u202f\u205f\u3000"
        case("empty",parse(""),known=True,body=[])
        case("no arrows",parse("1\ntext\n\nother"),known=True,body=[])
        case("BOM CRLF CR LF mixed",parse("\ufeff\ufeff1\r\n00:00:01,000 --> 00:00:02,000\r  line \r\n second\t\r\n\r\n2\n00:02.000 --> 00:03.000\n合成😀\0"),known=True,body=[p_cue(1000,2000,"  line\n second"),p_cue(2000,3000,"合成😀\0")])
        case("literal double LF only",parse("0:01.000-->0:02.000\nfirst\n \n0:03.000-->0:04.000\nsecond"),known=True,body=[p_cue(1000,2000,"first\n0:03.000-->0:04.000\nsecond")])
        case("first row WEBVTT prefix skips block",parse("WEBVTTanything\n0:01.000-->0:02.000\nx\n\n0:03.000-->0:04.000\ny"),known=True,body=[p_cue(3000,4000,"y")])
        case("WEBVTT with leading space not skipped",parse(" WEBVTT\n0:01.000-->0:02.000\nx"),known=True,body=[p_cue(1000,2000,"x")])
        case("first arrow only after arbitrary identifier",parse("anything\nid\n0:01.000-->0:02.000 position:1%\ntext-->retained"),known=True,body=[p_cue(1000,2000,"text-->retained")])
        case("valid timing no text skip",parse("0:01.000-->0:02.000\n \u3000"),known=True,body=[])
        case("bad timing even no text",parse("0:02.000-->0:01.000"),error="nonpositive cue duration in block 0")
        case("block index counts empty pairs",parse("\n\n\n\nnote\n\n0:00.000-->bad\nx"),error="invalid cue end in block 3")
        case("start errors first",parse("bad-->bad\nx"),error="invalid cue start in block 0")
        case("time end first whitespace token",parse("0:01.000 --> \u30000:02.000\u0085bad\nx"),known=True,body=[p_cue(1000,2000,"x")])
        case("timestamp plus in fields and fraction",parse("+0:+0:+1.+12 --> +0:+2.+34\nx"),known=True,body=[p_cue(1012,2034,"x")])
        case("multiple separators",parse("0:00.000 --> 0:01.000-->0:02.000\nx"),error="invalid cue end in block 0")
        case("minutes seconds overflow",parse("00:99:00,000 --> 00:00:05,000\nx"),error="invalid cue start in block 0")
        case("seconds overflow",parse("0:60.000 --> 1:01.000\nx"),error="invalid cue start in block 0")
        case("fraction exactly bytes",parse("0:00.00 --> 0:01.000\nx"),error="invalid cue start in block 0")
        case("fraction nonASCII",parse("0:00.１２３ --> 0:01.000\nx"),error="invalid cue start in block 0")
        case("hours checked multiplication",parse("18446744073709551615:0:0.000 --> 1:0:0.000\nx"),error="invalid cue start in block 0")
        case("hours checked addition",parse(stamp(MAX-1)+" --> "+stamp(MAX).replace("," ,".")+"\nx"),known=True,body=[p_cue(MAX-1,MAX,"x")])
        case("timestamp beyond max",parse(stamp(MAX)+" --> "+stamp(MAX+1)+"\nx"),error="invalid cue end in block 0")
        case("u64 parse plus zero padding",parse("0000000000000000000000000:0.000 --> 0:0.001\nx"),known=True,body=[p_cue(0,1,"x")])
        case("raw NUL not whitespace",parse("0:0.000-->0:0.001\n\0"),known=True,body=[p_cue(0,1,"\0")])
        case("nonspace BOM inside text",parse("0:0.000-->0:0.001\n\ufeff\u200b\u180e"),known=True,body=[p_cue(0,1,"\ufeff\u200b\u180e")])
        case("all Unicode trim end",parse("0:0.000-->0:0.001\nx"+ws.replace("\n","").replace("\r","")),known=True,body=[p_cue(0,1,"x")])
        case("parse accepts long primary",parse("0:0.000-->0:0.001\n"+"😀"*5001),known=True,body=[p_cue(0,1,"😀"*5001)])
        case("write empty",write([]),known=True,body="")
        case("write exact bilingual trim",write([cue(1234,5678,ws+"合成😀\0\nline \t"+ws,secondary_text=ws+"second"+ws,confidence=1)]),known=True,body="1\n00:00:01,234 --> 00:00:05,678\n合成😀\0\nline\nsecond\n\n")
        case("writer blank primary allowed, secondary optional",write([cue(0,1,ws,secondary_text=" x "),cue(1,2,"x",secondary_text=ws),cue(2,3,"y")]),known=True,body="1\n00:00:00,000 --> 00:00:00,001\n\nx\n\n2\n00:00:00,001 --> 00:00:00,002\nx\n\n3\n00:00:00,002 --> 00:00:00,003\ny\n\n")
        case("writer preserves embedded CR and LF",write([cue(0,1,"x\r\n y\rz\n")]),known=True,body="1\n00:00:00,000 --> 00:00:00,001\nx\r\n y\rz\n\n")
        case("writer overlapping unordered",write([cue(10,20),cue(0,15),cue(3,4)]))
        case("writer full timestamp range",write([cue(MAX-1,MAX,secondary_text="raw")]),known=True,body=f"1\n{stamp(MAX-1)} --> {stamp(MAX)}\nsynthetic\nraw\n\n")
        case("writer raw primary 20k bytes",write([cue(0,1,"😀"*5000)]))
        case("writer rejects 20k+ before trim",write([cue(0,1," "*20001)]),error="cue 0 too long")
        case("writer secondary unlimited semantics",write([cue(0,1,"x",secondary_text="😀"*6000)]))
        case("writer timing before raw primary",write([cue(1,1,"x"*20001)]),error="invalid timing for cue 0")
        case("writer earlier cue length before later timing",write([cue(0,1,"x"*20001),cue(2,1)]),error="cue 0 too long")
        case("writer duplicate last and optional confidence ignored",raw='{"op":"write","cues":[{"start_ms":1,"start_ms":0,"end_ms":1000,"text":"old","text":"new","confidence":0.2,"secondary_text":null}]}',known=True,body="1\n00:00:00,000 --> 00:00:01,000\nnew\n\n")
        rng=random.Random(47)
        for i in range(96):
            rows=[]
            for j in range(rng.randrange(0,8)):
                a=rng.randrange(0,100000);b=rng.randrange(0,100000)
                if rng.randrange(4):a,b=sorted((a,b))
                t=rng.choice(["",ws," x ","text\r\nline","合成😀\0","x\u3000\ny"])
                rows.append(cue(a,b,t,secondary_text=rng.choice([None," other ",ws]),confidence=rng.choice([None,0.25,1])))
            case("generated write "+str(i),write(rows))
        for i in range(128):
            blocks=[]
            for j in range(rng.randrange(0,8)):
                a=rng.randrange(0,100000);b=rng.randrange(0,100000)
                if rng.randrange(4):a,b=sorted((a,b))
                s=stamp(a);e=stamp(b)
                if rng.randrange(7)==0:s=rng.choice(["bad","0:60.000","0:1.x01","0:0.00","+0:0.+00"])
                if rng.randrange(7)==0:e=rng.choice(["bad","0:00.000word","0:00.00","0:0.+12"])
                lead=rng.choice(["","WEBVTT\n"," \n","id\n"])
                text=rng.choice(["","x"," 合成😀\0 \u3000","line\n \nnext","x-->y"])
                blocks.append(lead+s+rng.choice([" --> ","-->","-->\u0085"])+e+rng.choice([""," pos:x"])+"\n"+text)
            data=rng.choice(["","\ufeff\ufeff"])+rng.choice(["\n\n","\n\n\n","\r\n\r\n"]).join(blocks)
            case("generated parse "+str(i),parse(data))
        case("malformed JSON",raw='{"op":')
        case("input bytes cap",parse("x"*(8*1024*1024)),held=True)
        case("parse count cap",parse("0:0.000-->0:0.001\nx\n\n"*100001),held=True)
        case("parse output charge cap",parse("0:0.000-->0:0.001\n"+"x"*(6*1024*1024)),held=True)
        case("writer output charge cap",write([cue(0,1,"x",secondary_text="x"*(6*1024*1024))]),held=True)
        case("typed row positional hold",write([[0,1,"x",None,None]]),held=True)
        case("typed confidence invalid hold",write([cue(0,1,confidence="x")]),held=True)
        case("typed exponent hold",raw='{"op":"write","cues":[{"start_ms":0,"end_ms":1,"text":"x","confidence":1e2}]}',held=True)
        case("whole unknown number hold",raw='{"op":"parse","text":"","ignored":18446744073709551616}',held=True)
        case("whole depth cap",raw='{"op":"parse","text":"","ignored":'+'['*128+'0'+']'*128+'}',held=True)
        case("whole node cap",dict(op="parse",text="",ignored=[0]*1000001),held=True)
        passed=held=0
        for q in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=q["raw"].encode(),capture_output=True,check=True,timeout=30).stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual["status"])
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([q["raw"]]).encode(),capture_output=True,check=True,timeout=30).stdout)[0]
            assert actual==expected,(q["name"],actual,expected)
            if q["known"]:assert actual["body"]==q["body"],(q["name"],actual,q["body"])
            if q["error"]:assert actual=={"status":400,"detail":q["error"]},(q["name"],actual,q["error"])
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic SRT codec cases;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":main()
