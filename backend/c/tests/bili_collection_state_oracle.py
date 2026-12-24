#!/usr/bin/env python3
"""Offline extracted original collection display/observed-result/virtual-defer differential.
All rows and observation values are fabricated; no real collection state or external operation.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CORE = ROOT / "backend/c/.deps/cmake-debug/vr_bili_collection_state_fixture"
SRC = (ROOT / "rust/src/bili_collection.rs").read_text()


def cut(left, right):
    start = SRC.index(left)
    return SRC[start:SRC.index(right, start)]


def extracted():
    # The original typed display fields only, removing two unobserved private fields.
    row = cut("struct Collection {", "fn normalize_title(")
    row = row.replace("    account_id: Option<Uuid>,\n", "").replace("    credential_sha256: String,\n", "")
    display = cut("fn public_state(", "#[derive(Clone, Debug, PartialEq)]")
    defer = cut("fn defer(", "async fn step(").replace("reason: &str)", "reason: &str, virtual_now: i64)")
    defer = defer.replace("chrono::Utc::now().timestamp()", "virtual_now")
    # Exact already-observed Some branch, excluding persistence and every external call.
    observed = cut("        let matches_identity = c.season_id.is_none_or", "        return persist(db, r, c).await;")
    return '''
use serde_json::{Value,json};
''' + row + display + defer + '''
fn observed_some(c:&mut Collection,id:i64,title:String){
''' + observed + '''
}
fn run(v:&Value)->Value{
    let row=&v["row"];
    let mut c=Collection{
      state:row["state"].as_str().unwrap().into(),title:row["title"].as_str().unwrap().into(),
      attempts:row["attempts"].as_u64().unwrap() as u32,due_at:row["due_at"].as_i64().unwrap(),
      season_id:row["season_id"].as_i64(),section_id:row["section_id"].as_i64(),
      reason:row["reason"].as_str().map(str::to_owned)
    };
    match v["op"].as_str().unwrap(){
      "public"=>return json!({"status":200,"result":public_state(&c)}),
      "observed"=>observed_some(&mut c,v["id"].as_i64().unwrap(),v["title"].as_str().unwrap().into()),
      "defer"=>defer(&mut c,v["reason"].as_str().unwrap(),v["now"].as_i64().unwrap()),
      _=>panic!("unqualified synthetic operation")
    }
    json!({"status":200,"result":{"public_state":public_state(&c),"virtual_due_at":c.due_at}})
}
fn main(){
    use std::io::Read;
    let mut s=String::new();
    std::io::stdin().read_to_string(&mut s).unwrap();
    let v:Value=serde_json::from_str(&s).unwrap();
    println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));
}
'''


def raw(v):
    return json.dumps(v, ensure_ascii=False, separators=(",", ":")).encode()


def row(**kw):
    d = dict(state="pending", title="fiction marker", attempts=0, due_at=12345,
             season_id=None, section_id=None, reason=None)
    d.update(kw)
    return d


def public(r):
    return dict(op="public", row=r)


def observe(r, ident, title):
    return dict(op="observed", row=r, id=ident, title=title)


def defer(r, reason, now):
    return dict(op="defer", row=r, reason=reason, now=now)


def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-collection-state-oracle-") as tmp:
        p = Path(tmp)
        (p / "src").mkdir()
        (p / "Cargo.toml").write_text(
            '[package]\nname="vr-bili-collection-state-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p / "src/main.rs").write_text(extracted())
        env = dict(os.environ, CARGO_NET_OFFLINE="true", CARGO_BUILD_JOBS="1", CARGO_TARGET_DIR=str(p / "target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"], cwd=p, env=env, check=True, timeout=180)
        rust = p / "target/debug/vr-bili-collection-state-oracle"
        states = ["pending", "creating", "attaching", "succeeded", "skipped", "failed", "unknown",
                  "", "Pending", " pending", "pending\0", "标记"]
        ids = [None, 0, -1, 17, -(2**63), 2**63-1]
        attempts = [0, 1, 95, 96, 97, 98, 2**32-2, 2**32-1]
        reasons = [None, "", "fiction\0marker", "　观测　"]
        cases = []
        for state in states:
            for i, a in enumerate(attempts):
                for j, reason in enumerate(reasons):
                    cases.append(public(row(state=state, attempts=a, reason=reason,
                        season_id=ids[(i+j)%len(ids)], section_id=ids[(i+2*j+1)%len(ids)],
                        title=["fiction marker", "", "　甲\0乙　", "e\u0301"][j],
                        due_at=-(2**63) if j % 2 else 2**63-1)))
        # Some observed branch: title and prior identity must match independently;
        # preserve section/attempts/virtual due, overwrite observed season, exact reason.
        for prior in ids:
            for ident in ids[1:]:
                for expected_title, observed_title in (("A","A"),("A","a"),("A","A "),
                    ("",""),("","x"),("中文\0","中文\0"),("中文\0","中文"),("é","e\u0301")):
                    for state in ("pending","attaching","succeeded"):
                        cases.append(observe(row(state=state,season_id=prior,section_id=-(2**63),
                            title=expected_title, attempts=2**32-1,due_at=-12345,reason="old marker"),
                            ident,observed_title))
        for state in states:
            for a in attempts:
                for reason in ("","fixture wait","　甲\0乙　"):
                    for now in (-2**63, -3601, 0, 12345, 2**63-1-3600):
                        cases.append(defer(row(state=state,attempts=a,reason="old reason",
                            season_id=-1,section_id=2**63-1,title="raw marker",due_at=99),reason,now))
        cases.extend([
            public(row(state="x"*65536,title="甲"*21845,reason="\0"*65536)),
            observe(row(title="x"*65536),17,"x"*65536),
            observe(row(title="x"*65536),17,"x"*65535+"Y"),
            defer(row(), "x"*65536,0),
            public(row(season_id=None,section_id=None,reason=None)),
        ])
        data = raw(cases)
        expected = json.loads(subprocess.check_output([str(rust)],input=data))
        actual = json.loads(subprocess.check_output([str(CORE)],input=data))
        assert len(actual) == len(expected) == len(cases)
        for i,(a,b) in enumerate(zip(actual,expected)):
            assert a == b, (i,cases[i]["op"],a,b)
        print("PASS",len(cases),"actual original Rust/C synthetic collection public/observed/defer pairs")
        holds = [
            public(row(state=None)),public(row(title=False)),public(row(reason=1)),
            public(row(state="x"*65537)),public(row(title="甲"*21846)),public(row(reason="x"*65537)),
            public(row(attempts=-1)),public(row(attempts=2**32)),public(row(attempts=1.0)),
            public(row(season_id=2**63)),public(row(section_id="17")),public(row(due_at=2**63)),
            observe(row(),None,"fiction"),observe(row(),17,None),observe(row(),17,"x"*65537),
            defer(row(),None,0),defer(row(),"x"*65537,0),defer(row(),"fiction",2**63-1-3599),
            defer(row(),"fiction",2**63),dict(op="no_observation",row=row()),
        ]
        actual = json.loads(subprocess.check_output([str(CORE)],input=raw(holds)))
        assert len(actual)==len(holds)
        for a in actual:
            assert a["status"]==501 and "result" not in a,a
        print("PASS",len(holds),"C-only synthetic bounds/shape holds")


if __name__ == "__main__":
    main()
