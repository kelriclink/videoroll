#!/usr/bin/env python3
"""Offline original Rust/C public display row, relevance and ordered term diagnostics.
All IDs and text are invented; no model, actual catalogue, account or transport.
"""
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unicodedata

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_bili_activity_display_fixture"
SRC=(ROOT/"rust/src/bili_activity.rs").read_text()


def cut(l,r):
    a=SRC.index(l)
    return SRC[a:SRC.index(r,a)]


def extracted():
    positive=cut("fn positive_id(","fn creator_topic(")
    active=cut("#[derive(Clone,Debug)]\nstruct Candidate","fn topic_candidate(")
    relevance=cut("fn relevant_public(","fn public_client(")
    project=next(line for line in SRC.splitlines() if 'rows.push(json!({"id":id,"sid":positive_id' in line)
    terms=cut('    let title=meta.title.trim_start_matches("【熟肉/中配】")','    // Bounded concurrency')
    return '''
#![allow(dead_code)]
use serde_json::{Value,json};
use std::collections::HashSet;
''' + positive + active + relevance + '''
fn display(row:&Value,now:i64)->Value {
    let Some(id)=positive_id(&row["id"]) else {return Value::Null;};
    if active_public(row,now).is_none(){return Value::Null;}
    let mut rows=Vec::new();
''' + project + '''
    rows.pop().unwrap()
}
struct FixtureMeta {title:String,tags:Vec<String>}
fn discovery_terms(meta:&FixtureMeta)->Vec<String>{
''' + terms + '''
    terms
}
fn run(v:&Value)->Value{
    let result=match v["op"].as_str().unwrap(){
      "row"=>display(&serde_json::from_str(v["raw"].as_str().unwrap()).unwrap(),v["now"].as_i64().unwrap()),
      "relevance"=>json!(relevant_public(v["name"].as_str().unwrap(),v["subject"].as_str().unwrap())),
      "terms"=>json!(discovery_terms(&FixtureMeta{title:v["title"].as_str().unwrap().into(),
          tags:v["tags"].as_array().unwrap().iter().map(|s|s.as_str().unwrap().into()).collect()})),
      _=>panic!("unqualified fixture")
    };
    json!({"status":200,"result":result})
}
fn main(){
    use std::io::Read;
    let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
    let v:Value=serde_json::from_str(&s).unwrap();
    println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));
}
'''


def raw(v):
    return json.dumps(v,ensure_ascii=False,separators=(",",":"))


def data(**kw):
    d=dict(id=17,stime=100,etime=200,state=1,name="fiction marker",desc="  invented description  ",
           pc_url="fiction display marker A",pc_cover="fiction display marker B")
    d.update(kw)
    return d


def row(v,now=150):
    return dict(op="row",raw=raw(v),now=now)


def rel(name,subject):
    return dict(op="relevance",name=name,subject=subject)


def terms(title,tags):
    return dict(op="terms",title=title,tags=tags)


def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-activity-display-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text(
            '[package]\nname="vr-bili-activity-display-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-bili-activity-display-oracle"
        cases=[row(data(),now) for now in [-(2**63),0,99,100,150,200,201,2**63-1]]
        numbers=[None,False,True,0,-1,1,17,17.0,2**63-1,2**63,2**64-1,
                 "", "+", "-", "17", "+17", "00017", " 17", "17 ", "17\0", "１７",
                 "+000"+("0"*256)+"17", "-17", str(2**63-1),str(2**63),str(2**64)]
        for key in ("id","stime","etime","state","sid","subject_id"):
            for value in numbers:
                cases.append(row(data(**{key:value})))
        for sid,secondary in itertools.product(numbers[:12],numbers[12:]):
            cases.append(row(data(sid=sid,subject_id=secondary)))
        cases.extend([
            row(None),row([]),row("marker"),row(False),row({}),
            row(data(id=None)),row(data(name=None)),row(data(name=1)),row(data(name="")),
            row(data(name=" \u0085\u2000\u3000 ")),row(data(name="　fiction　")),
            row(data(name="甲"*100)),row(data(name="甲"*101)),
            row(data(name="😀"*100)),row(data(name="😀"*101)),
            row(data(name="fiction\0marker")),row(data(name="\0")),
            row(data(desc="字"*1199+"😀Z",pc_url="甲"*799+"\0Z",pc_cover="😀"*801)),
            row(data(desc="  "+("字"*1201)+"　",pc_url=None,pc_cover=False)),
            row(data(desc=1,pc_url=[],pc_cover={})),
            row(data(name=" \u0085\u2000marker\u3000 ",desc="\u0085desc\u2000",pc_url="\u2007A\u202F")),
            row(data(stime=200,etime=200),200),row(data(stime=201,etime=200),200),
            dict(row(data()),raw='{"id":17,"id":18,"state":1,"stime":100,"etime":200,"name":"old","name":"new"}'),
            dict(row(data()),raw='{"id":17,"id":null,"state":1,"stime":100,"etime":200,"name":"new"}'),
            dict(row(data()),raw='{"id":17,"state":1,"stime":100,"etime":200,"name":"old","n\\u0061me":"new"}'),
        ])
        cases.extend(rel(a,b) for a,b in [
            ("",""),("video","video"),("ViDeO","ViDeO"),("BILIBILI","bilibili"),
            ("new","new"),("ab","ab"),("abc","XABCx"),("123","123"),
            ("123a","123a"),("abc","ab c"),("abc-def","def"),("with-abc","abc"),
            ("魔兽世界谁是恰饭王","魔兽世界新版本"),("有奖活动","游戏视频 有奖活动"),
            ("有奖活动新","活动新"),("活动投稿","活动投稿"),("活动投稿甲","稿甲"),
            ("参与活动甲乙","动甲乙"),("创作激励甲","创作激励"),("ABC甲","abc甲"),
            ("甲12","甲12"),("12甲","12甲"),("甲1","甲1"),("甲乙丙丁戊己","丙丁戊己"),
            ("甲乙丙丁戊己","甲乙"),("A甲BC","甲bc"),("ABC甲","abc"),
            ("abc\0def","def"),("abc\0def","ABC"),("ＡＢＣabc","abc"),
            ("ＡＢＣ","ＡＢＣ"),("abc。def","DEF"),("甲乙丙，丁戊己","丁戊己"),
            ("KEY","key"),("KEY","Key"),("İxabc","xabc"),("İabc","abc"),
            ("ΑΣabc","abc"),("abcΑΣ","abcας"),("abc\u0307def","def"),
            ("abc\u0085def","def"),("甲乙\u3000丙丁戊","丙丁戊"),
        ])
        # Exercise every assigned scalar in the bounded casing alphabet as a
        # split/token/whole-lowercase specimen; not a Unicode-wide parity claim.
        scalars=set(range(128))|set(range(0x4e00,0xa000))|set(range(0x3000,0x3040))|set(range(0xff01,0xff66))
        scalars.update([0x85,0xa0,0x1680,*range(0x2000,0x200b),0x2028,0x2029,0x202f,0x205f,
                        0x0130,0x0307,0x212a,0x0391,0x03b1,0x03a3,0x03c3,0x03c2])
        casing_cases=[rel("A"+chr(cp)+"bc","prefixa"+chr(cp)+"BCsuffix") for cp in sorted(scalars)
                      if unicodedata.category(chr(cp))!="Cn"]
        markers=["【熟肉/中配】","【熟肉&中配】","【熟肉】","【中配】"]
        for order in itertools.permutations(markers):
            cases.append(terms("".join(order)+"title",["x","x","y","z","w"]))
        cases.extend([
            terms("",[]),
            terms("title",["title","title","title","later"]),
            terms("title",["TITLE","title","A","B","C"]),
            terms(" VideoRoll ",["VIDEOROLL","视频分享","  ", "a","a","b","c","d"]),
            terms("视频分享",["video分享","视频分享","A","B","C"]),
            terms("　【熟肉】title",["x"]),terms("【熟肉】 【中配】title",[]),
            terms("【熟肉】"*8+"【中配】"*8+"title",[]),
            terms("【熟肉】"+"【熟肉/中配】"+"title",[]),
            terms("a"*25+"b",["a"*80+"B","a"*80+"C","x","y","z"]),
            terms("😀"*26,["甲"*81,"甲"*80+"乙","x","y"]),
            terms("　 甲\0乙 　",["甲\0乙","A\0B","a\0b"]),
            terms("x",["x"]*4096),
        ])
        def differential(group):
            blob=raw(group).encode()
            expected=json.loads(subprocess.check_output([str(rust)],input=blob))
            actual=json.loads(subprocess.check_output([str(CORE)],input=blob))
            assert len(actual)==len(expected)==len(group)
            for i,(a,b) in enumerate(zip(actual,expected)):
                assert a==b,(i,group[i],a,b)
        differential(cases)
        differential(casing_cases)
        print("PASS",len(cases),"actual original Rust/C synthetic display/relevance/terms cases")
        print("PASS",len(casing_cases),"qualified casing alphabet scalar probes")
        holds=[
            dict(row(data()),raw="malformed"),dict(row(data()),raw=""),
            dict(row(data()),raw="["*128+"0"+"]"*128),
            dict(row(data()),raw='{"id":1e999}'),row(data(name="x"*65537)),
            row(data(pc_url="x"*65537)),row(data(),now=2**63),
            rel("💡abc","abc"),rel("éabc","abc"),rel("abc","éabc"),rel("x"*4097,"x"),
            rel("abc","x"*65537),dict(rel("a","b"),name=None),
            terms("x"*65537,[]),terms("x",["x"*65537]),terms("x",["x"]*4097),
            terms("x",[None]),dict(terms("x",[]),title=None),
        ]
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert len(actual)==len(holds)
        for a in actual:assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only synthetic input/casing qualification holds")


if __name__=="__main__":
    main()
