#!/usr/bin/env python3
"""Offline extracted original terminal numeric report arithmetic.
All supplied quantities are hypothetical; no real tasks/files/receipts or cleanup.
"""
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CORE=ROOT/"backend/c/.deps/cmake-debug/vr_terminal_report_fixture"
SRC=(ROOT/"rust/src/maintenance_terminal_storage_v1.rs").read_text()


def cut(left,right):
    a=SRC.index(left)
    return SRC[a:SRC.index(right,a)]


def extracted():
    summary=cut("#[derive(Default)]\nstruct Summary","async fn allocated_bytes(")
    shared=cut("            summary.matched_tasks += 1;","            update_manual_progress(")
    # Substitute only actual collection lengths with already supplied fictional
    # nonnegative typed integer lengths; preserve the arithmetic statements.
    shared=shared.replace("assets.len() as i64","assets_len").replace("subtitles.len() as i64","subtitles_len")
    native=cut("        tasks+=1;dirs=dirs.saturating_add(removed);bytes=bytes.saturating_add(released);","        tracing::info!")
    merge=cut('        result["youdub_cleaned_tasks"]=native["tasks"].clone();','        Ok::<_,AppError>(result)')
    return '''
use serde_json::{Value,json};
''' + summary + '''
fn report(v:&Value)->Value{
    let mut summary=Summary::default();
    for r in v["shared"].as_array().unwrap(){
        let assets_len=r["assets_len"].as_i64().unwrap();
        let subtitles_len=r["subtitles_len"].as_i64().unwrap();
        let deleted_assets=r["deleted_assets"].as_i64().unwrap();
        let native_assets=r["native_assets"].as_i64().unwrap();
        let deleted_subs=r["deleted_subs"].as_i64().unwrap();
        let native_subtitles=r["native_subtitles"].as_i64().unwrap();
        let task_deleted=r["task_deleted"].as_i64().unwrap();
        let native_count=r["native_count"].as_i64().unwrap();
        let task_pending=r["task_pending"].as_i64().unwrap();
        let task_bytes=r["task_bytes"].as_u64().unwrap();
''' + shared + '''
    }
    let mut result=summary.into_json();
    let (mut tasks,mut dirs,mut bytes)=(0i64,0u64,0u64);
    for r in v["native"].as_array().unwrap(){
        let removed=r["removed"].as_u64().unwrap();
        let released=r["released"].as_u64().unwrap();
''' + native + '''
    }
    let native=json!({"tasks":tasks,"dirs":dirs,"bytes":bytes});
''' + merge + '''
    result
}
fn main(){
    use std::io::Read;
    let mut s=String::new();std::io::stdin().read_to_string(&mut s).unwrap();
    let v:Value=serde_json::from_str(&s).unwrap();
    println!("{}",json!(v.as_array().unwrap().iter().map(|r|{
        let input:Value=serde_json::from_str(r.as_str().unwrap()).unwrap();
        json!({"status":200,"result":report(&input)})
    }).collect::<Vec<_>>()));
}
'''


def raw(v):
    return json.dumps(v,ensure_ascii=False,separators=(",",":"))


SCOUNT=["assets_len","subtitles_len","deleted_assets","native_assets","deleted_subs",
        "native_subtitles","task_deleted","native_count","task_pending"]
I64=2**63-1
U64=2**64-1


def shared(**kw):
    d={k:0 for k in SCOUNT+["task_bytes"]}
    d.update(kw)
    return d


def native(removed=0,released=0):
    return dict(removed=removed,released=released)


def fixture(shared_rows=(),native_rows=()):
    return raw(dict(shared=list(shared_rows),native=list(native_rows)))


def main():
    with tempfile.TemporaryDirectory(prefix="vr-terminal-report-oracle-") as tmp:
        p=Path(tmp);(p/"src").mkdir()
        (p/"Cargo.toml").write_text(
            '[package]\nname="vr-terminal-report-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust=p/"target/debug/vr-terminal-report-oracle"
        cases=[fixture(),fixture([shared()]),fixture([],[native()]),fixture([shared()],[native()])]
        for k in SCOUNT:
            for val in (0,1,2,32,65535,2**32,I64-1,I64):
                cases.append(fixture([shared(**{k:val})]))
                cases.append(fixture([shared(**{k:val}),shared()],[native(1,2)]))
        # Exhaust small independent paired counters and multi-row accumulation.
        for a,b,c,d,e in itertools.product((0,1,7),repeat=5):
            cases.append(fixture([
                shared(assets_len=a,subtitles_len=b,deleted_assets=c,native_assets=d,task_deleted=e,task_bytes=a),
                shared(deleted_subs=a,native_subtitles=b,native_count=c,task_pending=d,task_bytes=e)
            ],[native(b,d),native(a,e)]))
        # Saturation within shared rows, within native rows, and final combined bytes.
        values=(0,1,2,2**63,U64-1,U64)
        for a,b,c,d in itertools.product(values,repeat=4):
            cases.append(fixture([shared(task_bytes=a),shared(task_bytes=b)],[native(a,c),native(b,d)]))
        cases.extend([
            fixture([shared(deleted_assets=I64-1,native_assets=1)]),
            fixture([shared(deleted_subs=I64-1,native_subtitles=1)]),
            fixture([shared(deleted_assets=I64-2,native_assets=1),shared(deleted_assets=1)]),
            fixture([shared(deleted_subs=I64-2,native_subtitles=1),shared(native_subtitles=1)]),
            fixture([shared(assets_len=I64-1),shared(assets_len=1)]),
            fixture([shared(task_bytes=U64),shared(task_bytes=1)],[native(U64,U64),native(1,1)]),
            fixture([shared(**{k:1 for k in SCOUNT},task_bytes=U64)]*32,[native(U64,U64)]*32),
            fixture([shared()]*32,[native()]*32),
        ])
        blob=raw(cases).encode()
        expected=json.loads(subprocess.check_output([str(rust)],input=blob))
        actual=json.loads(subprocess.check_output([str(CORE)],input=blob))
        assert len(actual)==len(expected)==len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert a==b,(i,a,b)
        print("PASS",len(cases),"actual original Rust/C hypothetical numeric report pairs")
        # Arithmetic outside qualified signed bounds is held (Rust debug panic);
        # no negative/float/string/unknown metadata is accepted as a number.
        holds=[
            "malformed","",raw({}),raw({"shared":[],"native":[],"extra":1}),
            raw({"shared":None,"native":[]}),raw({"shared":[],"native":[None]}),
            fixture([shared()]*33),fixture([],[native()]*33),
            fixture([shared(deleted_assets=I64,native_assets=1)]),
            fixture([shared(deleted_subs=I64,native_subtitles=1)]),
            fixture([shared(deleted_assets=I64),shared(native_assets=1)]),
            fixture([shared(deleted_subs=I64),shared(native_subtitles=1)]),
        ]
        for key in SCOUNT:
            holds.extend([fixture([shared(**{key:-1})]),fixture([shared(**{key:I64+1})]),
                          fixture([shared(**{key:1.0})]),fixture([shared(**{key:"1"})]),
                          fixture([shared(**{key:True})]),fixture([shared(**{key:None})])])
            if key not in ("deleted_assets","native_assets","deleted_subs","native_subtitles"):
                holds.append(fixture([shared(**{key:I64}),shared(**{key:1})]))
        holds.extend([
            fixture([shared(task_bytes=U64+1)]),fixture([shared(task_bytes=-1)]),
            fixture([],[native(U64+1,0)]),fixture([],[native(0,U64+1)]),
            fixture([],[native(1.0,0)]),fixture([],[native(0,"1")]),
            fixture([shared(extra=0)]),fixture([{}]),fixture([],[{}]),
            fixture([shared()]).replace('"assets_len":0','"assets_len":-0',1),
            fixture([shared()]).replace('"assets_len":0','"assets_len":1e0',1),
            fixture([shared()]).replace('"assets_len":0','"assets_len":0,"assets_len":1',1),
            raw({"shared":[],"native":[]}).replace('"native":[]','"native":[],"native":[]'),
        ])
        actual=json.loads(subprocess.check_output([str(CORE)],input=raw(holds).encode()))
        assert len(actual)==len(holds)
        for a in actual:assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only synthetic numeric/overflow/shape holds")


if __name__=="__main__":
    main()
