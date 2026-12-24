#!/usr/bin/env python3
"""Offline original workdir numeric display overlay on invented observations.
No actual path, workdir/entry metadata, checks, eligibility, deletion or operation.
"""
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_workdir_report_fixture"
SRC=(ROOT/"rust/src/maintenance_workdir_v1.rs").read_text()


def cut(left,right):
    a=SRC.index(left)
    return SRC[a:SRC.index(right,a)]


def extracted():
    success=cut("                deleted_dirs += 1;","            }\n            Err(err) if err.kind() == io::ErrorKind::NotFound")
    overlay=cut("    let result = after\n","}\nasync fn post_cleanup")
    return '''
#![allow(dead_code)]
use serde_json::{Value,json};
#[derive(Debug)]
enum AppError {Unavailable(String)}
fn display(v:&Value)->Result<Value,AppError>{
    let mut deleted_dirs=0usize;
    let mut deleted_bytes=0u64;
    let mut deleted_paths=Vec::<String>::new();
    let errors:Vec<String>=serde_json::from_value(v["errors"].clone()).unwrap();
    for entry in v["observations"].as_array().unwrap(){
        // Synthetic marker only; never a real path or IO operation.
        let path=entry["marker"].as_str().unwrap();
''' + success + '''
    }
    // The qualified projection retains four hypothetical after counters;
    // stale synthetic outcome fields demonstrate exact replacement.
    let a=&v["after"];
    let mut after=json!({"scanned_dirs":a["scanned_dirs"],"reclaimable_dirs":a["reclaimable_dirs"],
        "total_bytes":a["total_bytes"],"reclaimable_bytes":a["reclaimable_bytes"],
        "deleted_dirs":999,"deleted_bytes":999,
        "deleted_paths":["old synthetic marker"],"errors":["old synthetic diagnostic"]});
''' + overlay + '''
}
fn main(){
    use std::io::Read;
    let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
    let v:Value=serde_json::from_str(&s).unwrap();
    println!("{}",json!(v.as_array().unwrap().iter().map(|r|{
        let input:Value=serde_json::from_str(r.as_str().unwrap()).unwrap();
        json!({"status":200,"result":display(&input).unwrap()})
    }).collect::<Vec<_>>()));
}
'''


def raw(v):
    return json.dumps(v,ensure_ascii=False,separators=(",",":"))


AFTER=["scanned_dirs","reclaimable_dirs","total_bytes","reclaimable_bytes"]
U64=2**64-1


def after(**kw):
    d=dict(scanned_dirs=17,reclaimable_dirs=5,total_bytes=123,reclaimable_bytes=45)
    d.update(kw)
    return d


def obs(marker="fiction-marker",size=0):
    return dict(marker=marker,size_bytes=size)


def fixture(a=None,observations=(),errors=()):
    return raw(dict(after=after() if a is None else a,observations=list(observations),errors=list(errors)))


def main():
    with tempfile.TemporaryDirectory(prefix="vr-workdir-report-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text(
            '[package]\nname="vr-workdir-report-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-workdir-report-oracle"
        values=(0,1,2,2**63,U64-1,U64)
        cases=[fixture(),fixture(after(**{k:0 for k in AFTER})),fixture(observations=[obs()]),
               fixture(errors=["fiction diagnostic","", "　标记　","\0甲"])]
        for key in AFTER:
            for v in values:
                cases.append(fixture(after(**{key:v}),[obs("fixture-a",v)],["inert marker error"]))
        # Every triple of byte observations, with independent after counts.
        for a,b,c in itertools.product(values,repeat=3):
            cases.append(fixture(after(total_bytes=c,reclaimable_bytes=b),
                [obs("same marker",a),obs("fiction\0标记",b),obs("same marker",c)],
                ["marker diagnostic","marker diagnostic","\0"]))
        for n in (0,1,2,25,49,50):
            for m in (0,1,2,50,1024):
                cases.append(fixture(after(scanned_dirs=n,reclaimable_dirs=m),
                    [obs(f"fiction-marker-{i}",U64 if i==0 else i) for i in range(n)],
                    [f"inert diagnostic {j}" for j in range(m)]))
        cases.extend([
            fixture(after(scanned_dirs=U64,reclaimable_dirs=U64,total_bytes=U64,reclaimable_bytes=U64),
                    [obs("fiction marker",U64),obs("fiction marker",1)],["fiction"]),
            fixture(observations=[obs("同一标记",0),obs("同一标记",0),obs("é",1),obs("e\u0301",2)]),
            fixture(observations=[obs("😀"*16384,U64)]),
            fixture(observations=[obs("x"*65536,1)],errors=["\0"*65536]),
            fixture(errors=["　", "", "\n", "fiction\0marker"]),
        ])
        blob=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=blob))
        actual=json.loads(subprocess.check_output([str(CORE)],input=blob))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert a==b,(i,a,b)
        print("PASS",len(cases),"actual original Rust/C hypothetical workdir numeric overlay pairs")
        holds=[
            "malformed","",raw({}),raw({"after":after(),"observations":[],"errors":[],"extra":1}),
            raw({"after":after(),"observations":None,"errors":[]}),
            raw({"after":after(),"observations":[],"errors":None}),
            fixture(observations=[obs()]*51),fixture(errors=["fiction"]*1025),
            fixture(observations=[obs("",1)]),fixture(observations=[obs(None,1)]),
            fixture(observations=[obs("x"*65537,1)]),fixture(errors=["x"*65537]),
            fixture(observations=[obs("fiction",U64+1)]),fixture(observations=[obs("fiction",-1)]),
            fixture(observations=[obs("fiction",1.0)]),fixture(observations=[obs("fiction","1")]),
            fixture(observations=[obs("fiction",None)]),fixture(errors=[False]),
            fixture(observations=[{"marker":"fiction","size_bytes":1,"extra":0}]),
            fixture(after(extra=1)),fixture({}),
            fixture(observations=[obs()]).replace('"size_bytes":0','"size_bytes":-0',1),
            fixture(observations=[obs()]).replace('"size_bytes":0','"size_bytes":1e0',1),
            fixture(observations=[obs()]).replace('"size_bytes":0','"size_bytes":0,"size_bytes":1',1),
        ]
        for key in AFTER:
            for v in (-1,U64+1,True,"1",1.0,None):
                holds.append(fixture(after(**{key:v})))
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert len(actual)==len(holds)
        for a in actual:assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only synthetic numeric/shape/bounds holds")


if __name__=="__main__":
    main()
