#!/usr/bin/env python3
"""Offline exact-source Rust oracle vs C verification policy, never a worker."""
import itertools
import json
import os
import pathlib
import random
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[3]
C = pathlib.Path(os.environ.get("VIDEOROLL_C_AGENT_VERIFICATION_TEST",
                               ROOT / "backend/c/.deps/cmake-debug/vr_agent_verification_test"))
IDS = [f"00000000-0000-0000-0000-{i:012x}" for i in range(1, 8)]

def source():
    s = (ROOT / "rust/src/agent_parallel.rs").read_text()
    start = s.index("#[derive(Clone, Serialize, Deserialize)]\n#[serde(deny_unknown_fields)]\nstruct Verification")
    stop = s.index("fn verification_fingerprint", start)
    return """use serde::{Serialize, Deserialize};
use serde_json::Value;
use uuid::Uuid;
use std::collections::HashSet;
enum AppError { Invalid(String) }
type AppResult<T> = Result<T, AppError>;
""" + s[start:stop] + """
fn main() {
    let args: Vec<String> = std::env::args().collect();
    use std::io::Read;
    let allowed = args[1..].iter().map(|v|Uuid::parse_str(v).unwrap()).collect::<HashSet<_>>();
    let mut text = String::new();
    std::io::stdin().read_to_string(&mut text).unwrap();
    let Ok(raw): Result<Value,_> = serde_json::from_str(&text) else {
        println!("parse-error"); return;
    };
    match verification_decision(raw, &allowed) {
        Ok(v) => println!("{} {} {} {}", if v.accepted() {"accepted"} else {"rejected"},
            v.evidence_ids.len(),v.reason.len(), if v.should_auto_approve {1} else {0}),
        Err(AppError::Invalid(e)) => println!("{e}")
    }
}
"""

def main():
    base = dict(supported=True,context_consistent=True,should_write=True,should_auto_approve=False,
                confidence=.7,reason="evidence",evidence_ids=[IDS[0]])
    cases = []
    def case(value, allowed=IDS[:5], raw=False):
        cases.append((value if raw else json.dumps(value,ensure_ascii=False),allowed))
    for flags in itertools.product([False, True],repeat=4):
        for confidence in [.6999999999999999,.7,1]:
            for evidence in [[],[IDS[0]]]:
                case(dict(base,**dict(zip(["supported","context_consistent","should_write",
                                            "should_auto_approve"],flags)),
                          confidence=confidence,evidence_ids=evidence))
    for field in base:
        missing = base.copy()
        del missing[field]
        case(missing)
        for val in [None,[],{},1,"true"]:
            case(dict(base,**{field:val}))
    for x in [-1,-0.0,0,1.0000001,100,1e-99,0.9999999]:
        case(dict(base,confidence=x))
    for x in ["","🦀"*1200,"🦀"*1201,"中"*1201,"a"*1200,"a"*1201,"a\0b", "e\u0301"*601]:
        case(dict(base,reason=x))
    for ids in [[IDS[6]],[IDS[0],IDS[0]],IDS[:5],IDS[:6],IDS[:6]+[None],["invalid"],["0"*32],
                ["urn:uuid:"+IDS[0]],["URN:UUID:"+IDS[0]],["{"+IDS[0]+"}"],
                [IDS[0].replace("-","")],["{"+IDS[0].replace("-","")+"}"],
                [IDS[0],IDS[0].replace("-","")],["0"*36],[" "+IDS[0]],
                ["00000000-0000-0000-0000-00000000000A"],[1],["a\0b"]]:
        case(dict(base,evidence_ids=ids),IDS[:4]+["00000000-0000-0000-0000-00000000000a"])
    case(dict(base,evidence_ids=[IDS[0]]),[])
    # Non-flat nested tail makes ordinal lookup quadratic; typed error wins
    # over evidence count even when thousands of valid UUIDs precede it.
    case(dict(base,evidence_ids=[IDS[0]]*5000+[[1]]))
    case(dict(base,evidence_ids=[IDS[0]]*5000))
    case(dict(base,evidence_ids=[IDS[0]]*5000+[None]))
    case(dict(base,evidence_ids=[IDS[0]]*5000+["bad-uuid"]))
    case(dict(base,unknown=True)); case(dict(base,**{"reason\0":1}))
    for x in [None,[],{},1,"text"]: case(x)
    good = json.dumps(base)
    case(good[:-1]+',"supported":false}',raw=True)
    case(good[:-1]+',"reason":"🦀"}',raw=True)
    case(good[:-1]+',"confidence":1e999}',raw=True)
    case(good[:-1]+',"confidence":-1e999}',raw=True)
    case(good[:-1]+',"supported":null}',raw=True)
    case(good[:-1]+',"evidence_ids":[]}',raw=True)
    rng = random.Random(20261223)
    for _ in range(100):
        val = dict(base)
        val[rng.choice(list(base))] = rng.choice([True,False,[],{},None,0,.7,1,"x",IDS])
        case(val)
    with tempfile.TemporaryDirectory(prefix="vr-agent-verification-oracle-") as tmp:
        p = pathlib.Path(tmp)
        (p/"src").mkdir()
        (p/"src/main.rs").write_text(source())
        (p/"Cargo.toml").write_text('[package]\nname="agent-verification-source-oracle"\nversion="0.0.0"\n'
                                    'edition="2021"\n[dependencies]\nserde={version="=1.0.229",features=["derive"]}\n'
                                    'serde_json="=1.0.154"\nuuid={version="=1.29.3",features=["serde"]}\n')
        env = dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        rust = p/"target/debug/agent-verification-source-oracle"
        for i,(payload,allowed) in enumerate(cases):
            expect=subprocess.check_output([str(rust),*allowed],input=payload,text=True,timeout=5)
            got=subprocess.check_output([str(C),*allowed],input=payload,text=True,timeout=5)
            assert got==expect,(i,payload[:130],allowed,expect,got)
        oversized=good[:-1]+(',"supported":true'*256)+'}'
        assert subprocess.check_output([str(rust),*IDS[:5]],input=oversized,text=True).startswith('accepted')
        assert subprocess.check_output([str(C),*IDS[:5]],input=oversized,text=True)=='invalid knowledge verification response\n'
        # Exactly 256KiB accepted, one byte above rejected before parsing.
        at_limit=good+' '*(256*1024-len(good)); above=at_limit+' '
        for binary in (rust,C):
            assert subprocess.check_output([str(binary),*IDS[:5]],input=at_limit,text=True).startswith('accepted')
        assert subprocess.check_output([str(rust),*IDS[:5]],input=above,text=True).startswith('accepted')
        assert subprocess.check_output([str(C),*IDS[:5]],input=above,text=True)=='verification response exceeds byte budget\n'
        assert subprocess.check_output([str(rust),*IDS[:6]],input=good,text=True).startswith('accepted')
        assert subprocess.check_output([str(C),*IDS[:6]],input=good,text=True)=='invalid verification arguments\n'
    print(f"PASS {len(cases)} original Rust extracted verification policy vs C, no service")
if __name__=="__main__":main()
