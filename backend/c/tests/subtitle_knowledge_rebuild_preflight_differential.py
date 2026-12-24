#!/usr/bin/env python3
"""Pure original RebuildRequest Axum + extracted pre-load handler prefix.
No real Rust rebuild function can be called by the resulting oracle.
"""
import itertools
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
HOLD='{"detail":"knowledge embedding rebuild is not migrated yet"}'
DISABLED='{"detail":"conflict: V1 knowledge embedding rebuild disabled"}'
ITEM='{"detail":"invalid input: item_type must be term or document"}'
LIMIT='{"detail":"invalid input: limit must be between 1 and 10000"}'
EXACT=[b"",b" \n  ",b"null",b"\n true",b"false",
       b"[null,null,1,null]",b'[null,"fixture",1000,\n null]']
TYPED=[b"{",b"1",b'"fixture"',b'{"item_type":1}',b'{"status":false}',
       b'{"item_type":[]}',b'{"status":{}}',b'{"limit":null}',
       b'{"limit":"10"}',b'{"limit":true}',b'{"limit":1.0}',b'{"limit":1e0}',
       b'{"limit":-0}',b'{"limit":9223372036854775808}',
       b'{"limit":-9223372036854775809}',b'{"limit":1e1000}',
       b'{"limit":1,"limit":2}',b'{"item_type":null,"item_type":null}',
       b'{"status":null,"st\\u0061tus":null}',b'[null,null,false]',
       b'{"item_type":"bad","limit":null}',b'{"limit":0} trailing']
VALID=[b"{}",b"[]",b"[null]",b"[null,null]",b"[null,null,1000]",
       b'{"limit":1}',b'{"limit":10000}',b'{"item_type":"term","status":"arbitrary"}',
       b'{"item_type":"document","status":null}',b'{"item_type":null,"status":""}',
       b'{"status":"\\u0000"}',b'{"ignored":1e1000}',
       b'{"limit":1,"limit\\u0000":false}',b'{"unknown":1,"unknown":2}',
       b'{"deep":'+b'['*200+b'1e1000'+b']'*200+b'}']
SEMANTIC=[(b'{"item_type":""}',ITEM),(b'{"item_type":"TERM"}',ITEM),
          (b'{"item_type":" term "}',ITEM),(b'{"item_type":"\\u0000"}',ITEM),
          (b'{"limit":0}',LIMIT),(b'{"limit":-1}',LIMIT),(b'{"limit":10001}',LIMIT),
          (b'{"limit":9223372036854775807}',LIMIT),
          (b'{"limit":-9223372036854775808}',LIMIT),
          (b'["bad"]',ITEM),(b'[null,null,-1]',LIMIT),
          (b'{"item_type":"bad","limit":0}',ITEM)]
C_ONLY_HOLDS=[b'{"limit":1.2e308}',b'{"item_type":-1.2e308}',
              b'1.7976931348623157e308']


def run(binary,raw,gate):
    result=subprocess.check_output([str(binary),gate],input=raw).decode()
    status,plain,body=result.split("\n",2)
    return int(status),int(plain),body


def main():
    c=Path(sys.argv[1]).resolve()
    deps=Path(os.environ.get("VIDEOROLL_RUST_DEPS",ROOT/"rust/target/release/deps")).resolve()
    text=(ROOT/"rust/src/subtitle_knowledge_rebuild_v1.rs").read_text()
    shape=re.search(r"#\[derive\(Debug, Deserialize\)\]\npub struct RebuildRequest \{[^}]+\}",text)
    default=re.search(r"fn default_limit\(\) -> i64 \{[^}]+\}",text)
    prefix=text[text.index("    if !matches!(",text.index("pub async fn rebuild(")):
                text.index("    let config = embedding::load(&state).await?;")]
    assert shape and default and "item_type must be term or document" in prefix and "limit must be between" in prefix
    # The source prefix's sole env access is the existing write-gate value;
    # supply the oracle's gate argument rather than touch process env.
    old='std::env::var("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES")\n            .ok()\n            .as_deref()'
    assert prefix.count(old)==1
    prefix=prefix.replace(old,"Some(gate)")
    with tempfile.TemporaryDirectory(prefix="vr-rebuild-preflight-oracle-") as d:
        source,rust=Path(d)/"oracle.rs",Path(d)/"oracle"
        source.write_text("use serde::Deserialize;\n"+shape.group(0)+"\n"+default.group(0)+"""
enum AppError { Conflict(String), Invalid(String) }
type AppResult<T>=Result<T,AppError>;
fn preflight(body:RebuildRequest,gate:&str)->AppResult<()> {
"""+prefix+"""
    Ok(())
}
fn main(){
    use std::io::Read;
    let gate=std::env::args().nth(1).unwrap();
    let mut raw=Vec::new();std::io::stdin().read_to_end(&mut raw).unwrap();
    match axum::Json::<RebuildRequest>::from_bytes(&raw) {
        Ok(axum::Json(body)) => match preflight(body,&gate) {
            Ok(())=>print!("200\\n0\\n"),
            Err(AppError::Conflict(s))=>print!("409\\n0\\n{{\\"detail\\":\\"conflict: {}\\"}}",s),
            Err(AppError::Invalid(s))=>print!("400\\n0\\n{{\\"detail\\":\\"invalid input: {}\\"}}",s),
        },
        Err(e)=>print!("{}\\n1\\n{}",e.status().as_u16(),e.body_text()),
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
        for gate in ("false","true","1","TRUE","0"):
            enabled=gate in ("true","1")
            for raw in EXACT:
                assert run(rust,raw,gate)==run(c,raw,gate),(raw,gate,run(rust,raw,gate),run(c,raw,gate))
            for raw in TYPED:
                a,b=run(rust,raw,gate),run(c,raw,gate)
                assert a[:2]==b[:2] and a[0] in (400,422),(raw,gate,a,b)
            for raw,msg in SEMANTIC:
                a,b=run(rust,raw,gate),run(c,raw,gate)
                assert a==b==((400,0,msg) if enabled else (409,0,DISABLED)),(raw,gate,a,b)
            for raw in VALID:
                a,b=run(rust,raw,gate),run(c,raw,gate)
                if enabled:assert a[0]==200 and b==(501,0,HOLD),(raw,gate,a,b)
                else:assert a==b==(409,0,DISABLED),(raw,gate,a,b)
            for raw in C_ONLY_HOLDS:assert run(c,raw,gate)==(501,0,HOLD),raw
        assert run(c,b"x"*(2*1024*1024+1),"true")==(501,0,HOLD)
        print(f"PASS five gates: each {len(EXACT)} exact literal errors, {len(TYPED)} typed statuses,"
              f" {len(SEMANTIC)} exact semantic rejections, {len(VALID)} default/valid pre-load cases,"
              f" {len(C_ONLY_HOLDS)} C-only near-f64 holds and oversized hold")


if __name__=="__main__":
    main()
