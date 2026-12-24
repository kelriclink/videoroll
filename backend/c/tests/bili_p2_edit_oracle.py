#!/usr/bin/env python3
"""Original Rust append_p2_payload vs synthetic offline C owner-edit body.
No live credentials, account, owner query, media, publication or ledger.
The inert fixture-token strings are not credentials. Original omission of
creation_statement is intentionally documented, not a new API correction.
"""
import copy
import json
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_p2_edit_fixture"
SOURCE=(ROOT/"rust/src/bilibili.rs").read_text()
def extracted():
    original=SOURCE[SOURCE.index("fn append_p2_payload("):SOURCE.index("fn member_origin(")]
    return '''use serde_json::{Value,json};
enum AppError{Conflict(String),Invalid(String)} type AppResult<T>=Result<T,AppError>;
'''+original+'''
fn run(v:&Value)->Value{
    let owner:Value=serde_json::from_str(v["owner"].as_str().unwrap()).unwrap();
    match append_p2_payload(&owner,v["aid"].as_i64().unwrap(),v["filename"].as_str().unwrap(),
        v["cid"].as_i64().unwrap(),v["title"].as_str().unwrap(),v["fixture_token"].as_str().unwrap()){
        Ok(body)=>json!({"status":200,"body":body}),
        Err(AppError::Conflict(s))=>json!({"status":409,"detail":s}),
        Err(AppError::Invalid(s))=>json!({"status":400,"detail":s})
    }
}
fn main(){use std::io::Read;let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();
let v:Value=serde_json::from_str(&raw).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
def raw(v):return json.dumps(v,ensure_ascii=False)
BASE={"archive":{"aid":10,"title":"Original","copyright":2,"tid":171,"tag":"test","desc":"source",
                "topic_id":2323,"mission_id":45,"cover43":None,
                "recreate":{"auth":1,"editable":1,"switch":-1},"human_type2":{"id":123,"name":"category"},
                "web_os":3,"limited_free":{"read_only":True},"creation_statement":{"id":1}},
      "subtitle":{"allow":False,"lan":"","draft_list":None},"no_disturbance":0,"act_reserve_create":False,
      "videos":[{"cid":11,"filename":"original_fixture","title":"P1","desc":"first","unneeded":"pruned"}],
      "read_only":"pruned"}
TOKEN="fixture-token-not-real"
def case(owner=BASE,**extra):
    return dict(owner=raw(owner),aid=extra.get("aid",10),filename=extra.get("filename","dubbed_fixture"),
                cid=extra.get("cid",20),title=extra.get("title","合成P2"),fixture_token=extra.get("fixture_token",TOKEN))
def archive(**patch):
    o=copy.deepcopy(BASE);o["archive"].update(patch);return o
def part(**patch):
    o=copy.deepcopy(BASE);o["videos"][0].update(patch);return o
def owner(**patch):
    o=copy.deepcopy(BASE);o.update(patch);return o
def deleted(*keys):
    o=copy.deepcopy(BASE)
    for k in keys:o["archive"].pop(k,None)
    return o
def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-p2-edit-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-bili-p2-edit-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-p2-edit-oracle"
        cases=[
            case(),case(archive(human_type2={"id":0,"name":""})),case(archive(human_type2=456)),
            case(archive(human_type2=None,recreate=None,neutral_mark="fixture-mark")),
            case(archive(human_type2=-1)),case(archive(human_type2={"id":"123"})),
            case(archive(recreate={"auth":1})),case(archive(recreate=1)),case(archive(recreate=0)),
            case(archive(recreate={"switch":1})),case(archive(recreate={"switch":1.0})),
            case(archive(desc_v2=[{"type":1,"raw":[1,1.0,None,True,2**64-1,-2**63]}],
                         dynamic={"opaque":"yes"},interactive=2.0,desc_format_id=4,cover="cover",cover43="cover43",
                         up_close_danmu=True,up_close_danmaku=False,no_reprint=0)),
            case(archive(desc_format_id=None,dynamic=None,interactive=None,no_reprint=None)),
            case(archive(topic_id=None,mission_id=None,neutral_mark=None,source=None)),
            case(archive(title=None)),case(archive(copyright=None)),case(archive(tid=None)),case(archive(tag=None)),case(archive(desc=None)),
            case(deleted("title","copyright","tid","tag","desc")),case(archive(tid=0)),case(archive(tid="171")),case(archive(tid=171.0)),
            case(archive(title=7,copyright=False,tag={"odd":"value"},desc=[])),
            case(owner(archive=None,videos=[])),case(owner(archive=[],videos=[])),case(owner(videos=[])),
            case(owner(videos=[BASE["videos"][0],BASE["videos"][0]])),case(owner(videos=[None])),
            case(owner(videos=[None]),aid=11),case(archive(aid="10")),case(aid=0),case(aid=11),
            case(part(cid=0)),case(part(cid=20)),case(part(cid="11")),case(part(filename="")),
            case(part(filename="　")),case(part(filename=None)),case(cid=0),case(cid=11,filename=""),
            case(filename=""),case(filename="　"),case(filename="中"*85+"x"),case(filename="中"*85+"xx"),
            case(title="　"),case(title="😀"*80),case(title="😀"*81),
            case(filename="  fixture_file  ",title="  标题  "),
            case(fixture_token="short"),case(fixture_token="\tfixture-token-not-real"),
            case(fixture_token="fixture-token\u0085-not-real"),case(fixture_token="中"*4),
            case(fixture_token="   "+TOKEN+"  "),case(fixture_token="fixture\0token-not-real"),
            case(owner(act_reserve_create=True,no_disturbance=True,subtitle={"open":0,"allow":False,"lan":"zh"})),
            case(owner(act_reserve_create=2)),case(owner(no_disturbance=0.0)),
            case(owner(act_reserve_create="1",no_disturbance=False)),case(owner(subtitle={"open":2,"allow":True})),
            case(owner(subtitle={"open":"0","allow":True,"lan":5})),case(owner(subtitle={"allow":True})),case(owner(subtitle={"allow":False})),
            case(owner(subtitle={"open":False})),case(owner(subtitle=None,act_reserve_create=None,no_disturbance=None)),
            case(owner(archive=archive(subtitle={"allow":False,"lan":"zh"},act_reserve_create=True,no_disturbance=1)["archive"],
                       subtitle=None,act_reserve_create=None,no_disturbance=None)),
            case(part(title="",desc=3)),case(part(title=None)),case(part(title="　")),
            case(owner(archive=archive(title="")["archive"],videos=[{"cid":11,"filename":"f","title":""}])),
            case(owner(archive=archive(title={"not":"string"})["archive"],videos=[{"cid":11,"filename":"f"}])),
            dict(case(),owner='{"archive":{"aid":9,"aid":10,"title":"old","title":"new","copyright":1,"tid":21,"tag":"x","desc":"x","desc_v2":{"k":"old","k":"new"}},"videos":[{"cid":11,"filename":"f"}]}'),
            case(None),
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
            if a["status"]==200:
                assert len(a["body"]["videos"])==2 and "creation_statement" not in a["body"]
                assert "read_only" not in a["body"] and "limited_free" not in a["body"]
                assert all("unneeded" not in v for v in a["body"]["videos"])
        print("PASS",len(cases),"exact original Rust/C synthetic P2 owner edit body and refusal precedence pairs",flush=True)
        holds=[
            dict(case(),owner='{"archive":{"unknown":1.7e308}}'),
            dict(case(),owner='{"archive":{"unknown":0.12345678901234567}}'),
            dict(case(),owner='{"archive":{"unknown":'+'['*128+'0'+']'*128+'}}'),
            dict(case(),owner='not JSON'),dict(case(),owner=" "*(2*1024*1024+1)),case(filename="x"*65537),
        ]
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert all(a["status"]==501 and "body" not in a for a in actual),actual
        print("PASS",len(holds),"C-only qualified holds; no actual account/owner/media/credential/edit",flush=True)
if __name__=="__main__":main()
