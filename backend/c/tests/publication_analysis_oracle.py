#!/usr/bin/env python3
"""Offline source-extracted Rust publication analysis preparation/response.
Synthetic segments and already SQL-ordered vocabulary only; no media file,
fingerprint, cache, provider, hierarchy, publication, persistence or network.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_publication_analysis_fixture"
SOURCE=(ROOT/"rust/src/publish_meta.rs").read_text()

def extracted():
    funcs=SOURCE[SOURCE.index("const ANALYSIS_CHUNK_CHARS"):SOURCE.index("async fn ask_content(")]
    loop=SOURCE[SOURCE.index("        let rows=raw.as_array().ok_or_else"):SOURCE.index("    let source=if transcript.trim().is_empty()")].rstrip()
    source=SOURCE[SOURCE.index("    let source=if transcript.trim().is_empty()"):].split(";",1)[0]+";"
    rank=SOURCE[SOURCE.index('    let subject=format!("{title} {desc} {transcript}")'):SOURCE.index("    let client=reqwest::Client::builder().redirect",SOURCE.index('    let subject=format!("{title} {desc} {transcript}")'))]
    response=SOURCE[SOURCE.index('    let value:Value=serde_json::from_str(response.pointer("/choices/0/message/content")'):SOURCE.index("/// Preserve the original per-task tag/summary cache.")]
    return '''use serde_json::{Value,json};
enum AppError{Invalid(String),Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
'''+funcs+'''
fn prepare(v:&Value)->AppResult<Value>{
    let title=v["title"].as_str().unwrap();let desc=v["description"].as_str().unwrap();
    let mut transcript=String::new();
    if let Some(raw)=v["segments"].as_str(){
        if raw.len()>8*1024*1024 {return Err(AppError::Unavailable("publication transcript file exceeds analysis budget".into()));}
        let raw:Value=serde_json::from_str(raw).map_err(|_|AppError::Invalid("invalid publication transcript".into()))?;
'''+loop+'\n'+source+'''
    if title.is_empty() && desc.is_empty() && transcript.trim().is_empty(){return Ok(json!({"skip":true,"source":source}));}
    let vocabulary:Vec<String>=serde_json::from_value(v["vocabulary"].clone()).unwrap();
'''+rank+'''
    let chunks=content_chunks(&transcript)?;
    let mut at=0;
    let spans=chunks.iter().map(|s|{let p=[at,s.len()];at+=s.len();p}).collect::<Vec<_>>();
    Ok(json!({"skip":false,"source":source,"transcript":transcript,"chunks":spans,"candidates":candidates}))
}
fn sanitize(raw:&str)->AppResult<Value>{
    let response:Value=serde_json::from_str(raw).map_err(|_|AppError::Unavailable("publication content analysis response JSON invalid".into()))?;
'''+response+'''
fn run(v:&Value)->Value{
    let response=v["op"]=="response";
    let result=if response{sanitize(v["envelope"].as_str().unwrap())}else{prepare(v)};
    match result{
      Ok(value)=>if response{json!({"status":200,"result":value})}else{json!({"status":200,"plan":value})},
      Err(AppError::Invalid(s))=>json!({"status":400,"detail":s}),
      Err(AppError::Unavailable(s))=>json!({"status":502,"detail":s})
    }
}
fn main(){use std::io::Read;let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();
let v:Value=serde_json::from_str(&raw).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
def raw(v):return json.dumps(v,ensure_ascii=False)
def plan(title="",description="",segments=None,vocabulary=()):
    return dict(op="prepare",title=title,description=description,
                segments=raw(segments) if segments is not None else None,vocabulary=list(vocabulary))
def envelope(content):return raw({"choices":[{"message":{"content":content}}]})
def response(summary,tags):return dict(op="response",envelope=envelope(raw({"summary":summary,"tags":tags})))
def malformed(content):return dict(op="response",envelope=envelope(content))

def main():
    with tempfile.TemporaryDirectory(prefix="vr-publication-analysis-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-publication-analysis-oracle"\nversion="0.0.0"\nedition="2024"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-publication-analysis-oracle"
        tags=["t"+str(i).zfill(2) for i in range(80)]
        cases=[
            plan(),plan("title"),plan(description="desc"),plan(segments=[]),plan(segments=[{"text":" \u3000\t"}]),
            plan("title",segments=[{"text":""},{"text":"\u00a0"}]),
            plan(" ",segments=[{"text":" "}]),
            plan(segments=[{"text":"中"},{"text":3},False,None,{"text":"😀\0末"},{"text":""},{}]),
            dict(plan("x"),segments='[{"text":"old","text":"new"}]'),
            dict(plan("x"),segments='null'),dict(plan("x"),segments='{"text":"x"}'),dict(plan("x"),segments='["literal"]'),
            dict(plan("x"),segments='[malformed]'),dict(plan("x"),segments='[{"text":"x","ignored":1e309}]'),
            plan("title",segments=[{"text":"中"*5999}]),plan("title",segments=[{"text":"😀"*6000}]),
            plan("title",segments=[{"text":"a"*11999}]),plan("title",segments=[{"text":"中"*383999}]),
            plan("title",segments=[{"text":"中"*384000}]),
            plan("甲 #甲 长标签",description="Rust ΟΣ İ",segments=[{"text":"transcript-only 激光 甲 #甲"}],
                 vocabulary=["激光","#甲","长标签","Rust","rust","ος","i̇","transcript-only","无关","甲","原创"]),
            plan("tag first second",description="two words",segments=[{"text":"longer-transcript alpha beta"}],
                 vocabulary=["beta","alpha","longer-transcript","second","first","two words","tag"]),
            plan(" #甲  甲 ",segments=[{"text":"＃甲"}],vocabulary=["#甲"," 甲 ","＃甲","甲","视频分享","videoroll"]),
            plan("i̇ İ Σ σ ς ΟΣ ος",vocabulary=["İ","i̇","Σ","σ","ς","ΟΣ","ος","i"]),
            plan("local A\0B",vocabulary=["a\0b","local","A","B"]),
            plan(" ".join(tags),vocabulary=list(reversed(tags))),
            plan("abc ",segments=[{"text":"very very very long"}],vocabulary=["abc","very","very","very long"]),
            response("  合成摘要  ",["原创","#金属","金属","VideoRoll","视频分享","激光","A,B"]),
            response("  \u0085\u3000x\u3000  ",["a","#＃b","＃# b"," # #x","😀"*20,"😀"*21]),
            response("中"*1200,[None,1,{},True,"x","X","y","z","w","q","r","s"]),
            response("中"*1201,["x"]),response("",["x"]),response("　",["x"]),response(None,["x"]),response(1,["x"]),
            response("ok",{"tag":"not array"}),response("ok",["x,y","x，y","x\ny","x\ry","x\0y","原创","独家首发","VIDEOroll"]),
            response("ok",["Σ","σ","ς","ΟΣ","ος","İ","i̇","i"]),
            malformed('{"summary":"old","summary":"new","tags":["old"],"tags":["new","NEW"]}'),
            malformed('{"summary":"ok","tags":[],"ignored":"\\ud800"}'),
            malformed('{"summary":"ok","tags":[],"ignored":1e309}'),
            malformed('["not object"]'),malformed("not JSON"),malformed('{"summary":"ok"} trailing'),
            dict(op="response",envelope=raw({"choices":{"0":{"message":{"content":'{"summary":"ok","tags":["x"]}'}}}})),
            dict(op="response",envelope='{"choices":{"0":null,"0":{"message":{"content":'+raw('{"summary":"ok","tags":["x"]}')+'}}}}'),
            dict(op="response",envelope='{"choices":[{"message":{"content":true}}]}'),
            dict(op="response",envelope='{"choices":[{"message":{}}]}'),
            dict(op="response",envelope='not JSON'),
        ]
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert a==b,(i,a,b)
            if "plan" in a and not a["plan"]["skip"]:
                t=a["plan"]["transcript"].encode();spans=a["plan"]["chunks"]
                assert b"".join(t[s:s+n] for s,n in spans)==t
                assert all(len(t[s:s+n].decode())<=6000 for s,n in spans)
        print("PASS",len(cases),"exact original Rust/C full transcript chunks, stable candidate ranking and strict sanitize pairs",flush=True)
        holds=[
            dict(plan("x"),segments='[{"text":"ok","ignored":1.7e308}]'),
            dict(plan("x"),segments='[{"text":"ok","ignored":'+'['*128+'0'+']'*128+'}]'),
            malformed('{"summary":"ok","tags":["x"],"ignored":1.7e308}'),
            malformed('{"summary":"ok","tags":["x"],"ignored":'+'['*128+'0'+']'*128+'}'),
            dict(op="response",envelope=" "*131073),
            plan("title",vocabulary=["x"*4097]),
        ]
        boundary=dict(plan("x"),segments=" "*(8*1024*1024+1))
        # Explicit no-content return never touches synthetic vocabulary.
        unused=plan(vocabulary=[None,"x"*4097])
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds+[boundary,unused]).encode()))
        assert all(a["status"]==501 for a in actual[:-2]),actual[:-2]
        assert actual[-2]=={"status":502,"detail":"publication transcript file exceeds analysis budget"}
        assert actual[-1]=={"status":200,"plan":{"skip":True,"source":"metadata_only"}}
        print("PASS",len(holds),"C-only bounds, original input size rejection and unused vocabulary on no-content",flush=True)
if __name__=="__main__":main()
