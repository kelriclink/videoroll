#!/usr/bin/env python3
"""Offline original Rust ASR success stage vs dormant C response parsing.
Only synthetic JSON. No audio generation, provider, credentials, DB or HTTP.
"""
import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_asr_success_fixture"

def extracted():
    source=(ROOT/"rust/src/subtitle_asr_test_v1.rs").read_text()
    funcs=source[source.index("fn normalized_text("):source.index("fn failure(")]
    assert "split_whitespace()" in funcs and "fn parse_segments(" in funcs and "fn success(" in funcs
    # Extract the exact successful post_audio JSON object check and
    # Cloudflare envelope handling. No caller that performs transport,
    # audio generation, account lookup or inference is compiled.
    post=source.index("async fn post_audio(")
    post_start=source.index("    if !data.is_object() {",post)
    post_end=source.index("\n}\nasync fn flac",post_start)
    post_guard=source[post_start:post_end]
    assert 'Whisper API response must be an object' in post_guard and post_guard.endswith("Ok(data)")
    cf=source.index("async fn cloudflare_test(")
    cf_start=source.index('        if data.get("success") == Some(&Value::Bool(false)) {',cf)
    cf_end=source.index("\n    }\n    .await;",cf_start)
    cf_guard=source[cf_start:cf_end]
    assert '.get("result")' in cf_guard and '.unwrap_or(data))' in cf_guard
    return """use serde_json::{Value,json};
#[allow(dead_code)]
enum AppError {Invalid(String)}
type AppResult<T>=Result<T,AppError>;
"""+funcs+"""
fn whisper_object(data:Value)->AppResult<Value>{
"""+post_guard+"""
}
fn cloudflare_result(data:Value)->AppResult<Value>{
"""+cf_guard+"""
}
fn run(input:&Value)->Option<Value>{
    let body:Value=serde_json::from_str(input["raw"].as_str()?).ok()?;
    let kind=input["kind"].as_str()?;
    let data=if kind=="cloudflare"{cloudflare_result(body).ok()?}
        else{whisper_object(body).ok()?};
    Some(success(&parse_segments(&data),input["elapsed"].as_u64()? as u128,kind=="external"))
}
fn main(){
    use std::io::Read;
    let mut input=String::new();
    std::io::stdin().read_to_string(&mut input).unwrap();
    let cases:Value=serde_json::from_str(&input).unwrap();
    println!("{}",json!(cases.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));
}
"""

def shape(v):
    if isinstance(v,dict):return {key:shape(value) for key,value in v.items()}
    if isinstance(v,list):return [shape(x) for x in v]
    if type(v) is float:return (float,struct.pack("!d",v))
    return type(v)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-asr-success-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-asr-success-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-asr-success-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,kind=None,elapsed=42,held=False):
            raw=json.dumps(value,ensure_ascii=False) if raw is None else raw
            for mode in ((kind,) if kind else ("external","groq","cloudflare")):
                cases.append(dict(name=name,kind=mode,raw=raw,elapsed=elapsed,held=held))
        # All 25 Rust Unicode White_Space scalars, plus nonspaces that must survive.
        ws=" \t\n\r\v\f\u0085\u00a0\u1680"+"".join(chr(cp) for cp in range(0x2000,0x200b))+"\u2028\u2029\u202f\u205f\u3000"
        case("all whitespace and preserved format/NUL",{"segments":[{"start":1.25,"end":2.5,
                  "text":ws+"你"+ws+"😀\0\u200b\ufeff\u180e"+ws+"x"+ws}]})
        case("segments win, not sorted",{"segments":[{"start":10,"end":12.25,"text":" first "},
              {"start":-4,"end":-1,"text":"second"},{"start":3,"end":1,"text":" third words "},
              {"start":1,"end":40,"text":ws}], "words":[{"word":"ignored","start":0,"end":99}],"text":"ignored"})
        case("segments empty, words fallback first/last unsorted",{"segments":[None,{"text":ws},{"text":17}],
              "words":[{"start":8,"end":10,"word":" first "},{"start":0,"end":1,"word":ws},
                       {"start":1,"end":2,"word":" last words "}]})
        case("word duration and Unicode scalar count",{"words":[{"start":1.1,"end":1.25,"word":"a😀"},
                    {"start":4.25,"end":6.1,"word":"两个 词"}]})
        case("word fallback plain",{"segments":[],"words":[{"word":ws},{"word":False}],"text":" a"+ws+"b "})
        case("plain text duration",{"text":"  a😀\0   b  "})
        case("empty success",{})
        case("all blank empty success",{"segments":[{"text":ws}],"words":[{},{"word":ws}],"text":ws})
        case("default malformed time and text fields",{"segments":[None,{},{"text":5},
              {"start":"1","end":True,"text":"one"},
              {"start":-1,"end":None,"text":"two"},
              {"start":{},"end":[2],"text":"three"},
              {"start":3,"text":"four"}]})
        case("wrong shape fallback",{"segments":{},"words":4,"text":"raw"})
        case("decimal f64",{"segments":[{"start":0.1,"end":0.3,"text":"x"},
                     {"start":0.12345678901234,"end":0.23456789012345,"text":"y"}]})
        case("negative zero",raw='{"segments":[{"start":-0,"end":-0.0,"text":"zero"},{"start":-0.0,"end":1.00,"text":"one"}]}')
        case("exact integer ceiling",{"segments":[{"start":9007199254740990,"end":9007199254740991,"text":"x"}]},
             elapsed=18446744073709551615)
        case("last duplicate",raw='{"text":"ignored","segments":[{"text":"old"}],"segments":[{"start":1,"start":2,"end":5,"text":"old","text":"new"}]}')
        case("duplicate blank forces words",raw='{"segments":[{"text":"old","text":" "}],"words":[{"word":"first","word":"last","start":2,"end":3}]}')
        case("cloudflare object result",{"success":True,"text":"ignored","result":{"words":[{"word":"result","start":0,"end":1}]}},kind="cloudflare")
        case("cloudflare result nonobject",{"result":[{"text":"ignored"}],"text":"outer"},kind="cloudflare")
        case("cloudflare nonboolean success",{"success":"false","result":{"text":"yes"}},kind="cloudflare")
        case("cloudflare numeric success",{"success":0,"text":"yes"},kind="cloudflare")
        case("cloudflare false overwritten",raw='{"success":false,"success":true,"result":{"text":"old"},"result":{"text":"new"}}',kind="cloudflare")
        for value in (None,[],[{"text":"ignored"}],True,1,"text"):
            case("cloudflare nonobject valid empty",value,kind="cloudflare")
            for mode in ("external","groq"):
                case("whisper nonobject hold",value,kind=mode,held=True)
        case("cloudflare failure hold",{"success":False,"result":{"text":"ignored"},"errors":[{"message":"synthetic"}]},kind="cloudflare",held=True)
        case("unsupported exponent hold",raw='{"segments":[{"start":1e0,"end":2,"text":"x"}]}',held=True)
        case("long decimal hold",raw='{"segments":[{"start":0.12345678901234567,"end":2,"text":"x"}]}',held=True)
        case("integer beyond exact bound hold",raw='{"segments":[{"start":9007199254740992,"end":9007199254740993,"text":"x"}]}',held=True)
        case("ignored unqualified full Value",raw='{"text":"safe","ignored":9e2}',held=True)
        case("overwritten unqualified full Value",raw='{"text":"safe","ignored":1e2,"ignored":1}',held=True)
        case("out of range ignored number",raw='{"text":"safe","ignored":1e309}',held=True)
        case("invalid JSON",raw='{"text":"bad",}',held=True)
        case("invalid surrogate",raw='{"ignored":"\\ud800","text":"safe"}',held=True)
        case("depth hold",raw='{"text":"safe","ignored":'+'['*128+'0'+']'*128+'}',held=True)
        case("node hold",{"text":"safe","ignored":[0]*65536},kind="external",held=True)
        case("size hold",{"text":"safe","ignored":"x"*(2*1024*1024)},kind="external",held=True)
        oracle=json.loads(subprocess.check_output([str(rust)],input=json.dumps(cases,ensure_ascii=False).encode(),timeout=30))
        assert len(oracle)==len(cases)
        passed=held=0
        bodies={}
        for q,expected in zip(cases,oracle):
            proc=subprocess.run([str(DRIVER),q["kind"],str(q["elapsed"])],input=q["raw"].encode(),capture_output=True,check=True,timeout=8)
            actual=json.loads(proc.stdout)
            if q["held"]:
                assert actual=={"status":503,"body":None},(q["name"],q["kind"],actual)
                held+=1
                continue
            assert expected is not None and actual["status"]==200,(q["name"],q["kind"],actual)
            assert actual["body"]==expected and shape(actual["body"])==shape(expected),(q["name"],q["kind"],actual,expected)
            body=actual["body"]
            assert set(body)==({"ok","status_code","elapsed_ms","text","segments","error"}|
                   ({"longest_segment_seconds","longest_segment_chars"} if q["kind"]=="external" else set()))
            assert body["ok"] is True and body["status_code"] is None and body["error"] is None
            bodies[q["name"],q["kind"]]=body
            passed+=1
        # Independent expectations for precedence, unsorted words, chars.
        a=bodies["segments empty, words fallback first/last unsorted","external"]
        assert a["text"]=="first last words" and a["segments"]==1 and a["longest_segment_seconds"]==0.0
        b=bodies["all whitespace and preserved format/NUL","external"]
        assert b["text"]=="你 😀\0\u200b\ufeff\u180e x" and b["longest_segment_chars"]==len(b["text"])
        c=bodies["exact integer ceiling","external"]
        assert c["longest_segment_seconds"]==1.0 and c["elapsed_ms"]==18446744073709551615
        assert bodies["cloudflare object result","cloudflare"]["text"]=="result"
        print("PASS",passed,"exact synthetic Rust/C ASR success DTO pairs;",held,"explicit non-success/unqualified holds",flush=True)

if __name__=="__main__":
    main()
