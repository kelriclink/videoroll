#!/usr/bin/env python3
"""Pure source-extracted Rust serde RemoteRequest vs the C shape guard."""
import itertools
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]


def run(binary, body):
    return subprocess.check_output([str(binary)], input=body).strip()


def main():
    c = Path(sys.argv[1]).resolve()
    deps = Path(os.environ.get("VIDEOROLL_RUST_DEPS",
                               ROOT / "rust/target/release/deps")).resolve()
    original = (ROOT / "rust/src/remote_auto_youtube_v1.rs").read_text()
    struct = re.search(r"#\[derive\(Clone, Debug, Deserialize, Serialize\)\]\n"
                       r"(?://[^\n]+\n)*struct RemoteRequest \{[^}]+\}", original)
    default = re.search(r"fn authorized\(\) -> String \{[^}]+\}", original)
    assert struct and default
    with tempfile.TemporaryDirectory(prefix="vr-remote-shape-oracle-") as d:
        source, rust = Path(d)/"oracle.rs", Path(d)/"oracle"
        source.write_text("use serde::{Deserialize,Serialize};\n" + struct.group(0)
                          + "\n" + default.group(0) + """
fn main(){
    use std::io::Read;
    let mut raw=Vec::new();
    std::io::stdin().read_to_end(&mut raw).unwrap();
    println!("{}",if raw.len()<=32*1024&&serde_json::from_slice::<RemoteRequest>(&raw).is_ok()
                  {"accept"}else{"reject"});
}
""")
        failures = []
        for serde, json in itertools.product(sorted(deps.glob("libserde-*.rlib")),
                                              sorted(deps.glob("libserde_json-*.rlib"))):
            result = subprocess.run(["rustc", "--edition", "2024", str(source),
                "-L", f"dependency={deps}", "--extern", f"serde={serde}",
                "--extern", f"serde_json={json}", "-o", str(rust)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if result.returncode == 0:
                break
            failures.append(result.stderr.decode(errors="replace")[-1200:])
        else:
            raise RuntimeError("cached serde/serde_json oracle unavailable: "+repr(failures))
        both = [b"", b"{}", b"null", b"true", b"42", b'"x"', b"[null]",
                b'{"url":"fixture"}', b'{"url":""}', b'{"url":"x","license":"?"}',
                b'{"url":"x","proof_url":null,"auto_publish":false}',
                b'{"url":"x","license":"authorized","proof_url":"x","auto_publish":null}',
                b'{"url":"x","ignored":1,"ignored":2}',
                b'{"url":"x","url\\u0000":false}',
                b'{"url\\u0000":"x"}', b'{"unknown":{"nested":[1,2]}}',
                b'{"url":"x","opaque":1e200}', b'{"url":"x","ignored":1e+}',
                b'{"url":"x","license":"a","license":"b"}',
                b'{"url":"x","proof_url":null,"proof_url":null}',
                b'{"url":"x","auto_publish":true,"auto_publish":false}',
                b'{"url":"x","u\\u0072l":"y"}', b'{"url":"x","url":"x"}',
                b'{"url":"x","unknown":{"url":"duplicate","url":null}}',
                b'{"url":"\\u0000","license":"\\u0000"}',
                b'{"url":"x"} trailing', b'{"url":"x",}', b'{"url":"\xff"}']
        for field in (b"url", b"license", b"proof_url", b"auto_publish"):
            for value in (b"null",b"1",b"true",b'"s"',b"{}",b"[]"):
                prefix = b"" if field == b"url" else b'"url":"fixture",'
                both.append(b"{" + prefix + b'"' + field + b'":' + value + b"}")
        prefix = b'{"url":"fixture","unknown":"'
        for size in (32767,32768,32769):
            both.append(prefix + b'x'*(size-len(prefix)-2) + b'"}')
        for raw in both:
            a,b = run(rust,raw),run(c,raw)
            assert a==b,(raw[:160],len(raw),a,b)
        for raw in (b'["x","authorized",null,null]',
                    b'{"url":"x","ignored":1e1000}'):
            assert run(rust,raw)==b"accept" and run(c,raw)==b"reject",raw
        print(f"PASS {len(both)} exact Rust/C typed shape cases; 2 deliberate non-widening holds")


if __name__ == "__main__":
    main()
