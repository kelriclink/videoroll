#!/usr/bin/env python3
"""Compile original pure creator verification, keyword and mapping functions.
Synthetic rows only. A fixture result is not account enrollment or eligibility.
No actual creator query, provider, publication, DB, credential or network.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_activity_fixture"
SOURCE=(ROOT/"rust/src/bili_activity.rs").read_text()

def extracted():
    verify=SOURCE[SOURCE.index("fn positive_id("):SOURCE.index("pub async fn verify_remote(")]
    mapping=SOURCE[SOURCE.index("fn activity_name_key("):SOURCE.index("async fn creator_index(")]
    return '''use serde_json::{Value,json};use std::collections::BTreeMap;
enum AppError{Invalid(String),Unavailable(String),Conflict(String)} type AppResult<T>=Result<T,AppError>;
struct ArchiveMeta{topic_id:Option<i64>,mission_id:Option<i64>,copyright:u8,title:String,tags:Vec<String>,extra:serde_json::Map<String,Value>}
'''+verify+mapping+'''
fn encode<T>(r:AppResult<T>,convert:impl FnOnce(T)->Value)->Value{
    match r {Ok(v)=>convert(v),
        Err(AppError::Invalid(s))=>json!({"status":400,"detail":s}),
        Err(AppError::Unavailable(s))=>json!({"status":502,"detail":s}),
        Err(AppError::Conflict(s))=>json!({"status":409,"detail":s})}
}
fn run(v:&Value)->Value{
    let op=v["op"].as_str().unwrap_or("");
    if op=="mapping"{
        let raw:Value=serde_json::from_str(v["rows"].as_str().unwrap()).unwrap();
        let rows=mapping_rows(v["name"].as_str().unwrap(),raw.as_array().unwrap());
        return json!({"status":200,"mapping":{"status":mapping_status(&rows,v["public_rules"].as_str().unwrap()),"rows":rows}});
    }
    let mut extra=serde_json::Map::new();extra.insert("activity_name".into(),v["activity_name"].clone());
    let m=ArchiveMeta{topic_id:v["topic"].as_i64(),mission_id:v["mission"].as_i64(),
        copyright:v["copyright"].as_u64().unwrap_or(2) as u8,
        title:v["title"].as_str().unwrap_or("").to_owned(),
        tags:serde_json::from_value(v["tags"].clone()).unwrap_or_default(),extra};
    if op=="keyword"{return encode(keyword(&m),|k|json!({"status":200,"keyword":k}));}
    // The no-topic verifier branch must not inspect an unused row input.
    let raw=if m.topic_id.is_none(){Value::Null}else{v["rows"].as_str().map(|s|serde_json::from_str(s).unwrap()).unwrap_or(Value::Null)};
    encode(verify_creator_result(&m,&raw),|_|json!({"status":200}))
}
fn main(){use std::io::Read;let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();
let v:Value=serde_json::from_str(&raw).unwrap();println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));}
'''
def raw(v):return json.dumps(v,ensure_ascii=False)
def verify(rows=None,topic=301,mission=901,copyright=2):
    return dict(op="verify",topic=topic,mission=mission,copyright=copyright,rows=raw(rows))
def keyword(name=None,tags=(),title="title"):
    return dict(op="keyword",activity_name=name,tags=list(tags),title=title)
def mapping(rows,name="魔兽活动",public_rules=""):
    return dict(op="mapping",name=name,rows=raw(rows),public_rules=public_rules)
def row(**extra):
    r={"topic_id":301,"mission_id":901,"topic_name":"魔兽活动","act_protocol":"所有作品均允许转载，可参与活动投稿。"}
    r.update(extra);return r
def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-activity-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text('[package]\nname="vr-bili-activity-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-activity-oracle"
        cases=[
            verify([row()]),verify([row(mission_id=902)]),verify([row(topic_id=901)]),
            verify([row(),row()]),verify([row(topic_name="　")]),verify([row(act_protocol="")]),
            verify([row(act_protocol="魔兽活动")]),verify([row(act_protocol="仅限原创，允许转载")]),
            verify([row(act_protocol="需要报名审核，允许转载")]),verify([row(act_protocol="面向所有创作者")]),
            verify([row(act_protocol="面向所有创作者")],copyright=1),
            verify([row(act_protocol="需要报名审核")],copyright=1),
            verify([row(act_protocol="允许转载")]),verify([row(act_protocol="转载可参加")]),
            verify([row(act_protocol="转载作品可以参与")]),verify([row(act_protocol="转载可参与")]),
            verify([row(act_protocol="",activity_description="允许转载",activity_text="  说明  ",description="补充")]),
            verify([row(act_protocol="允许转载",activity_description="禁止搬运")]),
            verify([row(mission_id=None,act_protocol="禁止转载")],mission=None),
            verify([row(act_protocol="禁止转载")],mission=None),verify([],mission=None),
            verify(None,topic=None,mission=None),verify(None,topic=None,mission=901),
            dict(verify(None,topic=None,mission=None),rows="not JSON"),
            dict(verify(None,topic=None,mission=901),rows="not JSON"),
            verify(None),verify({"data":[row()]}),verify([None,False,{},row()]),
            verify([row()]+[{}]*99),verify([row()]+[{}]*100),
            verify([row(topic_id="+00301",mission_id="000901")]),
            verify([row(topic_id=" 301",id=301)]),verify([row(topic_id=301.0,id=301)]),
            verify([row(topic_id=None,id=301)]),verify([dict(id=301,mission_id=901,name="魔兽活动",description="允许转载")]),
            verify([row(topic_name=None,name="魔兽活动")]),verify([row(mission_id="901 ")]),
            verify([row(topic_id=2**64-1)]),verify([row(topic_id="9223372036854775808")]),
            dict(verify(),rows='[{"topic_id":999,"topic_id":301,"mission_id":"901","topic_name":"魔兽活动","act_protocol":"允许转载"}]'),
            keyword("  活动名称　",["ignored"],"ignored"),keyword(None,["视频分享","videoroll","  技术  "],"title"),
            keyword("　",["VideoRoll"],"title"),keyword(None,["","good"],"title"),
            keyword(None,["  "],"title"),keyword(None,["视频分享","videoroll"],"　原标题　"),
            keyword("😀"*120),keyword("😀"*121),keyword(None,[],""),keyword(None,["  视频分享  "],"title"),
            keyword("x\0y"),keyword(1,["tag"],"title"),
            mapping([row()]),mapping([row(topic_name="不匹配")]),mapping([row(mission_id=None)]),
            mapping([row(),row(mission_id=902)]),mapping([row(),row(topic_id=300,mission_id=None)]),
            mapping([row(act_protocol="面向所有作者参与活动")]),mapping([row(act_protocol="允许转载")]),
            mapping([row(act_protocol="允许转载，适用于所有创作者")],public_rules="仅限原创"),
            mapping([row(act_protocol="允许转载，适用于所有创作者")],public_rules=""),
            mapping([row(act_protocol="魔兽活动")]),mapping([row(act_protocol="仅收原创，允许转载")]),
            mapping([row(topic_name=" Ａ：魔兽（ 活动 ）！． ",act_protocol="允许转载，适用所有作者")],name="Ａ:魔兽(活动)!."),
            mapping([row(topic_name="ΟΣ",act_protocol="允许转载，适用所有作者")],name="οσ"),
            mapping([row(topic_name="ΟΣ",act_protocol="允许转载，适用所有作者")],name="ος"),
            mapping([row(topic_name="İ",act_protocol="允许转载，适用所有作者")],name="i̇"),
            mapping([row(topic_name="A",act_protocol="允许转载，适用所有作者")],name="a",public_rules="报名成功"),
            mapping([row(topic_id=3,mission_id=8),row(topic_id=2,mission_id=9),row(topic_id=2,mission_id=None)]),
            mapping([row(act_protocol="允许转载，适用所有作者"),row(act_protocol="允许转载"),row(act_protocol="附加说明")]),
            mapping([row(act_protocol="x"*12000),row(act_protocol="y")]),
            mapping([row(act_protocol="x"*12001)]),
            mapping([row(topic_id=None,id=301)]),mapping([row()],name="　"),
            mapping([row(topic_id="+00301",mission_id="000901")]),
            mapping([row(mission_id=None),row(mission_id=None)]),
        ]
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):assert a==b,(i,a,b)
        print("PASS",len(cases),"exact original Rust/C synthetic activity verifier, keyword and creator mapping pairs",flush=True)
        holds=[
            dict(verify(),rows='[{"topic_id":301,"mission_id":901,"topic_name":"x","act_protocol":"允许转载","ignored":1.7e308}]'),
            dict(verify(),rows='[{"topic_id":301,"ignored":'+'['*128+'0'+']'*128+'}]'),
            dict(mapping([]),rows='not JSON'),dict(verify(),rows=" "*(1024*1024+1)),
            mapping([{}]*1001),
        ]
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert all(a["status"]==501 for a in actual),actual
        print("PASS",len(holds),"C-only bounds, no real creator verification or publication",flush=True)
if __name__=="__main__":main()
