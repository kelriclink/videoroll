#!/usr/bin/env python3
"""Original Rust selection policy vs dormant C, synthetic metadata only.
No video, real caption text, network, provider, worker, DB or storage.
"""
import argparse
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
DRIVER=ROOT/"backend/c/.deps/cmake-debug/vr_subtitle_caption_selection_fixture"

def extracted():
    src=(ROOT/"rust/src/media/youtube_subtitles.rs").read_text()
    selection=src[src.index("#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]"):src.index("#[derive(Debug, Clone, Serialize, Deserialize)]")]
    core=src[src.index("fn normalize("):src.index("async fn capture(")]
    assert 'info[field]' in core and 'a.len().abs_diff(b.len())' in core
    assert 'best(&manual, target)' in core and 'normalize(v).contains("-orig")' in core
    return """use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
"""+selection+core+"""
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){
        Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"caption metadata invalid"})
    };
    let body=select(&v["info"],v["target"].as_str().unwrap(),v["mode"].as_str().unwrap());
    json!({"status":200,"body":body})
}
fn main(){
    use std::io::Read;
    let mut input=String::new(); std::io::stdin().read_to_string(&mut input).unwrap();
    let rows:Vec<String>=serde_json::from_str(&input).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
"""

def spec(info,target="zh",mode="target"):return dict(info=info,target=target,mode=mode)
def valid():return [{"ext":"synthetic"}]
def tracks(*keys):return {k:valid() for k in keys}
def select(language,source="subtitles",reason="target"):return dict(language=language,source=source,reason=reason)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    with tempfile.TemporaryDirectory(prefix="vr-caption-selection-oracle-") as tmp:
        root=Path(tmp);(root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-caption-selection-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-caption-selection-oracle"
        cases=[]
        def case(name,value=None,*,raw=None,held=False,known=False,body=None):
            if raw is None:raw=json.dumps(value,ensure_ascii=False,separators=(",",":"))
            cases.append(dict(name=name,raw=raw,held=held,known=known,body=body))
        ws=" \t\n\r\v\f\u0085\u00a0\u1680"+"".join(chr(c) for c in range(0x2000,0x200b))+"\u2028\u2029\u202f\u205f\u3000"
        info=dict(original_language="en",subtitles=tracks("zh-Hans","live_chat"),automatic_captions=tracks("zh","en-orig","en"))
        case("manual before exact auto",spec(info),known=True,body=select("zh-Hans"))
        case("original language exact auto",spec(info,"zh","auto_source"),known=True,body=select("en","automatic_captions","auto_source"))
        case("off",spec(info,"zh","off"),known=True)
        case("no match",spec(info,"ja"),known=True)
        case("empty target",spec(info,""),known=True,body=select("zh-Hans"))
        case("blank target",spec(info,ws),known=True,body=select("zh-Hans"))
        case("nonwhite target",spec(info,"\ufeff"),known=True)
        case("normalize mixed case separators and unicode trim",spec({"subtitles":tracks("ZH__Hans--CN","zh-hans")},ws+"zh_hans_CN"+ws),known=True,body=select("ZH__Hans--CN"))
        case("primary no partial prefix",spec({"subtitles":tracks("en","enx")}, "eng"),known=True)
        case("manual invalid falls through",spec({"subtitles":{"zh":[],"ZH":{},"zh-CN":[{},False,None],"zh-Hans":[1,"x"]},"automatic_captions":tracks("zh")}),known=True,body=select("zh","automatic_captions"))
        case("nonempty metadata object anywhere",spec({"subtitles":{"en":[None,{},{"any":None},False]}},"en"),known=True,body=select("en"))
        for invalid in ("","live_chat","LiVe_ChAt","x y","é","a/b","a.b","x\0y","x"*65):
            case("bad key "+repr(invalid),spec({"subtitles":tracks(invalid),"automatic_captions":tracks("en")},invalid),known=True)
        case("64 byte key",spec({"subtitles":tracks("x"*64)},"x"*64),known=True,body=select("x"*64))
        case("live-chat raw allowed",spec({"subtitles":tracks("live-chat")},"live_chat"),known=True,body=select("live-chat"))
        case("raw tie after folded",spec({"subtitles":tracks("zh-CN","ZH-cn","Zh-cn")},"zh_cn"),known=True,body=select("ZH-cn"))
        case("score exact before orig penalty",spec({"subtitles":tracks("en","en-orig")},"en-orig"),known=True,body=select("en-orig"))
        case("score region versus base",spec({"subtitles":tracks("zh-Hans","zh-Hant","zh")},"zh-Hant-TW"),known=True,body=select("zh-Hant"))
        case("distinct suffix intersection",spec({"subtitles":tracks("en-a-a-b","en-a-b-c","en-a-a-a")},"en-a-b"))
        case("orig substring not component only",spec({"subtitles":tracks("en-original","en-us")},"en"),known=True,body=select("en-us"))
        case("fallback raw lexical orig",spec({"automatic_captions":tracks("ja","en-orig","AA_ORIG","aa-orig")},"zh","auto_source"),known=True,body=select("AA_ORIG","automatic_captions","auto_source"))
        case("auto source never manual",spec({"subtitles":tracks("en")},"en","auto_source"),known=True)
        case("auto source language priority",spec({"original_language":"ja","default_audio_language":"en","audio_language":"zh","language":"ko","automatic_captions":tracks("ja-JP","en","zh","ko")},"en","auto_source"),known=True,body=select("ja-JP","automatic_captions","auto_source"))
        case("auto skip primary miss and malformed",spec({"original_language":False,"default_audio_language":"xx","audio_language":"zh","language":"ko","automatic_captions":tracks("zh-Hans","ko","en-orig")},"en","auto_source"),known=True,body=select("zh-Hans","automatic_captions","auto_source"))
        case("auto normalized single shortest",spec({"automatic_captions":tracks("aa-a","zz","a__","b","C","c")},"zh","auto_source"),known=True,body=select("a__","automatic_captions","auto_source"))
        case("auto empty normalized key allowed",spec({"automatic_captions":tracks("en","---","_")},"zh","auto_source"),known=True,body=select("---","automatic_captions","auto_source"))
        case("auto normalized length and lower/raw tie",spec({"automatic_captions":tracks("a-B","A-b","a-b-x")},"zh","auto_source"),known=True,body=select("A-b","automatic_captions","auto_source"))
        case("nonobject info",spec([1,"x"]),known=True)
        case("metadata null",spec(None),known=True)
        case("duplicate last removes track",raw='{"info":{"subtitles":{"zh":[{"x":1}],"zh":[]}},"target":"zh","mode":"target"}',known=True)
        case("duplicate last restores track",raw='{"info":{"subtitles":{"zh":[],"zh":[{"x":null}]}},"target":"zh","mode":"target"}',known=True,body=select("zh"))
        case("duplicate field last",raw='{"info":{"subtitles":{"zh":[{"x":1}]},"subtitles":{"en":[{"x":1}]}},"target":"zh","target":"en","mode":"off","mode":"target"}',known=True,body=select("en"))
        case("whole qualified ignored values",spec({"subtitles":{"en":[{"fixture":[18446744073709551615,-9223372036854775808,0.1,None]}]}},"en"),known=True,body=select("en"))
        case("malformed",raw='{"info":')
        case("trailing garbage",raw='{"info":null,"mode":"off","target":"x"} junk')
        # Reproducible generated metadata only, mixed suffix scores/ties.
        rng=random.Random(45)
        keys=["en","EN","en-US","en_us","en-orig","en-original","en-Latn-US","en-a-a-b","en-b-c","zh-Hant","ZH_hans","zh","ja","---","_","ko-KR","live_chat","a/b"]
        for i in range(96):
            def mapping():
                return {k:rng.choice([valid(),[{},None],None,[{},{"x":None}]]) for k in rng.sample(keys,rng.randrange(len(keys)+1))}
            m={"subtitles":mapping(),"automatic_captions":mapping()}
            for k in ("original_language","default_audio_language","audio_language","language"):
                if rng.randrange(2):m[k]=rng.choice(keys+[False,""])
            case("generated "+str(i),spec(m,rng.choice(keys+[ws,"en-a-b-c-d","xx"]),rng.choice(["off","target","auto_source"])))
        case("unsupported mode",spec(info,"zh","unknown"),held=True)
        case("target limit",spec(info,"x"*513),held=True)
        case("auto metadata language limit",spec({"original_language":"x"*513,"automatic_captions":tracks("en")},"zh","auto_source"),held=True)
        case("too many map entries",spec({"subtitles":{f"x{i}":valid() for i in range(10001)}}),held=True)
        case("metadata input bytes",spec({"extra":"x"*(8*1024*1024)}),held=True)
        case("depth",raw='{"info":'+ '['*128+'0'+']'*128+',"target":"zh","mode":"off"}',held=True)
        case("node count",spec({"extra":[0]*1000001}),held=True)
        case("ignored unsupported exponent",raw='{"info":{"ignore":1e2},"target":"zh","mode":"off"}',held=True)
        case("ignored unsupported overflowing number",raw='{"info":{"ignore":18446744073709551616},"target":"zh","mode":"off"}',held=True)
        case("ignored unqualified decimal",raw='{"info":{"ignore":0.1234567890123456},"target":"zh","mode":"off"}',held=True)
        passed=held=0
        for q in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=q["raw"].encode(),capture_output=True,check=True,timeout=30).stdout)
            if q["held"]:
                assert actual["status"]==503 and "body" not in actual,(q["name"],actual)
                held+=1;continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([q["raw"]]).encode(),capture_output=True,check=True,timeout=30).stdout)[0]
            assert actual==expected,(q["name"],actual,expected)
            if q["known"]:assert actual["body"]==q["body"],(q["name"],actual,q["body"])
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic track selections;",held,"explicit unqualified holds",flush=True)

if __name__=="__main__":main()
