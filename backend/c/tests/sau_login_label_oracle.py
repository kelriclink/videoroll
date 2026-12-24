#!/usr/bin/env python3
"""Exact original post-observation label match, hypothetical only.
No account, secret, process, browser, actual check or result persistence.
"""
import itertools
import json
import os
import re
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_sau_login_label_fixture"
SRC=(ROOT/"rust/src/sau_login_native_v1.rs").read_text()


def extracted():
    a=SRC.index("    let outcome = loop {")
    b=SRC.index("\n    };",a)
    # Extract only fixed label literals; never compile or execute the loop.
    pairs=re.findall(r'break\s*\(\s*"([^"]+)",\s*"([^"]+)"\s*\)',SRC[a:b])
    kinds=["observed_timeout","observed_canceled","observed_state_unavailable","observed_ok","observed_nonzero","observed_wait_error"]
    assert len(pairs)==len(kinds)
    # Fence original source order, including the original success branch.
    assert [list(p) for p in pairs]==[["failed","login timed out"],["canceled","login canceled"],["failed","login state unavailable"],["succeeded","login succeeded and account was saved"],["failed","SAU login failed"],["failed","SAU login process failed"]]
    arms="\n".join(f'{json.dumps(k)}=>({json.dumps(s)},{json.dumps(m)}),' for k,(s,m) in zip(kinds,pairs))
    a=SRC.index('    if outcome.0 == "succeeded" {',b)
    b=SRC.index("\n}\nasync fn finish(",a)
    block=SRC[a:b].replace("refreshed(&file.0)","secondary").replace("Ok(secret)","Ok(marker)").replace("Some(secret)","Some(marker)")
    return '''
use serde_json::{Value,json};
fn display(kind:&str,secondary:Result<(),()>)->(&'static str,&'static str,Option<()>){
    let outcome=match kind {
''' + arms + '''
        _=>panic!("unqualified fictional observation")
    };
''' + block + '''
}
fn run(v:&Value)->Value {
    let secondary=if v["secondary_ok"].as_bool().unwrap(){Ok(())}else{Err(())};
    let (status,message,_)=display(v["observation"].as_str().unwrap(),secondary);
    json!({"status":200,"result":{"status":status,"message":message,"hypothetical":true}})
}
fn main(){
    use std::io::Read;
    let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
    let v:Value=serde_json::from_str(&s).unwrap();
    println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));
}
'''


def raw(v):
    return json.dumps(v,ensure_ascii=False,separators=(",",":")).encode()


def obs(kind,secondary):
    return dict(observation=kind,secondary_ok=secondary)


def main():
    with tempfile.TemporaryDirectory(prefix="vr-sau-login-label-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text(
            '[package]\nname="vr-sau-login-label-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-sau-login-label-oracle"
        kinds=["observed_timeout","observed_canceled","observed_state_unavailable","observed_ok","observed_nonzero","observed_wait_error"]
        cases=[obs(k,b) for k,b in itertools.product(kinds,(False,True))]
        blob=raw(cases)
        expected=json.loads(subprocess.check_output([str(rust)],input=blob))
        actual=json.loads(subprocess.check_output([str(CORE)],input=blob))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert a==b,(i,cases[i],a,b)
        print("PASS",len(cases),"actual original Rust/C fictional post-observation label pairs")
        holds=[None,{},[],False,1,"observed_ok",dict(observation="observed_ok"),
               dict(secondary_ok=True),obs("observed_ok",None),obs("observed_ok","true"),
               obs("observed_ok",1),obs("observed_ok",[]),obs("observed_ok",{}),
               obs("observed_ok\0",True),obs("OBSERVED_OK",True),obs("observed_raise",True),
               obs("observed_timeout ",False),obs(False,True),obs(None,False),
               dict(obs("observed_ok",True),extra=True)]
        data=raw(holds)
        # Duplicate keys fail the strictly typed synthetic envelope as well.
        data=data[:-1]+b',{"observation":"observed_ok","observation":"observed_nonzero"},{"secondary_ok":true,"secondary_ok":false}]'
        actual=json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual)==len(holds)+2
        for a in actual:assert a["status"]==501 and "result" not in a,a
        print("PASS",len(actual),"C-only synthetic label/shape holds")


if __name__=="__main__":
    main()
