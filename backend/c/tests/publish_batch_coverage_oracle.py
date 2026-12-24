#!/usr/bin/env python3
"""Original ordered marker coverage loop, synthetic display only.
No actual lookup/account/receipt/state update/retention/retry/cleanup.
"""
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_publish_batch_coverage_fixture"
SRC=(ROOT/"rust/src/bilibili_batch_reconcile_v1.rs").read_text()


def cut(left,right,start=0):
    a=SRC.index(left,start)
    return SRC[a:SRC.index(right,a)]


def extracted():
    states=cut("#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub(crate) enum State","fn evaluate(")
    at=SRC.index("pub(crate) async fn current_batches(")
    # The caller supplies already projected, distinct fictional lists, never
    # actual target fields or DB rows. Preserve the reached original loop and
    # state match; output only synthetic ordinal and normalized label.
    loop=cut("        let mut is_current = false;","            currents.push((",at)
    loop=loop.replace('let status: String = item.try_get("state")?;',
                      'let status: String = item["state"].as_str().unwrap().into();')
    assert 'try_get' not in loop
    return '''
use serde_json::{Value,json};
use std::collections::HashSet;
''' + states + '''
fn display(batches:&Value)->Value{
    let mut seen=HashSet::new();
    let mut currents=Vec::new();
    for (ordinal,item) in batches.as_array().unwrap().iter().enumerate(){
        let expected=&item["markers"];
        if expected.as_array().is_some_and(|items|items.is_empty()){continue;}
        let listed:Vec<String>=serde_json::from_value(expected.clone()).unwrap();
''' + loop + '''
            currents.push(json!({"ordinal":ordinal,"label":state.name()}));
        }
    }
    json!(currents)
}
fn main(){
    use std::io::Read;
    let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
    let v:Value=serde_json::from_str(&s).unwrap();
    println!("{}",json!(v.as_array().unwrap().iter().map(|r|{
        let rows:Value=serde_json::from_str(r.as_str().unwrap()).unwrap();
        json!({"status":200,"result":display(&rows)})
    }).collect::<Vec<_>>()));
}
'''


def raw(v):
    return json.dumps(v,ensure_ascii=False,separators=(",",":"))


def row(markers,state="succeeded"):
    return dict(markers=markers,state=state)


def main():
    with tempfile.TemporaryDirectory(prefix="vr-publish-batch-coverage-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text(
            '[package]\nname="vr-publish-batch-coverage-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-publish-batch-coverage-oracle"
        cases=[]
        markers=["fiction-a","fiction-b","fiction-c"]
        subsets=[[k for j,k in enumerate(markers) if mask&(1<<j)] for mask in range(8)]
        labels=["succeeded","partial_failed","failed","active","unknown","","Succeeded","active\0"]
        # Exhaust every four-row overlap pattern, varying the display labels.
        for i,seq in enumerate(itertools.product(subsets,repeat=4)):
            cases.append(raw([row(m,labels[(i+j)%len(labels)]) for j,m in enumerate(seq)]))
        for a,b,c in itertools.product(labels,repeat=3):
            cases.append(raw([row(["fiction-a"],a),row(["fiction-b","fiction-a"],b),
                              row(["fiction-c","fiction-b"],c)]))
        # Marking all members (not just first new) is essential in these cases.
        cases.extend(raw(x) for x in [
            [],[row([])], [row([],None),{"markers":[]},row(["fiction-a"])],
            [row(["a","b"]),row(["b","a"],"failed")],
            [row(["a"]),row(["b","c"]),row(["c","d"]),row(["b","d"],"failed")],
            [row(["a"]),row(["a","b"]),row(["b","c"]),row(["c","d"]),row(["d"],"failed")],
            [row(["a","b"]),row(["c","a","d"]),row(["d","c"],"failed")],
            [row(["a"]),row(["a"],None),{"markers":["a"]},row(["b"],"failed")],
            [row(["a"],"failed"),row(["b"],"succeeded"),row(["a","c"],"partial_failed")],
            [row(["marker\0x"]),row(["marker"],"failed"),row(["marker\0x"],"partial_failed")],
            [row(["甲\0乙","é"]),row(["甲\0","e\u0301"]),row(["甲\0乙","e\u0301"],"failed")],
            [row(["x"*65536]),row(["x"*65536],"failed")],
            [row(["x"*65536]),row(["x"*65535+"y"],"partial_failed")],
            [row([f"fiction-{j}" for j in range(64)]),row([f"fiction-{j}" for j in range(64)],"failed")],
            [row(["same"])]*512,
            [row([f"fiction-{i}-{j}" for j in range(64)], labels[i%len(labels)]) for i in range(512)],
        ])
        cases.extend([
            '[{"markers":["old"],"markers":["new"],"state":"failed","state":"succeeded"},{"markers":["new"],"state":"failed"}]',
            '[{"mar\\u006bers":["fiction"],"state":"failed"},{"markers":["fiction"],"state":"active"}]',
        ])
        data=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=data))
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert a==b,(i,a,b)
        print("PASS",len(cases),"actual original Rust/C hypothetical ordered coverage display pairs")
        holds=[
            "malformed","",raw({}),raw([None]),raw([row(None)]),raw([row([None])]),
            raw([row([""])]),raw([row(["x"*65537])]),raw([row(["duplicate","duplicate"])]),
            raw([row([f"fiction-{i}" for i in range(65)])]),raw([row(["x"],None)]),
            raw([row(["x"],"x"*65537)]),raw([row(["x"])]*513),
            "["*128+"0"+"]"*128," "*(2*1024*1024+1),
        ]
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert len(actual)==len(holds)
        for a in actual:assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only synthetic shape/bounds holds")


if __name__=="__main__":
    main()
