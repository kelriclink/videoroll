#!/usr/bin/env python3
"""Original Rust deterministic tag source slices vs offline C fixture.
The two original DB reads are the same inert stable analysis snapshot here.
No SQL, URL creation, provider request, tag persistence or publication.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bilibili_tag_resolution_fixture"
SOURCE=(ROOT/"rust/src/bilibili_account_v1.rs").read_text()
CALLER=(ROOT/"rust/src/bilibili.rs").read_text()

def extracted():
    pure=SOURCE[SOURCE.index("fn merge_publish_tags("):SOURCE.index("#[cfg(test)]\nmod publish_tag_tests")]
    prefix=SOURCE[SOURCE.index("    let generated=merge_publish_tags("):SOURCE.index("    let mut endpoint = Url::parse",SOURCE.index("    let generated=merge_publish_tags("))]
    orig="record_tag_resolution(db,job,task,out,source).await"
    assert prefix.count(orig)==1
    prefix=prefix.replace(orig,"audit(out,source,analysis)")
    suffix=SOURCE[SOURCE.index("    if let Ok(response) = bili_get_from",SOURCE.index("pub(crate) async fn resolve_publish_tags(")):SOURCE.index("fn merge_publish_tags(")]
    suffix=suffix.replace('if let Ok(response) = bili_get_from(db, config, "member.bilibili.com", &path).await',
                          'if let Some(response) = recommendation.and_then(|s| serde_json::from_str::<Value>(s).ok())')
    assert "recommendation.and_then" in suffix
    suffix=suffix.replace("record_tag_resolution(db,job,task,tags,source).await","audit(tags,source,analysis)")
    a=SOURCE[SOURCE.index("    let audit=json!",SOURCE.index("async fn record_tag_resolution(")):SOURCE.index("    if sqlx::query",SOURCE.index("async fn record_tag_resolution("))]
    caller=CALLER[CALLER.index('let explicit = if tags == ["视频分享"]'):].split(";",1)[0]+";"
    # Separate typed automatic caller transformation, exact original body.
    return '''use serde_json::{Value,json};
'''+pure+'''
fn audit(tags:Vec<String>,source:&str,analysis:&Value)->Value {
'''+a+'''
audit
}
fn resolve(analysis:&Value,external:bool,explicit:&[String],recommendation:Option<&str>)->Value{
let generated:Vec<String>=serde_json::from_value(analysis["tags"].clone()).unwrap_or_default();
'''+prefix+suffix+'''
fn automatic_tags(tags:Vec<String>)->Vec<String>{
'''+caller+'''
explicit
}
fn run(v:&Value)->Value {
    let analysis=v["analysis"].as_str().map(|s|serde_json::from_str::<Value>(s).unwrap()).unwrap_or(Value::Null);
    let tags:Vec<String>=serde_json::from_value(v["explicit"].clone()).unwrap();
    let explicit=if v["automatic"]==true{automatic_tags(tags)}else{tags};
    json!({"status":200,"audit":resolve(&analysis,v["external"]==true,&explicit,v["recommendation"].as_str())})
}
fn main(){use std::io::Read;let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();
let inputs:Value=serde_json::from_str(&raw).unwrap();println!("{}",json!(inputs.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''

def raw(v):return json.dumps(v,ensure_ascii=False)
def rec(items,code=0):
    return raw({"code":code,"data":[{"tag":x} for x in items]})
def case(explicit=(),analysis=None,recommendation=None,external=False,automatic=False):
    return dict(explicit=list(explicit),analysis=raw(analysis) if analysis is not None else None,
                recommendation=recommendation,external=external,automatic=automatic)
def generated(tags,**extra):return {"tags":tags,**extra}
def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-tag-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-bili-tag-oracle"\nversion="0.0.0"\nedition="2024"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-tag-oracle"
        full=generated(["Rust","  rust ","技术","VideOroll","原创"],source="full_subtitle",summary="合成摘要",
                       chunks=3,cached_candidates=4,ignored="never-audit")
        black=["生活记录","记录","热门","视频分享","分享","videoroll","原创","首发","独家","自制","独家首发"]
        cases=[
            case(),case([],None,rec([" 技术 ","#科学","＃电路"])),case(["显式"],full,rec(["忽略"])),
            case([" Rust ","rust","显式"],full,None,True),case(["Rust"],generated(["rust"]),None),
            case([],full,None,False),case([],full,None,True),
            case(["videoroll","原创","独家","  Rust "],generated(["VideoRoll","首发","独家首发","技术"]),None,True),
            case([""],generated(["x",1,"y"]),rec(["建议"])),case(["x"],generated(["a",False,"b"]),rec(["ignored"])),
            case([],generated("not-array"),rec(["建议"])),case([],generated(None),rec(["建议"])),
            case([],[],rec(["建议"])),case([],True,rec(["建议"])),
            case(["t"+str(i) for i in range(12)],generated(["g"]),None),
            case(["t"+str(i) for i in range(9)],generated(["t0","g","g2"]),None),
            case([],generated(["t"+str(i) for i in range(14)]),None),
            case(["视频分享"],None,rec(["建议"]),automatic=True),
            case(["视频分享"],None,rec(["建议"]),automatic=False),
            case([" 视频分享 "],None,rec(["建议"]),automatic=True),
            case(["视频分享",""],None,rec(["建议"]),automatic=True),
            case(["  ","\u0085\u3000","Α","α","ΟΣ","ος","İ","i̇","i","\0"],None,None),
            case(["\u00a0x\u200a","X","Σ","σ","ς","😀"],generated(["😀","Γ","γ"]),None),
            case([],None,rec(black+["第11条"]),True),
            case([],None,rec(black+["第11条"]),False),
            case([],None,rec(["#＃Tag"," tag "," # #x"," ##＃ ","😀"*20,"😀"*21,"VideoRoll","videoroll","原创"]),True),
            case([],None,rec(["  # ＃x","## ＃x","##＃ x","\u3000＃#标签\u3000","标签"]),False),
            case([],None,rec(["x"]*10+["y"])),case([],None,rec(["x"]*11)),
            case([],None,rec(["x"],0.0)),case([],None,rec(["x"],"0")),case([],None,rec(["x"],-1)),
            case([],None,'{"code":0,"data":{"tag":"x"}}'),
            case([],None,'{"code":0,"data":[null,1,{"tag":false},{"tag":"good"},{"tag":"last"}]}'),
            case([],None,'{"code":-1,"code":0,"data":[{"tag":"old","tag":"new"}]}'),
            case([],None,'not JSON'),case(["local"],None,'not JSON'),
            case([],generated(["local"]),'{'),
            case([],generated([],source={"legacy":[0,1.0]},summary=["opaque",None],
                              chunks=1.0,cached_candidates={"u":2**64-1,"i":-(2**63)}),rec(["建议"])),
            dict(case([],None,None),analysis='{"tags":["old"],"tags":["new"],"summary":{"same":"old","same":"new"}}'),
            dict(case([],None,None),analysis='{"tags":["x"],"source":null,"chunks":1.00,"cached_candidates":[],"summary":false}'),
            case([],generated(["#tag","原创","videoroll","VIDEOROLL","VideoRoll","生活记录"]),rec(["ignored"]),True),
        ]
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        def exact(a,b):
            if type(a) is not type(b):return False
            if isinstance(a,dict):return a.keys()==b.keys() and all(exact(a[k],b[k]) for k in a)
            if isinstance(a,list):return len(a)==len(b) and all(exact(x,y) for x,y in zip(a,b))
            return a==b
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert exact(a,b),(i,a,b)
            assert set(a["audit"])=={"source","tags","analysis_source","summary","generated_tags","chunks","cached_candidates"}
        print("PASS",len(cases),"exact original Rust/C tag priority, Unicode, recommendation first10, audit provenance pairs",flush=True)
        holds=[
            dict(case(),analysis='{"tags":["x"],"chunks":1e0}'),
            dict(case(),analysis='{"tags":["x"],"chunks":18446744073709551616}'),
            dict(case(),analysis='{"tags":["x"],"chunks":0.12345678901234567}'),
            dict(case(),analysis='{"tags":["x"],"chunks":-0}'),
            dict(case(),analysis='{"tags":["x"],"chunks":'+'['*128+'0'+']'*128+'}'),
            case([],None,'{"code":0,"data":[{"tag":"x"}],"ignored":1.7e308}'),
            case([ "x"*65537 ]),
            dict(case(),analysis=raw({"tags":["x"],"summary":"z"*(1024*1024+1)})),
        ]
        extra=case(["local"],None," "*(1024*1024+1))
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds+[extra]).encode()))
        assert all(a["status"]==501 and "audit" not in a for a in actual[:-1]),actual[:-1]
        assert actual[-1]["status"]==200 and actual[-1]["audit"]["tags"]==["local"]
        print("PASS",len(holds),"C-only qualified holds and ignored oversized recommendation after local prefix",flush=True)
if __name__=="__main__":main()
