#!/usr/bin/env python3
"""Offline pure original batch/task aggregate labels on invented marker states.
No actual account/receipt/SQL, transition, action, cleanup or publication.
"""
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_publish_batch_aggregate_fixture"
SRC=(ROOT/"rust/src/bilibili_batch_reconcile_v1.rs").read_text()


def extracted():
    start=SRC.index("#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub(crate) enum State")
    end=SRC.index("/// Only call after the original",start)
    core=SRC[start:end]
    return '''
use serde_json::{Value,json};
use std::collections::HashMap;
''' + core + '''
fn run(v:&Value)->Value{
    let input:Value=serde_json::from_str(v["raw"].as_str().unwrap()).unwrap();
    let result=if v["op"]=="batch"{
        let targets:Vec<String>=serde_json::from_value(input["targets"].clone()).unwrap();
        let latest:HashMap<String,String>=serde_json::from_value(input["latest"].clone()).unwrap();
        json!(evaluate(&targets,&latest,&input["outcomes"]).name())
    }else{
        let states=input.as_array().unwrap().iter().map(|s|match s.as_str().unwrap(){
            "active"=>State::Active,"succeeded"=>State::Succeeded,
            "partial_failed"=>State::PartialFailed,"failed"=>State::Failed,
            _=>panic!("unqualified synthetic label")
        }).collect::<Vec<_>>();
        let (status,code,message)=task_state(&states);
        json!({"status":status,"error_code":code,"error_message":message})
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


def batch(targets,latest,outcomes):
    return dict(op="batch",raw=raw(dict(targets=targets,latest=latest,outcomes=outcomes)))


def task(states):
    return dict(op="task",raw=raw(states))


def main():
    with tempfile.TemporaryDirectory(prefix="vr-publish-batch-aggregate-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text(
            '[package]\nname="vr-publish-batch-aggregate-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-publish-batch-aggregate-oracle"
        states=[None,"published","submitted","failed","unknown","","draft","active","published\0","Published"]
        keys=["fixture-a","fixture-b"]
        # All combinations of latest/fallback status precedence for two markers.
        cases=[]
        for a,b,c,d in itertools.product(states,repeat=4):
            latest={k:s for k,s in zip(keys,(a,b)) if s is not None}
            outcomes={k:{"state":s} for k,s in zip(keys,(c,d)) if s is not None}
            cases.append(batch(keys,latest,outcomes))
        for outcome in [None,False,0,"published",[],{},{"state":"published"},
                        {"state":None},{"state":False},{"state":[]},{"state":1},
                        {"state":"published"},{"state":"unknown"},{"state":"submitted"}]:
            cases.append(batch(["fixture"],{},{"fixture":outcome}))
            cases.append(batch(["fixture"],{"fixture":""},{"fixture":outcome}))
        cases.extend([
            batch([],{},None),batch([],{"fixture":"failed"},{}),
            batch(["fixture"],{},None),batch(["fixture"],{},False),
            batch(["fixture"],{},["published"]),batch(["fixture"],{},"published"),
            batch([""],{"":"published"},{}),
            batch(["fixture\0marker"],{"fixture":"published"},{"fixture\0marker":{"state":"failed"}}),
            batch(["fixture\0marker"],{"fixture\0marker":"submitted"},{"fixture":{"state":"failed"}}),
            batch(["甲\0乙"],{},{"甲\0乙":{"state":"published"}}),
            batch(["甲"],{},{"甲\0":{"state":"published"}}),
            batch(["é","e\u0301"],{"é":"published","e\u0301":"failed"},{}),
            batch(["fake","fake"],{"fake":"published"},{}),
            batch(["fake","fake"],{},{"fake":{"state":"failed"}}),
            batch(["x"*65536],{"x"*65536:"published"},{}),
            batch([f"fiction-{i}" for i in range(64)],{f"fiction-{i}":"published" for i in range(64)},{}),
            batch(["target"],{**{f"extra-{i}":"unknown" for i in range(255)},"target":"submitted"},{}),
            dict(batch([],{},{}),raw='{"targets":["x"],"latest":{"x":"failed","x":"published"},"outcomes":{"x":{"state":"failed"}}}'),
            dict(batch([],{},{}),raw='{"targets":["x"],"latest":{"x":1,"x":"published"},"outcomes":null}'),
            dict(batch([],{},{}),raw='{"targets":["x"],"latest":{},"outcomes":{"x":{"state":"failed","state":"published"}}}'),
            dict(batch([],{},{}),raw='{"targets":["x"],"latest":{},"outcomes":{"x":{"state":"failed"},"x":{"state":"published"}}}'),
            dict(batch([],{},{}),raw='{"targets":["x"],"latest":{"\\u0078":"submitted"},"outcomes":{}}'),
            dict(batch([],{},{}),raw='{"targets":["x"],"latest":{},"outcomes":{}}'),
            dict(batch([],{},{}),raw='{"targets":["x"],"latest":{}}'),
        ])
        labels=["active","succeeded","partial_failed","failed"]
        task_cases=[task(s) for n in range(7) for s in itertools.product(labels,repeat=n)]
        task_cases.extend([task(["succeeded"]*4096),task(["succeeded"]*4095+["active"]),
                           task(["failed"]*4095+["partial_failed"])])
        def diff(group):
            blob=raw(group).encode()
            expected=json.loads(subprocess.check_output([str(rust)],input=blob))
            actual=json.loads(subprocess.check_output([str(CORE)],input=blob))
            assert len(actual)==len(expected)==len(group)
            for i,(a,b) in enumerate(zip(actual,expected)):
                assert a==b,(i,group[i],a,b)
        diff(cases);diff(task_cases)
        print("PASS",len(cases),"actual original Rust/C synthetic batch label pairs")
        print("PASS",len(task_cases),"actual original Rust/C hypothetical task display pairs")
        holds=[
            dict(batch([],{},{}),raw="malformed"),dict(batch([],{},{}),raw=""),
            dict(batch([],{},{}),raw="["*128+"0"+"]"*128),
            dict(batch([],{},{}),raw=" "*(2*1024*1024+1)),
            batch(None,{},{}),batch([None],{},{}),batch(["fixture"]*65,{},{}),
            batch(["x"*65537],{},{}),batch(["fixture"],None,{}),
            batch(["fixture"],{"fixture":None},{}),batch(["fixture"],{"fixture":False},{}),
            batch(["fixture"],{"x"*65537:"published"},{}),
            batch(["fixture"],{"fixture":"x"*65537},{}),
            batch(["fixture"],{f"fiction-{i}":"failed" for i in range(257)},{}),
            task({}),task([None]),task(["pending"]),task(["active\0"]),task(["failed"]*4097),
        ]
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert len(actual)==len(holds)
        for a in actual:assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only synthetic shape/bounds holds")


if __name__=="__main__":
    main()
