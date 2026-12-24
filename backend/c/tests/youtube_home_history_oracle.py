#!/usr/bin/env python3
"""Offline original Rust/C Home display-history and option projections.
Invented inert response/option markers only; no actual scans, media or URLs.
"""
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_youtube_home_history_fixture"
SRC=(ROOT/"rust/src/youtube_home_run_v1.rs").read_text()


def cut(left,right):
    a=SRC.index(left)
    return SRC[a:SRC.index(right,a)]


def extracted():
    # Extract only the public history fields; no lock/state/old settings/time.
    history=cut("    let map = [",'    sqlx::query(\n        "UPDATE app_settings')
    opts=cut("    let limit = settings","    let proxy =")
    return '''
use serde_json::{Value,json,Map};
fn history(response:Option<&Value>,failure:Option<&str>)->Value {
    let mut next=Map::new();
''' + history + '''
    Value::Object(next)
}
fn options(settings:&Value)->Value{
''' + opts + '''
    json!({"limit":limit,"long_only":long_only,"duration":duration})
}
fn run(v:&Value)->Value{
    let input:Value=serde_json::from_str(v["raw"].as_str().unwrap()).unwrap();
    let r=match v["op"].as_str().unwrap(){
      "history"=>history(if input.is_null(){None}else{Some(&input)},v["failure"].as_str()),
      "options"=>options(&input),
      _=>panic!("unqualified fixture")
    };
    json!({"status":200,"result":r})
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


def history(v,failure=None):
    return dict(op="history",raw=raw(v),failure=failure)


def options(v):
    return dict(op="options",raw=raw(v))


def main():
    with tempfile.TemporaryDirectory(prefix="vr-youtube-home-history-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text(
            '[package]\nname="vr-youtube-home-history-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-youtube-home-history-oracle"
        counts=["discovered_count","skipped_duplicates","failed_count","candidate_count","explicit_shorts_count",
                "known_duration_count","unknown_duration_count","below_min_duration_count",
                "kept_unknown_duration_count","eligible_count"]
        vals=[None,False,True,-1,0,1,20,2**63-1,2**63,2**64-1,2**64,1.0,0.0,-0.0,1.25,"1","",[],{}]
        failures=[None,"","fiction failure","\0甲","　reason　","😀"*1001]
        cases=[history({}),history(None),history([]),history("fiction"),history(False),history(17)]
        for key in counts:
            for value in vals:
                cases.append(history({key:value}))
        for value,fail in itertools.product(vals,failures):
            cases.append(history({"failed_count":value},fail))
        for val in vals+[["fiction",None,1,False,{}],list(range(257))]:
            cases.append(history({"started_pipeline_job_ids":val}))
        for i,n in enumerate([0,1,9,10,11,39,40,41,55]):
            mixed=[None,False,{},1,[],["fiction"]]*3
            for j in range(n):
                mixed += [None,f"fiction text {j}\0",42,False]
            cases.append(history({"log_lines":mixed,"sample_urls":mixed,"failed_count":i}))
        cases.extend([
            history({"log_lines":["x"*239+"😀Z","甲"*240+"乙","😀"*241,"　未裁剪　","\0甲"]}),
            history({"sample_urls":["x"*2049,"甲"*4096,"\0fiction marker","　marker　"]}),
            history({"log_lines":[""]*41,"sample_urls":[""]*11}),
            history({"log_lines":None,"sample_urls":{}}),
            history({"log_lines":["\0"*65536],"sample_urls":["x"*65536]}),
            history({"failed_count":2},"x"*999+"😀Z"),
            history({"failed_count":2},"\0"*65536),
            history({**{k:i+1 for i,k in enumerate(counts)},"started_pipeline_job_ids":[None,0,False],
                     "log_lines":["literal message"],"sample_urls":["literal sample marker"]}),
            dict(history({}),raw='{"failed_count":2,"failed_count":0,"log_lines":["old"],"log_lines":["new"]}'),
            dict(history({}),raw='{"candidate_count":-0,"eligible_count":1e0,"failed_count":1e-1}'),
            dict(history({}),raw='{"started_pipeline_job_ids":[{},null,false,1e100]}'),
            dict(history({}),raw='{"fa\\u0069led_count":1,"failed_count":2}'),
        ])
        opt_keys=["home_scan_limit","home_scan_long_videos_only","home_scan_min_duration_seconds"]
        opts_vals=vals+[99,100,101,179,180,181,86399,86400,86401,2**64-2]
        cases.extend(options(v) for v in [None,[],False,0,"fiction",{}])
        for key in opt_keys:
            for value in opts_vals:
                cases.append(options({key:value}))
        for limit,long,duration in itertools.product([None,0,1,100,101,2**64-1], [False,True,"true",1], [0,180,86400,86401]):
            cases.append(options(dict(zip(opt_keys,(limit,long,duration)))))
        cases.extend([
            dict(options({}),raw='{"home_scan_limit":-0,"home_scan_min_duration_seconds":-0}'),
            dict(options({}),raw='{"home_scan_limit":1e2,"home_scan_min_duration_seconds":1e0}'),
            dict(options({}),raw='{"home_scan_limit":1.0,"home_scan_min_duration_seconds":0.0}'),
            dict(options({}),raw='{"home_scan_limit":1,"home_scan_limit":null,"home_scan_long_videos_only":true,"home_scan_long_videos_only":false}'),
            dict(options({}),raw='{"home_scan_limit":18446744073709551616,"home_scan_min_duration_seconds":18446744073709551615}'),
            dict(options({}),raw='{"home_scan_l\\u0069mit":101}'),
        ])
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert a==b,(i,cases[i]["op"],a,b)
        print("PASS",len(cases),"actual original Rust/C synthetic Home display/options pairs")
        holds=[
            dict(history({}),raw="malformed"),dict(history({}),raw=""),
            dict(options({}),raw='{"marker":1e999}'),
            dict(options({}),raw="["*128+"0"+"]"*128),
            dict(history({}),raw=" "*(2*1024*1024+1)),
            history({"log_lines":["x"*65537]}),history({"sample_urls":["甲"*21846]}),
            history({},"x"*65537),history({},False),history({},[]),
            dict(history({}),raw='{"log_lines":["\\ud800"]}'),
        ]
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert len(actual)==len(holds)
        for a in actual:assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only synthetic input/cap holds")


if __name__=="__main__":
    main()
