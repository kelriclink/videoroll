#!/usr/bin/env python3
"""Original Rust decoded Bilibili response and description proposal oracle.
Synthetic successful-HTTP bodies only; actual HTTP/status/stream, provider,
credentials, publication, retry, review, ledger and DB are out of scope.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_receipt_fixture"
SOURCE=(ROOT/"rust/src/bilibili.rs").read_text()
def extracted():
    funcs=SOURCE[SOURCE.index("const DESC_REJECTED:"):SOURCE.index("fn rate_limited_error(")]
    ensure=SOURCE[SOURCE.index("    fn ensure_ok("):SOURCE.index("    async fn preupload(")]
    submit_at=SOURCE.index("    async fn submit_once(")
    tail=SOURCE[SOURCE.index("        if description_rejected(&value)",submit_at):SOURCE.index("    }\n}\n\n/// Build an owner-preserving",submit_at)]
    tail=tail.replace("Self::ensure_ok","BilibiliClient::ensure_ok").replace("parts.len()","parts")
    return '''use serde_json::{Value,json};
enum AppError{Unavailable(String)} type AppResult<T>=Result<T,AppError>;
#[derive(Clone)]struct ArchiveMeta{desc:String,extra:serde_json::Map<String,Value>}
struct BilibiliClient;
'''+funcs+'''
impl BilibiliClient{
'''+ensure+'''
}
fn receipt(value:Value,parts:usize)->AppResult<Value>{
    // The already-successful HTTP decoded body has passed read_json's rate check.
    if rate_limited_payload(&value){return Err(AppError::Unavailable(RATE_LIMITED.into()));}
'''+tail+'''
}
fn encode<T>(r:AppResult<T>,ok:impl FnOnce(T)->Value)->Value{
    match r{Ok(v)=>ok(v),Err(AppError::Unavailable(s))=>json!({"status":502,"detail":s})}
}
fn run(v:&Value)->Value{
    let op=v["op"].as_str().unwrap();
    if op=="description" {
        let mut extra=serde_json::Map::new();
        if let Some(v2)=v.get("desc_v2"){extra.insert("desc_v2".into(),v2.clone());}
        let meta=ArchiveMeta{desc:v["desc"].as_str().unwrap().into(),extra};
        return json!({"status":200,"proposal":retry_description(&meta).map(|retry|
            json!({"desc":retry.desc,"desc_v2_present":retry.extra.contains_key("desc_v2")}))});
    }
    let value:Value=match serde_json::from_str(v["raw"].as_str().unwrap()){
        Ok(value)=>value,Err(_)=>return json!({"status":502,"detail":"Bilibili returned invalid JSON"})
    };
    if op=="upload"||op=="submit_ok"{return encode(BilibiliClient::ensure_ok(&value,op=="upload"),|_|json!({"status":200}));}
    encode(receipt(value,v["parts"].as_u64().unwrap() as usize),|r|json!({"status":200,"receipt":r}))
}
fn main(){use std::io::Read;let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();
let v:Value=serde_json::from_str(&raw).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
def raw(v):return json.dumps(v,ensure_ascii=False)
def case(value,op="receipt",parts=1):return dict(op=op,raw=raw(value),parts=parts)
def desc(text,**extra):return dict(op="description",desc=text,**extra)
def good(**extra):
    data={"bvid":"BVfixture","aid":123};data.update(extra);return {"code":0,"data":data}
def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-receipt-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-bili-receipt-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-receipt-oracle"
        canary="synthetic-secret-like-upstream-must-not-echo"
        cases=[
            case(good()),case(good(),parts=2),case(good(bvid="BV")),case(good(bvid="BV"+"x"*30)),
            case(good(bvid="BV"+"x"*31)),case(good(bvid="bvfixture")),case(good(bvid="BV"+"中"*10)),
            case(good(bvid="BV"+"中"*11)),case(good(bvid="BV\0fixture")),case(good(bvid=None)),case(good(bvid=2)),
            case({"code":0,"data":{"bvid":"BVfixture"}}),case(good(aid=None)),case(good(aid="123")),
            case(good(aid={"fixture":[1,1.0,None,True,2**64-1,-2**63]})),
            case({"code":0,"data":{"bvid":"BVfixture","aid":12,"ignored":canary},"message":canary}),
            case({"code":0,"data":None}),case({"code":0,"data":[{"bvid":"BVfixture"}]}),
            case({"code":"0","data":{"bvid":"BVfixture"}}),case({"code":0.0,"data":{"bvid":"BVfixture"}}),
            case({"code":-500,"message":canary}),case({}),case(None),
            case({"OK":1},"upload"),case({"OK":True},"upload"),case({"OK":"1"},"upload"),case({"OK":1.0},"upload"),
            case({"code":0},"submit_ok"),case({"code":"0"},"submit_ok"),case({"code":0.0},"submit_ok"),
            case({"code":601}),case({"code":"406"}),case({"code":"-702"}),case({"code":"+0601"}),
            case({"code":" 601","message":canary}),case({"code":601.0}),
            case({"code":0,"data":{"bvid":"BVfixture"},"message":"投稿过于频繁"+canary}),
            case({"OK":1,"msg":"上传过快"},"upload"),case({"code":0,"msg":"请求频率过高"},"submit_ok"),
            case({"code":-1,"message":"上传视频过快"+canary}),
            case({"code":21010,"message":"简介过长"}),case({"code":"21010","message":"简介过长"}),
            case({"code":"+021010","message":"过长简介"}),case({"code":"21010 ","message":"简介过长"}),
            case({"code":21010.0,"message":"简介过长"}),case({"code":21010,"msg":"简介过长"}),
            case({"code":21010,"message":"标题过长"}),case({"code":21010,"message":"简介过长，投稿过于频繁"}),
            case({"code":21010,"message":"简介过长","data":{"aid":0}}),
            case({"code":21010,"message":"简介过长","data":{"bvid":""}}),
            case({"code":21010,"message":"简介过长","data":{"aid":None,"bvid":None}}),
            case({"code":21010,"message":"简介过长","data":[{}]}),
            case({"code":21010,"message":"简介过长"},"submit_ok"),
            dict(case({}),raw='{"code":-1,"code":0,"data":{"bvid":"bad","bvid":"BVfixture","aid":{"x":"synthetic-stale-secret","x":"new","nested":[{"y":"synthetic-stale-secret","y":"ok"}]}}}'),
            dict(case({}),raw="not JSON"),dict(case({}),raw='{"code":0,"data":{"bvid":"BV"},"ignored":"\\ud800"}'),
            desc(""),desc("  short  "),desc("short",desc_v2=None),desc("  short  ",desc_v2=[]),
            desc("short",desc_v2=False),desc("x"*1600),desc("x"*1601),
            desc("中"*800),desc("中"*801),desc("😀"*800),desc("😀"*801),
            desc("x"*1597+"中"+"z"),desc("x"*1597+"中"+"zz"),
            desc("x"*1596+"  "+"xyz"),desc("  "+"x"*1600+"  "),
            desc("　"+"中"*800+"　",desc_v2={"old":"opaque"}),
            desc("　"+"中"*801+"　",desc_v2=None),desc("x"*1598+"\0yz"),
            desc("\u0085\u3000\t",desc_v2=0),
        ]
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual_output=subprocess.check_output([str(CORE)],input=data)
        assert b"synthetic-stale-secret" not in actual_output
        actual=json.loads(actual_output)
        def exact(a,b):
            if type(a) is not type(b):return False
            if isinstance(a,dict):return a.keys()==b.keys() and all(exact(a[k],b[k]) for k in a)
            if isinstance(a,list):return len(a)==len(b) and all(exact(x,y) for x,y in zip(a,b))
            return a==b
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert exact(a,b),(i,a,b)
            assert canary not in raw(a)
        print("PASS",len(cases),"exact original Rust/C decoded receipt/redacted classifier and inert description proposal pairs",flush=True)
        holds=[
            dict(case({}),raw='{"code":0,"data":{"bvid":"BVfixture","aid":1.7e308}}'),
            dict(case({}),raw='{"code":0,"data":{"bvid":"BVfixture","aid":0.12345678901234567}}'),
            dict(case({}),raw='{"code":0,"data":{"bvid":"BVfixture","aid":'+'['*128+'0'+']'*128+'}}'),
            dict(case({}),raw='{"code":0,"ignored":1e0}'),
            dict(case({}),raw=" "*(2*1024*1024+1)),desc("x"*(2*1024*1024+1)),
        ]
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert all(a["status"]==501 and "receipt" not in a and "proposal" not in a for a in actual),actual
        print("PASS",len(holds),"C-only qualified Value bounds, no retry/submission/review/metadata action",flush=True)
if __name__=="__main__":main()
