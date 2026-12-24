#!/usr/bin/env python3
"""Original Rust collection normalization/decoded matching, synthetic only.
No actual owner verification, creator query, credentials, DB or attachments.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_collection_fixture"
SRC=(ROOT/"rust/src/bili_collection.rs").read_text()
BILI=(ROOT/"rust/src/bilibili.rs").read_text()
def extracted():
    title=SRC[SRC.index("fn normalize_title("):SRC.index("fn credential_hash(")]
    helpers=SRC[SRC.index("#[derive(Clone, Debug, PartialEq)]\nstruct Season"):SRC.index("async fn lookup(")]
    loop=SRC[SRC.index("    let mut matches = Vec::new();"):SRC.index("fn safe_cover(")]
    start=loop.index("        let value = BilibiliClient::read_json(")
    end=loop.index("        BilibiliClient::ensure_ok(&value, false)?;",start)
    loop=loop[:start]+'        let value: Value=serde_json::from_str(pages[(page-1) as usize].as_str().unwrap()).unwrap();\n'+loop[end:]
    rate=BILI[BILI.index("fn rate_limited_payload("):BILI.index("fn rate_limited_error(")]
    ensure=BILI[BILI.index("    fn ensure_ok("):BILI.index("    async fn preupload(")]
    return '''use serde_json::{Value,json};
enum AppError{Unavailable(String),Conflict(String)} type AppResult<T>=Result<T,AppError>;
struct BilibiliClient;
'''+rate+'''
impl BilibiliClient{
'''+ensure+'''
}
'''+title+helpers+'''
fn lookup(pages:&[Value],title:&str,known:Option<i64>)->AppResult<Option<Season>>{
'''+loop+'''
fn run(v:&Value)->Value{
 let r=match v["op"].as_str().unwrap(){
 "author"=>{let raw:Value=serde_json::from_str(v["raw"].as_str().unwrap()).unwrap();Ok(json!(author(&raw)))},
 "assigned"=>{let raw:Value=serde_json::from_str(v["raw"].as_str().unwrap()).unwrap();assigned(&raw).map(|v|json!(v.map(|(id,title)|json!({"id":id,"title":title}))))},
 _=>lookup(v["pages"].as_array().unwrap(),v["title"].as_str().unwrap(),v["known"].as_i64())
 .map(|v|json!(v.map(|s|json!({"id":s.id,"section":s.section,"title":s.title}))))
 };
 match r{Ok(x)=>json!({"status":200,"result":x}),
 Err(AppError::Unavailable(e))=>json!({"status":502,"detail":e}),
 Err(AppError::Conflict(e))=>json!({"status":409,"detail":e})}
}
fn main(){use std::io::Read;let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
let v:Value=serde_json::from_str(&s).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
def raw(v):return json.dumps(v,ensure_ascii=False,separators=(",",":"))
def author(v):return dict(op="author",raw=raw(v))
def assigned(v):return dict(op="assigned",raw=raw(v))
def row(id=1,title="fixture",sections=None):
    return dict(season=dict(id=id,title=title),sections=dict(sections=[dict(id=2)] if sections is None else sections))
def page(rows,total=None):
    v=dict(code=0,data=dict(seasons=rows))
    if total is not None:v["data"]["total"]=total
    return v
def lookup(pages,title="fixture",known=None):
    return dict(op="lookup",pages=[raw(v) for v in pages],title=title,known=known)
def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-collection-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-bili-collection-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-collection-oracle"
        filler=[row(i+100,"unrelated") for i in range(30)]
        cases=[
            author({}),author(None),author({"uploader":"　\t","channel":" 中文　频道\n","uploader_id":"ignored"}),
            author({"uploader":0,"channel":None,"uploader_id":"  ID ","channel_id":"later"}),
            author({"uploader":"\0\x01","channel_id":"fallback"}),author({"uploader":"\0 a \0 b \0"}),
            author({"uploader":"x"*79+" y"}),author({"uploader":"😀"*81}),author({"uploader":"\0 \x01"}),
            author({"uploader":"\u001c\u001f\u0085 x \u200b \u202f"}),
            dict(author({}),raw='{"uploader":"synthetic-stale-secret","uploader":"last"}'),
            assigned({"code":-404}),assigned({"code":"-404"}),assigned({"code":-404.0}),
            assigned({"code":0}),assigned({"code":0,"data":None}),assigned({"code":0,"data":{}}),
            assigned({"code":0,"data":{"season":None,"id":1,"title":"fallback"}}),
            assigned({"code":0,"data":{"id":1,"title":"  fixture　"}}),
            assigned({"code":0,"data":{"season":{"id":"+00012","title":"x"}}}),
            assigned({"code":0,"data":{"id":" 1","title":"x"}}),
            assigned({"code":0,"data":{"id":1.0,"title":"x"}}),
            assigned({"code":0,"data":{"id":2**63,"title":"x"}}),
            assigned({"code":0,"data":{"id":2**63-1,"title":"x"}}),
            assigned({"code":0,"data":{"id":"9223372036854775807","title":"x"}}),
            assigned({"code":0,"data":{"id":"9223372036854775808","title":"x"}}),
            assigned({"code":0,"data":{"id":0,"title":"x"}}),assigned({"code":0,"data":{"id":1,"title":"\0　"}}),
            assigned({"code":0,"data":{"id":1,"title":None}}),assigned({"code":0,"data":[]}),
            assigned({"code":"0","data":{"id":1,"title":"x"}}),
            assigned({"code":1,"message":"synthetic-stale-secret"}),
            lookup([page([])]),lookup([page([row()])]),lookup([page([row(title="  fixture　")])]),
            lookup([page([row(id="+001",sections=[{"id":0},{"id":" 2"},{"id":"+003"},{"id":4}])])]),
            lookup([page([row(),row(1,"fixture",[{"id":9}])])]),
            lookup([page([row(),row(2)])]),lookup([page([row(),row(2)])],known=1),
            lookup([page([row(2)])],known=1),lookup([page([row(1,"different")])],known=1),
            lookup([page([row(1,"different",[])])],known=1),lookup([page([row(2,"fixture",[])])],known=1),
            lookup([page([row(3,"different",[])])]),lookup([page([row(title="\0")])],title=""),
            lookup([page([row(),row(0,"different")])]),lookup([page([row(title=None)])]),
            lookup([page([row(id=" 1",title="unrelated")])]),lookup([page([row(sections=[{"id":-1},{"id":1.0}])])]),lookup([page([row(sections=[{"id":-1}])])]),
            lookup([{"code":0,"data":{"seasons":{}}}]),lookup([{"code":-1}]),lookup([{"code":"0"}]),
            lookup([page(filler,30)]),lookup([page(filler,0)]),lookup([page(filler,30.0),page([row()])]),
            lookup([page(filler,"30"),page([row()])]),lookup([page(filler),page([row()])]),
            lookup([page([row()]+filler[:29]),page([row(1,"fixture",[{"id":9}])])]),
            lookup([page([row()]+filler[:29]),page([row(2)])]),
            lookup([page([row(),row(2)]+filler[:28]),page([row(0)])]), # later failure precedes conflict
            lookup([page(filler)]*100),lookup([page(filler)]*99+[page([row()])]),
        ]
        cases.append(dict(lookup([page([row()])]),pages=[raw(page([row()])),"not decoded"]))
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        output=subprocess.check_output([str(CORE)],input=data)
        assert b"synthetic-stale-secret" not in output
        actual=json.loads(output)
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):assert a==b,(i,a,b)
        print("PASS",len(cases),"original Rust/C synthetic collection author/assigned/page matching pairs")
        holds=[
            lookup([]),lookup([page(filler)]),
            dict(lookup([]),pages=["not decoded"]),dict(assigned({}),raw='{"code":0,"ignored":1e0}'),
            assigned({"code":601}),assigned({"code":-404,"message":"上传过快"}),lookup([{"code":"-702"}]),
            dict(author({}),raw=" "*(2*1024*1024+1)),
        ]
        for a in json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode())):
            assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only missing/outside decoded qualification holds")
if __name__=="__main__":main()
