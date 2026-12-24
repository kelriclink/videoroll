#!/usr/bin/env python3
"""Original typed ArchiveMeta validation + pure body mapping, synthetic only."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_archive_fixture"
SOURCE=(ROOT/"rust/src/bilibili.rs").read_text()
def extracted():
    meta=SOURCE[SOURCE.index("#[derive(Debug, Clone, Deserialize, Serialize)]\npub struct ArchiveMeta"):SOURCE.index("#[derive(Debug, Clone, Deserialize)]\nstruct Preupload")]
    video=SOURCE[SOURCE.index("#[derive(Debug, Clone)]\nstruct UploadedVideo"):SOURCE.index("#[derive(Debug, Serialize)]\nstruct PutPart")]
    body=SOURCE[SOURCE.index("fn archive_payload("):SOURCE.index("impl BilibiliClient {",SOURCE.index("fn archive_payload("))]
    return '''use serde::{Deserialize,Serialize};
use serde_json::{Value,json};
enum AppError{Invalid(String)} type AppResult<T>=Result<T,AppError>;
'''+meta+video+body+'''
fn run(v:&Value)->Value{
 let raw:Value=serde_json::from_str(v["raw"].as_str().unwrap()).unwrap();
 let meta:ArchiveMeta=match serde_json::from_value(raw) {
  Ok(m)=>m,Err(_)=>return json!({"status":400,"detail":if v["direct"]==true {"Bilibili direct metadata invalid"}else{"Bilibili metadata schema invalid"}})
 };
 if let Err(AppError::Invalid(e))=meta.validate(){return json!({"status":400,"detail":e});}
 let parts=v["parts"].as_array().unwrap().iter().map(|p|(UploadedVideo {
 filename:p["filename"].as_str().unwrap().to_owned(),cid:p["cid"].as_i64().unwrap(),upload_id:String::new()
 }, p["title"].as_str().unwrap().to_owned())).collect::<Vec<_>>();
 json!({"status":200,"body":archive_payload("synthetic-inert",&meta,&parts)})
}
fn main(){use std::io::Read;let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
let v:Value=serde_json::from_str(&s).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
def raw(v):return json.dumps(v,ensure_ascii=False,separators=(",",":"))
def good(**kw):
    v={"title":"样本","typeid":21,"tags":["fixture"],"source":"synthetic-source"};v.update(kw);return v
P1={"filename":"synthetic-1","title":"样本 P1","cid":123}
P2={"filename":"synthetic-2","title":"样本 P2","cid":456}
def case(v,direct=False,parts=None):return dict(raw=raw(v),direct=direct,parts=[P1] if parts is None else parts)
def exact(a,b):
    if type(a) is not type(b):return False
    if isinstance(a,dict):return a.keys()==b.keys() and all(exact(a[k],b[k]) for k in a)
    if isinstance(a,list):return len(a)==len(b) and all(exact(x,y) for x,y in zip(a,b))
    return a==b
def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-archive-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-bili-archive-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"),RUSTFLAGS="-A dead_code")
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-archive-oracle"
        cases=[
          case(good()),case(good(),True),case(good(),parts=[P1,P2]),case(good(),parts=[]),
          case(good(title="  raw title　",tags=[" a ","中,英","\0"],desc=" raw\0 ",cover="   ")),
          case(good(copyright=1,source="unused",cover="synthetic-cover")),
          case(good(topic_id=2**63-1,mission_id=1,human_type2=0)),case(good(topic_id=None,mission_id=None)),
          case(good(typeid=2**32-1)),case(good(title="中"*80,tags=["😀"*30]*10)),
          case(good(dynamic="d",activity_name="a",neutral_mark="n",dtime=10,desc_v2={"a":[1,1.0,2**64-1,-2**63,None]})),
          case(good(up_selection_reply=True,up_close_reply=False,up_close_danmu=True,up_close_danmaku=False)),
          case(good(up_close_danmaku=True)),case(good(up_close_danmu=False)),
          case(good(subtitle={"open":1,"lan":"zh-CN"},desc_format_id=9999,recreate=1,interactive=1,
                    act_reserve_create=1,no_disturbance=1,no_reprint=0,dolby=1,lossless_music=1,web_os=1,is_360=-1,is_only_self=1)),
          case(good(neutral_mark=None,dtime=None,desc_v2=None,interactive=None,act_reserve_create=None,
                    no_disturbance=None,no_reprint=None,dolby=None,lossless_music=None,is_only_self=None,is_360=None,human_type2=None)),
          case(good(subtitle={"open":0,"lan":"中"*10+"ab"})),
          case(good(activity_name="中"*120,dynamic="中"*2000,neutral_mark="中"*2000)),
          case(None),case([]),case({}),case({},True),
          case(good(title=None)),case(good(title=1)),case(good(desc=None)),case(good(source=None)),case(good(cover=None)),
          case(good(typeid=-1)),case(good(typeid=2**32)),case(good(typeid=1.0)),case(good(typeid="1")),
          case(good(copyright=-1)),case(good(copyright=256)),case(good(copyright=True)),case(good(copyright=None)),
          case(good(topic_id="1")),case(good(mission_id=2**63)),case(good(tags=None)),case(good(tags=["",1])),
          case(good(title="",typeid=0)),case(good(title="　\t\u0085")),case(good(title="中"*81)),
          case(good(typeid=0,tags=[])),case(good(tags=[])),case(good(tags=["x"]*11)),case(good(tags=["　"])),
          case(good(tags=["😀"*31])),case(good(copyright=3,source="")),case(good(source="　")),
          case(good(topic_id=0)),case(good(mission_id=-1)),case(good(activity_name="x"*121)),
          case(good(dynamic="x"*2001)),case(good(neutral_mark=1)),case(good(dtime=0)),case(good(dtime=1.0)),
          case(good(desc_v2="x")),case(good(subtitle={"open":1,"lan":"a","extra":0})),
          case(good(subtitle={"open":1,"lan":"中"*11})),case(good(subtitle={"open":True,"lan":"a"})),
          case(good(subtitle={"open":1})),case(good(up_close_reply=0)),case(good(desc_format_id=0)),
          case(good(recreate=0)),case(good(interactive=-1)),case(good(no_reprint=True)),case(good(web_os=4)),
          case(good(is_360=0)),case(good(human_type2=-1)),case(good(creation_statement={"id":1})),
          case(good(zz_unknown=1,aa_unknown=None)),case(good(title="",zz_unknown=1)),
        ]
        dup='{"title":"old","title":"fixture","typeid":21,"tags":["t"],"copyright":1,"desc_v2":{"x":"synthetic-stale-secret","x":"ok","nested":[{"y":"synthetic-stale-secret","y":1}]}}'
        cases.append(dict(case({}),raw=dup))
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        output=subprocess.check_output([str(CORE)],input=data)
        assert b"synthetic-stale-secret" not in output
        actual=json.loads(output)
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):assert exact(a,b),(i,cases[i],a,b)
        print("PASS",len(cases),"original Rust/C typed synthetic archive metadata and body pairs",flush=True)
        holds=[dict(case({}),raw='{"title":"x","typeid":21,"tags":["t"],"copyright":1,"desc_v2":{"x":1e0}}'),
            dict(case({}),raw='{"title":"x","typeid":21,"tags":["t"],"copyright":1,"desc_v2":{"x":0.12345678901234567}}'),
            case(good(**{"陌生":1})),case(good(),parts=[P1,P2,P2]),case(good(desc="x"*65537)),
            dict(case({}),raw=" "*(2*1024*1024+1)),dict(case({}),raw="not JSON")]
        for a in json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode())):
            assert a["status"]==501 and "body" not in a,a
        print("PASS",len(holds),"C-only conservative qualification holds; no actual submission",flush=True)
if __name__=="__main__":main()
