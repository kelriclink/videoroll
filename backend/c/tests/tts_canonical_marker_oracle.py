#!/usr/bin/env python3
"""Original Rust canonical primary-only marker SRT + synthetic SHA256 projection."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_srt_codec_fixture"
MISSING=object()
MAX=(1<<64)-1
def extracted():
    sub=(ROOT/"rust/src/subtitles.rs").read_text()
    cue=sub[sub.index("#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]"):sub.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    stamp=sub[sub.index("fn format_srt("):sub.index("fn format_ass(")]
    codec=sub[sub.index("pub fn to_srt("):sub.index("/// Normalize an independent Bilibili upload copy")]
    validate=sub[sub.index("pub fn validate("):sub.index("pub fn readability(")]
    dub=(ROOT/"rust/src/media/dubbing.rs").read_text()
    translate=dub[dub.index("fn translated_tts_srt("):dub.index("pub async fn process(")]
    assert 'cue.secondary_text = None' in translate and 'hex::encode(Sha256::digest(content.as_bytes()))' in dub
    return r'''use serde_json::{Value,json};
use sha2::{Digest,Sha256};
#[derive(Debug)]
enum AppError{Invalid(String),Conflict(String)}
type AppResult<T>=Result<T,AppError>;
mod subtitles{use super::{AppError,AppResult};use serde::{Deserialize,Serialize};
'''+cue+stamp+codec+validate+"}\n"+translate+r'''
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic SRT JSON invalid"})};
    match translated_tts_srt(&v["snapshot"]){
        Ok(content)=>{
            let sha256=hex::encode(Sha256::digest(content.as_bytes()));
            json!({"status":200,"body":{"srt":content,"sha256":sha256}})
        }
        Err(AppError::Invalid(detail))=>json!({"status":400,"detail":detail}),
        Err(AppError::Conflict(detail))=>json!({"status":409,"detail":detail})
    }
}
fn main(){
    use std::io::Read;let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
    let rows:Vec<String>=serde_json::from_str(&s).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
'''
def snapshot(translated=MISSING,**extra):
    s=extra.copy()
    if translated is not MISSING:s["translated"]=translated
    return s
def cue(a=0,b=1000,text="SYNTHETIC_MARKER",**extra):
    return dict(start_ms=a,end_ms=b,text=text,**extra)
def req(s):return dict(op="tts_snapshot",snapshot=s)
def success(srt):return dict(status=200,body=dict(srt=srt,sha256=hashlib.sha256(srt.encode()).hexdigest()))
def conflict(msg):return dict(status=409,detail=msg)
def invalid(msg):return dict(status=400,detail=msg)
def stamp(ms):
    sec,mi=divmod(ms,1000)
    return f"{sec//3600:02}:{sec//60%60:02}:{sec%60:02},{mi:03}"

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    cases=[]
    def case(label,s=None,*,raw=None,known=MISSING,held=False):
        if raw is None:raw=json.dumps(req(s),ensure_ascii=False,separators=(",",":"))
        cases.append((label,raw,known,held))
    missing=conflict("YouDub requires the canonical translated subtitle timeline")
    empty=conflict("translated subtitle timeline is empty")
    case("original canonical primary unsplit fictional marker",
         snapshot([cue(1000,8000," PRIMARY_MARKER_α ",secondary_text="SECONDARY_MARKER")],
                  render_display=[cue(1000,4000,"DISPLAY_MARKER")],source=[cue(1,2,"SOURCE_MARKER")]),
         known=success("1\n00:00:01,000 --> 00:00:08,000\nPRIMARY_MARKER_α\n\n"))
    case("source order retained unsorted overlapping",snapshot([cue(2000,3000,"A"),cue(500,4000,"B"),cue(0,10,"C")]),
         known=success("1\n00:00:02,000 --> 00:00:03,000\nA\n\n2\n00:00:00,500 --> 00:00:04,000\nB\n\n3\n00:00:00,000 --> 00:00:00,010\nC\n\n"))
    case("empty translated",snapshot([]),known=empty)
    case("missing translated",snapshot(),known=missing)
    case("no fallback to render display",snapshot(render_display=[cue()]),known=missing)
    case("empty translated no display fallback",snapshot([],render_display=[cue()]),known=empty)
    for s in (None,False,1,"synthetic",[],{},snapshot(None),snapshot(False),snapshot(1),snapshot({}),snapshot("synthetic")):
        case("malformed canonical shape "+repr(s),s,known=missing)
    case("missing snapshot",raw='{"op":"tts_snapshot"}',known=missing)
    for row in (None,False,1,"synthetic",{},dict(start_ms=0,end_ms=1),dict(start_ms=0,text="x"),dict(end_ms=1,text="x")):
        case("malformed typed cue "+repr(row),snapshot([row]),known=missing)
    for k,values in (("start_ms",(None,False,-1,0.0,"0")),("end_ms",(None,False,-1,1.0,"1")),
                     ("text",(None,1,False,{})),("secondary_text",(False,1,{},[])),("confidence",(False,"0.5",{},[]))):
        for v in values:
            row=cue();row[k]=v
            case("typed field invalid "+k+repr(v),snapshot([row]),known=missing)
    case("decode malformed later before timing validation",snapshot([cue(1,1),cue(text=False)]),known=missing)
    case("timing zero invalid",snapshot([cue(1,1)]),known=invalid("invalid timing for cue 0"))
    case("timing reversed invalid",snapshot([cue(2,1)]),known=invalid("invalid timing for cue 0"))
    case("later timing index exact",snapshot([cue(),cue(2,1)]),known=invalid("invalid timing for cue 1"))
    case("Unicode scalar trim and internal marker preserved",snapshot([cue(text="\u0085\u3000合成\0PRIMARY\r\nMARKER\u2028\u00a0",secondary_text="IGNORED")]),
         known=success("1\n00:00:00,000 --> 00:00:01,000\n合成\0PRIMARY\r\nMARKER\n\n"))
    case("empty primary still emitted",snapshot([cue(text="",secondary_text="SECONDARY_MARKER")]),
         known=success("1\n00:00:00,000 --> 00:00:01,000\n\n\n"))
    case("all whitespace primary still emitted",snapshot([cue(text=" \u0085\u3000\t\n",secondary_text="SECONDARY_MARKER")]),
         known=success("1\n00:00:00,000 --> 00:00:01,000\n\n\n"))
    case("NUL exact UTF8 hash",snapshot([cue(text="A\0中😀B")]),known=success("1\n00:00:00,000 --> 00:00:01,000\nA\0中😀B\n\n"))
    case("secondary large valid but never written",snapshot([cue(text="PRIMARY",secondary_text="S"*30000)]),
         known=success("1\n00:00:00,000 --> 00:00:01,000\nPRIMARY\n\n"))
    for confidence in (None,0,0.125,-0.0,1,MAX,-9223372036854775808):
        case("ignored confidence typed "+repr(confidence),snapshot([cue(text="PRIMARY",confidence=confidence)]),
             known=success("1\n00:00:00,000 --> 00:00:01,000\nPRIMARY\n\n"))
    for secondary in (None,"","SECONDARY"," \u3000MARKER\0","😀"*1000):
        case("secondary cleared "+repr(secondary)[:40],snapshot([cue(text="PRIMARY",secondary_text=secondary)]),
             known=success("1\n00:00:00,000 --> 00:00:01,000\nPRIMARY\n\n"))
    case("unknown cue fields ignored",snapshot([cue(text="PRIMARY",fictional_extra={"x":1})]),
         known=success("1\n00:00:00,000 --> 00:00:01,000\nPRIMARY\n\n"))
    case("raw primary 20000 bytes allowed",snapshot([cue(text="X"*20000)]),
         known=success("1\n00:00:00,000 --> 00:00:01,000\n"+"X"*20000+"\n\n"))
    case("raw primary 20001 bytes rejected",snapshot([cue(text="X"*20001)]),known=invalid("cue 0 too long"))
    case("raw primary bytes before trim",snapshot([cue(text=" "*20001)]),known=invalid("cue 0 too long"))
    case("UTF8 bytes exact cap",snapshot([cue(text="甲"*6666+"ab")]),
         known=success("1\n00:00:00,000 --> 00:00:01,000\n"+"甲"*6666+"ab\n\n"))
    case("UTF8 bytes cap+1 rejects",snapshot([cue(text="甲"*6667)]),known=invalid("cue 0 too long"))
    case("timing before excessive text for same cue",snapshot([cue(3,3,"X"*20001)]),known=invalid("invalid timing for cue 0"))
    case("earlier excessive before later timing",snapshot([cue(text="X"*20001),cue(1,1)]),known=invalid("cue 0 too long"))
    case("large u64 timestamps",snapshot([cue(MAX-1,MAX,"PRIMARY")]),
         known=success("1\n"+stamp(MAX-1)+" --> "+stamp(MAX)+"\nPRIMARY\n\n"))
    case("unbounded hours format",snapshot([cue(3600000000,3600000001,"PRIMARY")]),
         known=success("1\n"+stamp(3600000000)+" --> "+stamp(3600000001)+"\nPRIMARY\n\n"))
    case("duplicate stored JSON key last",raw='{"op":"tts_snapshot","snapshot":{"translated":[{"start_ms":0,"end_ms":1,"text":"OLD","text":"PRIMARY"}],"render_display":[{"text":"DISPLAY"}]}}',
         known=success("1\n00:00:00,000 --> 00:00:00,001\nPRIMARY\n\n"))
    rng=random.Random(59)
    texts=["MARKER","合成😀\0"," \u0085\u3000PRIMARY\nMARKER ","","  ","A\r\nB","αβ","\\n literal"]
    for i in range(300):
        rows=[]
        for _ in range(rng.randrange(0,8)):
            a=rng.randrange(0,20000)
            b=a+rng.randrange(-5,3000)
            if b<0:b=0
            rows.append(cue(a,b,rng.choice(texts),secondary_text=rng.choice([None,"SECONDARY", "合成\0", ""]),
                            confidence=rng.choice([None,0,0.75,-0.0,MAX])))
        case("generated fictional snapshot "+str(i),snapshot(rows,render_display=[cue(text="DISPLAY_MARKER")],source=[cue(text="SOURCE_MARKER")]))
    case("invalid JSON",raw='{"op":')
    case("sequence-shaped struct hold",snapshot([[0,1000,"MARKER",None,None]]),held=True)
    case("unqualified numeric exponent hold",raw='{"op":"tts_snapshot","snapshot":{"translated":[{"start_ms":0,"end_ms":1,"text":"MARKER","confidence":1e-2}]}}',held=True)
    case("unqualified decimal precision hold",raw='{"op":"tts_snapshot","snapshot":{"translated":[{"start_ms":0,"end_ms":1,"text":"MARKER","confidence":0.1234567890123456}]}}',held=True)
    case("out-of-range timestamp hold",snapshot([cue(0,MAX+1)]),held=True)
    case("whole ignored exponent hold",raw='{"op":"tts_snapshot","snapshot":{"translated":[],"ignored":1e2}}',held=True)
    case("whole depth hold",raw='{"op":"tts_snapshot","snapshot":{"translated":[],"ignored":'+'['*128+'0'+']'*128+'}}',held=True)
    case("whole node hold",snapshot([],ignored=[0]*1000001),held=True)
    case("input bytes hold",snapshot([cue(text="X"*(8*1024*1024))]),held=True)
    with tempfile.TemporaryDirectory(prefix="vr-canonical-marker-oracle-") as t:
        root=Path(t);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-canonical-marker-oracle"\nversion="0.0.0"\nedition="2024"\n[dependencies]\nserde_json="=1.0.154"\nserde={version="=1.0.229",features=["derive"]}\nsha2="=0.10.9"\nhex="=0.4.3"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-canonical-marker-oracle"
        passed=held=positive=0
        for label,raw,known,hold in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=raw.encode(),capture_output=True,check=True,timeout=45).stdout)
            if hold:
                assert actual["status"]==503 and "body" not in actual,(label,actual["status"]);held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([raw]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert actual==expected,(label,repr(actual)[:500],repr(expected)[:500])
            if known is not MISSING:assert actual==known,(label,repr(actual)[:500],repr(known)[:500])
            if actual["status"]==200:
                assert actual["body"]["sha256"]==hashlib.sha256(actual["body"]["srt"].encode()).hexdigest(),label
                positive+=1
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic primary-only marker results;",positive,"positive digest projections;",held,"explicit unqualified holds",flush=True)
if __name__=="__main__":
    main()
