#!/usr/bin/env python3
"""Compile the original pure Rust review source spans and compare C offline.
No real model, prompt dispatch, publication, credentials, DB or transport.
The only substituted operation is the async model call: a reached synthetic
envelope is decoded with the original non-SSE serde parser and response tail.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_publish_review_model_fixture"
SOURCE=(ROOT/"rust/src/publish_review.rs").read_text()

def extracted():
    limited=SOURCE[SOURCE.index("fn limited("):SOURCE.index("fn fingerprint(")]
    windows=SOURCE[SOURCE.index("fn review_windows("):SOURCE.index("async fn from_model(")]
    constants=SOURCE[SOURCE.index("const REVIEW_BATCH_CHARS"):SOURCE.index("fn subtitle_size_allowed")]
    budget=SOURCE[SOURCE.index("    let overhead = title.len()"):SOURCE.index("    let total=windows.len();")]
    budget=budget.replace("provider.context_window","context")
    aggregate=SOURCE[SOURCE.index("    let total=windows.len();"):SOURCE.index("#[allow(clippy::too_many_arguments)]\nasync fn review_model_window")]
    actual_call="let report=review_model_window(db,task_id,&provider,&client,title,summary,part,rules,idx+1,total).await?;"
    assert aggregate.count(actual_call)==1
    aggregate=aggregate.replace(actual_call,'let report=parse_window(replies.get(idx).and_then(Value::as_str).ok_or_else(||AppError::Unavailable("synthetic response missing".into()))?)?;')
    response=SOURCE[SOURCE.index("    let content = root\n"):SOURCE.index("#[allow(clippy::too_many_arguments)]\nfn standard_result")]
    assert "AI review did not return boolean approved" in response
    return '''use serde_json::{Value,json};
enum AppError {Unavailable(String)}
type AppResult<T>=Result<T,AppError>;
'''+constants+limited+windows+'''
fn plan<'a>(title:&str,summary:&str,subtitle:&'a str,rules:&str,context:Option<u64>)->AppResult<(usize,usize,Vec<&'a str>)>{
'''+budget+'''
Ok((width,REVIEW_OVERLAP_CHARS.min(width/8),windows))
}
fn parse_window(raw:&str)->AppResult<Value>{
    let root:Value=serde_json::from_str(raw).map_err(|_|AppError::Unavailable("AI review response JSON invalid".into()))?;
'''+response+'''
fn aggregate(windows:Vec<&str>,replies:&Value)->AppResult<Value>{
'''+aggregate+'''
fn run(input:&Value)->Value {
    let title=input["title"].as_str().unwrap();let summary=input["summary"].as_str().unwrap();
    let subtitle=input["subtitle"].as_str().unwrap();let rules=input["rules"].as_str().unwrap();
    let context=input["context"].as_u64();
    match plan(title,summary,subtitle,rules,context) {
        Err(AppError::Unavailable(s))=>json!({"status":502,"detail":s}),
        Ok((width,overlap,windows))=>{
            let spans=windows.iter().map(|part|[if subtitle.is_empty(){0}else{part.as_ptr() as usize-subtitle.as_ptr() as usize},part.len()]).collect::<Vec<_>>();
            let mut result=json!({"plan":{"width":width,"overlap":overlap,"windows":spans}});
            if input["plan_only"]==true {result["status"]=json!(200);return result}
            match aggregate(windows,&input["envelopes"]){
                Ok(report)=>{result["status"]=json!(200);result["response"]=report;},
                Err(AppError::Unavailable(s))=>{result["status"]=json!(502);result["detail"]=json!(s);}
            }
            result
        }
    }
}
fn main(){use std::io::Read;let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();
let inputs:Value=serde_json::from_str(&raw).unwrap();println!("{}",json!(inputs.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''

def envelope(content):return json.dumps({"choices":[{"message":{"content":content}}]},ensure_ascii=False)
def reply(approved=True,reason="ok",tags=None):
    return envelope(json.dumps({"approved":approved,"reason":reason,"risk_tags":tags},ensure_ascii=False))
def case(subtitle="",responses=(),**extra):
    return dict(title="",summary="",subtitle=subtitle,rules="",envelopes=list(responses),**extra)

def main():
    with tempfile.TemporaryDirectory(prefix="vr-review-model-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-review-model-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-review-model-oracle"
        good=reply(True,"  确认\u3000",["  风险 ","风险",None,1,"", "A","a","\0"])
        bad=reply(False," 禁止 ",["风险","new"])
        cases=[
            case("",[good]),case("单窗口",[bad]),case("单窗口",[reply(True,None,{"not":"array"})]),
            case("x",[envelope('{"approved":false,"approved":true,"reason":"old","reason":"new","risk_tags":["a","a"]}')]),
            case("x",['{"choices":[],"choices":[{"message":{"content":"{\\"approved\\":true}"}}]}']),
            case("x",[json.dumps({"choices":{"0":{"message":{"content":'{"approved":true}'}}}})]),
            case("x",['{"choices":{"0":null,"0":{"message":{"content":'+json.dumps('{"approved":true}')+'}}}}']),
            case("x",[reply(True,"中"*161,["😀"*41, " \u0085","x\0y"])]),
            case("x",[reply(True," \t\r\n\u0085\u00a0\u1680\u2000\u200a\u2028\u2029\u202f\u205f\u3000x\u3000 ")]),
            case("x",[reply(True,"x"*160,["x"*40,"x"*41])]),
            case("x",[reply(True,"x",list(range(10))+["same"]*20+["must-not-enter"])]),
            case("x",[reply(True,"x",["t"+str(i) for i in range(25)])]),
            case("x",[]),case("x",[None]),case("x",["{"]),case("x",["null"]),
            case("x",['{"choices":{}}']),case("x",['{"choices":[{"message":{"content":true}}]}']),
            case("x",[envelope("not json")]),case("x",[envelope('{"approved":true} trailing')]),
            case("x",[envelope('{"approved":"true"}')]),case("x",[envelope('{"approved":1}')]),
            case("x",[envelope('{"approved":null}')]),case("x",[envelope('{"reason":"missing"}')]),
            case("x",[envelope('[]')]),case("x",[envelope('{"approved":true,"ignored":1e309}')]),
            case("x",[envelope('{"approved":true,"ignored":"\\ud800"}')]),
            case("x",[envelope('{"approved":true,"ignored":1e308}')]),
            case("",[good],context=6143),case("",[good],context=6144),
            case("",[good],context=0),case("😀"*256,plan_only=True,context=6144),
            case("😀"*257,plan_only=True,context=6144),
            case("中"*480,[good,bad,"not JSON"],context=6144),
            case("中"*480,[bad],context=6144),case("中"*480,[good],context=6144),
            case("中"*480,[good,good,bad],context=6144),
            case("中"*480,[good,good,good,"not JSON"],context=6144),
            case("中"*800,[reply(True,"one",["r"+str(i) for i in range(18)]),
                reply(True,"two",["r0","r18","r19","r20"]),bad,"not JSON"],context=6144),
            case("a"*12000,plan_only=True,context=1048576),
            case("a"*12001,plan_only=True,context=1048576),
            case("中"*30123+"危险内容",plan_only=True,context=1048576),
            case("ab😀中"*3000,plan_only=True),
        ]
        # Byte overhead must not be counted as Unicode scalars.
        cases += [dict(case("😀"*300,plan_only=True,context=6144),title="中"*10),
                  dict(case("😀"*300,plan_only=True,context=6500),title="中"*10,summary="abcd",rules="拒绝"),
                  dict(case("x",plan_only=True,context=2**64-1),title="title")]
        data=json.dumps(cases,ensure_ascii=False).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert a==b,(i,a,b)
            if "plan" in a:
                raw=cases[i]["subtitle"].encode()
                spans=a["plan"]["windows"]
                decoded=[raw[int(s):int(s+n)].decode() for s,n in spans]
                assert "".join(v if j==0 else v[a["plan"]["overlap"]:] for j,v in enumerate(decoded))==cases[i]["subtitle"]
        print("PASS",len(cases),"exact source-extracted Rust/C review context/window/strict response/aggregation cases",flush=True)
        holds=[
            case("x",[envelope('{"approved":true,"ignored":1.7e308}')]),
            case("x",[envelope('{"approved":true,"ignored":'+'['*128+'0'+']'*128+'}')]),
            case("x",['{"choices":[{"message":{"content":"{\\"approved\\":true}"}}],"ignored":1.7e308}']),
            case("x",[' '*65537]),
            case("x"*(2*1024*1024+1),plan_only=True),
        ]
        actual=json.loads(subprocess.check_output([str(CORE)],input=json.dumps(holds).encode()))
        assert len(actual)==len(holds) and all(a["status"]==501 and "response" not in a for a in actual),actual
        print("PASS",len(holds),"C-only fail-closed qualification holds, no model/provider/DB",flush=True)
if __name__=="__main__":main()
