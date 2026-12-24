#!/usr/bin/env python3
"""Original Rust native subtitle selection (inert add callback) and CID projection."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_subtitle_plan_fixture"
SRC=(ROOT/"rust/src/bili_subtitles.rs").read_text()
def cut(l,r):
    a=SRC.index(l);return SRC[a:SRC.index(r,a)]
def extracted():
    cids=cut("fn archive_cids(","fn completed_token(")
    code=cut("fn language_code(","#[derive(Debug)]\nstruct NativeTrack")
    tracks=cut("fn native_tracks(","async fn upload_srt(").replace("Vec<NativeTrack>","Vec<Value>").replace("    use crate::subtitles::{SubtitleCue, bili_upload_srt, to_srt};\n","")
    l=tracks.index("    let mut add = ");r=tracks.index("    // Use structured",l)
    tracks=tracks[:l]+'''    let mut add=|lan:&'static str,key:&str|->AppResult<()>{tracks.push(json!({"lan":lan,"key":key}));Ok(())};
'''+tracks[r:]
    public=cut('            if page_data.pointer("/data/aid")','            archive_cids(&page_data, record.expected_parts)?')
    public=public.replace("record.aid","expected_aid").replace("record.bvid","expected_bvid")
    return '''use serde_json::{Value,json};
use std::collections::HashSet;
enum AppError{Unavailable(String),Conflict(String)} type AppResult<T>=Result<T,AppError>;
const CHINESE:&str="zh";const ENGLISH:&str="en";
'''+code+tracks+cids+'''
fn public(page_data:Value,expected_aid:i64,expected_bvid:&str,expected:i16)->AppResult<Vec<i64>>{
'''+public+'''
archive_cids(&page_data,expected)}
fn run(v:&Value)->Value{
 let x:Value=serde_json::from_str(v["raw"].as_str().unwrap()).unwrap();
 let mode=v["op"].as_str().unwrap();
 let r=if mode=="tracks"{native_tracks(&x,v["target"].as_str().unwrap(),v["source"].as_str().unwrap()).map(|a|json!(a))}
 else{
 let aid=v["aid"].as_i64().unwrap();let bvid=v["bvid"].as_str().unwrap();let expected=v["expected"].as_i64().unwrap() as i16;
 if mode=="owner"{owner_archive_cids(&x,aid,bvid,expected).map(|a|json!(a))}
 else{public(x,aid,bvid,expected).map(|a|json!(a))}
 };
 match r{Ok(x)=>json!({"status":200,"result":x}),Err(AppError::Conflict(e))=>json!({"status":409,"detail":e}),
 Err(AppError::Unavailable(e))=>json!({"status":502,"detail":e})}
}
fn main(){use std::io::Read;let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
let v:Value=serde_json::from_str(&s).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
def raw(v):return json.dumps(v,ensure_ascii=False,separators=(",",":"))
def tracks(v,target="zh",source="auto"):
    return dict(op="tracks",raw=raw(v),target=target,source=source)
def cids(v,op="public",expected=1,aid=1,bvid="BVfixture"):
    return dict(op=op,raw=raw(v),expected=expected,aid=aid,bvid=bvid)
def public(pages,**kw):
    d={"pages":[{"cid":cid} for cid in pages]};d.update(kw);return {"data":d}
def owner(pages,aid=1,bvid="BVfixture"):
    return {"data":{"archive":{"aid":aid,"bvid":bvid},"videos":[{"cid":cid} for cid in pages]}}
def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-subtitle-plan-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-bili-subtitle-plan-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-subtitle-plan-oracle"
        cases=[
            tracks({}),tracks(None),tracks({},source="en"),tracks({},source="ZH_CN"),
            tracks({"translation":True,"source_language":"en","target_language":"zh"}),
            tracks({"translation":True,"source_language":"zh","target_language":"en"}),
            tracks({"translation":True,"source_language":"zh","target_language":"zh"}),
            tracks({"translation":True,"source_language":"en","target_language":"en"}),
            tracks({"translation":True,"source_language":"auto","target_language":"en"}),
            tracks({"translation":True,"source_language":"auto","target_language":"zh"}),
            tracks({"translation":"true","source_language":"en","target_language":"zh"}),
            tracks({"translation":1,"source_language":"en","target_language":"zh"}),
            tracks({"translation":False,"source_language":"en","target_language":"zh"}),
            tracks({"source_language":None,"youtube_subtitle":{"language":"en"}},source="zh"),
            tracks({"source_language":0,"youtube_subtitle":{"language":"en"}},source="zh"),
            tracks({"source_language":"","youtube_subtitle":{"language":"en"}},source="zh"),
            tracks({"youtube_subtitle":{"language":"en"}}),tracks({"youtube_subtitle":{"language":""}},source="zh"),
            tracks({"youtube_subtitle":{"language":False}},source="zh"),
            tracks({"translation":True,"source_language":"en","target_language":None,"selective_translation_profile":{"target_lang":"zh"}}),
            tracks({"translation":True,"source_language":"en","target_language":"","selective_translation_profile":{"target_lang":"zh"}}),
            tracks({"translation":True,"source_language":"en","selective_translation_profile":{"target_lang":1}},target="zh"),
            tracks({"translation":True,"source_language":"en"},target="zh"),
            tracks({"source_language":"EN-us"}),tracks({"source_language":"　english　"}),tracks({"source_language":"ENG"}),
            tracks({"source_language":"en_"}),tracks({"source_language":"en-中文"}),tracks({"source_language":"en\0"}),
            tracks({"source_language":"ZH-hans"}),tracks({"source_language":"Chinese"}),tracks({"source_language":"cmn"}),
            tracks({"source_language":"zh-TW"}),tracks({"source_language":"中文"}),tracks({"source_language":"ENGLISH "}),
            dict(tracks({}),raw='{"source_language":"synthetic-stale","source_language":"en"}'),
            cids(public([11])),cids(public([22,11]),expected=2),cids(public([]),expected=0),
            cids(public([2**63-1])),cids(public([2**63])),cids(public([1.0])),
            cids(public(["1"])),cids(public([True])),cids(public([0])),cids(public([-1])),
            cids(public([1,1]),expected=2),cids(public([1,2]),expected=1),cids(public(["bad",1]),expected=1),
            cids(public([1]),expected=-1),cids({}),cids({"data":{"pages":[{}]}}),
            cids(public([1],aid=0)),cids(public([1],aid="0")),cids(public([1],aid=1.0)),
            cids(public([1],bvid="wrong")),cids(public([1],bvid=1)),cids(public([1],aid=None,bvid=None)),
            cids(owner([3,2]),"owner",expected=2),cids(owner([1]),"owner"),
            cids(owner([1],aid="1"),"owner"),cids(owner([1],bvid=None),"owner"),
            cids(owner([1],bvid="wrong"),"owner"),cids(owner([1,1]),"owner",expected=2),
            cids({"data":{"archive":{"aid":1}}},"owner"),cids({},"owner"),
            cids(owner([]),"owner",expected=0),cids(owner([1,2]),"owner",expected=1),
            cids(public([i+1 for i in range(32767,0,-1)]),expected=32767),
        ]
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):assert a==b,(i,a,b)
        print("PASS",len(cases),"original Rust/C inert track selection and decoded CID projection pairs")
        holds=[dict(tracks({}),raw='{"ignore":1e0}'),dict(tracks({}),raw=" "*(2*1024*1024+1)),
            tracks({},source="x"*65537),dict(cids(public([1])),raw="malformed"),
            cids(public([1]),expected=32768)]
        for a in json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode())):
            assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only synthetic input qualification holds")
if __name__=="__main__":main()
