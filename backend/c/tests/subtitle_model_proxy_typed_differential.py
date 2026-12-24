#!/usr/bin/env python3
"""Pure original Axum Json<Request> extractor vs C; no service execution."""
import itertools
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
HOLD='{"detail":"model proxy test transport is not migrated yet"}'
# Shared inputs for the actual HTTP rejection-only fixture.
EXACT=[b"", b" \n  ", b"null", b"\n true", b"false",
       b"[]", b"[null]", b"[null,null,null]", b'[null,"fixture",\n null]']
TYPED=[b"1",b'{"proxy":false}',b'{"url":1}',b'{"proxy":[]}',b'{"url":{}}',
       b'{"url":null,"url":null}',b'{"proxy":null,"p\\u0072oxy":null}',
       b'[false,null]',b'[null,1]',b'{"proxy":1e1000}',b'{"url":1e1000}',
       b"{",b'{"proxy":null',b'{"url":null,}',b'{"url":null} trailing']
HELD=[b"{}",b'{"url":null}',b'{"proxy":null}',b'{"url":null,"proxy":null}',
      b'["fixture","fixture"]',b'[null,null]',b'{"ignored":1e1000}',
      b'{"proxy":null,"unknown":[-1e1000,1e-999999]}',
      b'{"url\\u0000":1e1000,"url":null}',
      b'{"proxy":"fixture-only","ignored":0,"ignored":1}',
      b'{"ignored":'+b'['*200+b'1e1000'+b']'*200+b'}']

C_ONLY_HOLDS=[b'{"proxy":1.2e308}',b'{"url":-1.2e308}',
              b'1.7976931348623157e308']

def run(binary,raw):
    result=subprocess.check_output([str(binary)],input=raw).decode()
    status,plain,body=result.split("\n",2)
    return int(status),int(plain),body


def main():
    c=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    text=(ROOT/"rust/src/subtitle_model_proxy_v1.rs").read_text()
    struct=re.search(r"#\[derive\(Debug, Deserialize\)\]\nstruct Request \{[^}]+\}",text)
    assert struct
    with tempfile.TemporaryDirectory(prefix="vr-model-proxy-typed-oracle-") as tmp:
        source,rust=Path(tmp)/"oracle.rs",Path(tmp)/"oracle"
        source.write_text("use serde::Deserialize;\n"+struct.group(0)+"""
fn main(){
    use std::io::Read;
    let mut raw=Vec::new();std::io::stdin().read_to_end(&mut raw).unwrap();
    match axum::Json::<Request>::from_bytes(&raw) {
        Ok(_) => print!("200\\n0\\n"),
        Err(e) => print!("{}\\n1\\n{}",e.status().as_u16(),e.body_text()),
    }
}
""")
        errors=[]
        for serde,axum in itertools.product(sorted(deps.glob("libserde-*.rlib")),
                                              sorted(deps.glob("libaxum-*.rlib"))):
            p=subprocess.run(["rustc","--edition","2024",str(source),"-L",f"dependency={deps}",
                "--extern",f"serde={serde}","--extern",f"axum={axum}","-o",str(rust)],
                stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            if p.returncode==0:break
            errors.append(p.stderr.decode(errors="replace")[-1200:])
        else:raise RuntimeError("cached Axum/Serde oracle unavailable: "+repr(errors))
        for raw in EXACT:
            assert run(rust,raw)==run(c,raw),(raw,run(rust,raw),run(c,raw))
        for raw in TYPED:
            a,b=run(rust,raw),run(c,raw)
            assert a[:2]==b[:2] and a[0] in (400,422),(raw,a,b)
        for raw in HELD:
            assert run(rust,raw)[0]==200 and run(c,raw)==(501,0,HOLD),raw
        for raw in C_ONLY_HOLDS:assert run(c,raw)==(501,0,HOLD),raw
        assert run(c,b"x"*(2*1024*1024+1))==(501,0,HOLD)
        print(f"PASS {len(EXACT)} exact literal Axum bodies, {len(TYPED)} typed/syntax statuses, "
              f"{len(HELD)} valid holds, {len(C_ONLY_HOLDS)} near-f64 holds and one oversized hold (no URL echo)")


if __name__=="__main__":
    main()
