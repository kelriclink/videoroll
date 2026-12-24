#!/usr/bin/env python3
"""Actual original Rust result fragments; mocked post-qualified marker inputs only."""
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
MAX = (1 << 64) - 1


def fragment(text, first, end):
    start = text.index(first)
    return text[start:text.index(end, start)]


def replace_once(text, old, replacement):
    assert text.count(old) == 1, old
    return text.replace(old, replacement)


def oracle_source():
    source = (ROOT / "rust/src/subtitle_model_proxy_v1.rs").read_text()
    error = fragment(source, "fn error_view(", "async fn test_proxy(")
    selection = fragment(source, "    let url = request.url", "    let now = Instant::now();")
    selection = replace_once(selection, '"https://huggingface.co/robots.txt"', '"fixture-url-default"')
    selection = replace_once(selection, "if !host_allowed(url)", "if !qualified")
    selection = replace_once(selection, "return Ok(Json(error_view(", "return error_view(")
    selection = replace_once(selection, "        )));", "        );")
    # Mock only the already-projected saved view. Never execute SQL, env,
    # ASR view logic, parsing/qualification or transport in the oracle.
    saved_fetch = fragment(selection, "        let raw: Option<Value>", "            .trim()")
    selection = replace_once(selection, saved_fetch, "        saved\n")
    response = fragment(source, "        Ok(response) => Ok(Json(json!({", "        Err(e) => Ok(Json(error_view(")
    response = replace_once(response, "        Ok(response) => Ok(Json(", "")
    response = replace_once(response, "        }))),", "        })")
    assert response.count("response.status().as_u16()") == 2
    response = response.replace("response.status().as_u16()", "status")
    response = replace_once(response, "now.elapsed().as_millis()", "elapsed")
    failed = fragment(source[source.index("    match response {"):],
                      "        Err(e) => Ok(Json(error_view(", "    }\n}")
    failed = replace_once(failed, "        Err(e) => Ok(Json(", "")
    failed = replace_once(failed, "        ))),", "        )")
    failed = replace_once(failed, "&e.to_string()", "message")
    failed = replace_once(failed, "now.elapsed().as_millis()", "elapsed")
    return (
        "use serde_json::{Value,json};\n" + error +
        """struct Request {url:Option<String>,proxy:Option<String>}
fn marker(i:u64,s:&str)->Option<String>{
    match i {0=>None,1=>Some(String::new()),2=>Some("\\t\\u{3000}\\n".into()),
    3=>Some(s.into()),4=>Some(format!("\\u{3000}{s}\\t")), _=>unreachable!()}
}
fn project(v:&[u64])->Value{
    let request=Request{url:marker(v[0],"fixture-url-selected"),proxy:marker(v[1],"fixture-request")};
    let saved=match v[2] {0=>"",1=>"fixture-saved",2=>"fixture-saved\\u{3000}\\t",_=>unreachable!()};
    let qualified=v[3]==1;
    let status=v[5] as u16;
    let elapsed=((v[6] as u128)<<64)|(v[7] as u128);
    let message=if v[4]==1 {"fixture-error"} else {""};
""" + selection + "\nif v[4]==0 {\n" + response + "\n}else{\n" + failed +
        """\n}
}
fn main(){
    use std::io::{self,BufRead};
    for line in io::stdin().lock().lines(){
        let v:Vec<u64>=serde_json::from_str(&line.unwrap()).unwrap();
        println!("{}",project(&v));
    }
}
"""
    )


def batch(binary, cases):
    data = "".join(json.dumps(case) + "\n" for case in cases).encode()
    result = subprocess.check_output([str(binary)], input=data, timeout=45)
    lines = result.decode().splitlines()
    assert len(lines) == len(cases), (len(lines), len(cases))
    return lines


def main():
    binary = Path(sys.argv[1]).resolve()
    deps = Path(os.environ.get("VIDEOROLL_RUST_DEPS", ROOT / "rust/target/release/deps")).resolve()
    # Cross-product of actual typed trim/absence cases, refusal and qualified
    # responses, threshold statuses, two errors, u64/u128 cap boundaries.
    outcomes = [(0, s) for s in (100, 200, 204, 301, 399, 400, 403, 503, 999)]
    outcomes += [(1, 0), (2, 0)]
    elapsed = [(0, 0), (0, 1), (0, MAX - 1), (0, MAX), (1, 0), (MAX, MAX)]
    cases = []
    for url, request, saved, qualified in itertools.product(range(5), range(5), range(3), range(2)):
        if url < 3 and not qualified:
            continue  # the default cannot fail the original host qualifier
        for (outcome, status), (hi, lo) in itertools.product(outcomes, elapsed):
            cases.append([url, request, saved, qualified, outcome, status, hi, lo])

    with tempfile.TemporaryDirectory(prefix="vr-model-proxy-result-oracle-") as temp:
        path = Path(temp)
        src, rust = path / "oracle.rs", path / "oracle"
        src.write_text(oracle_source())
        errors = []
        for lib in sorted(deps.glob("libserde_json-*.rlib")):
            p = subprocess.run(["rustc", "--edition", "2024", str(src),
                                "-L", f"dependency={deps}", "--extern", f"serde_json={lib}",
                                "-o", str(rust)], capture_output=True, timeout=60)
            if p.returncode == 0:
                break
            errors.append(p.stderr.decode(errors="replace")[-1400:])
        else:
            raise RuntimeError("cached serde_json oracle unavailable: " + repr(errors))
        for case, expected, got in zip(cases, batch(rust, cases), batch(binary, cases)):
            a, b = json.loads(expected), json.loads(got)
            assert a == b and a.keys() == b.keys(), (case, a, b)
            assert type(b["ok"]) is bool and type(b["elapsed_ms"]) is int, (case, b)
            assert b["status_code"] is None or type(b["status_code"]) is int, (case, b)

    # Explicit conservative holds; no Rust equivalence asserted.
    holds = [[u, 0, 1, 0, 0, 200, 0, 0] for u in (0, 1, 2)]
    holds += [[3, 0, 1, 1, 0, s, 0, 0] for s in (0, 99, 1000, 65536, MAX)]
    holds += [[5, 0, 1, 1, 0, 200, 0, 0], [3, 5, 1, 1, 0, 200, 0, 0],
              [3, 0, 3, 1, 0, 200, 0, 0], [3, 0, 1, 2, 0, 200, 0, 0],
              [3, 0, 1, 1, 3, 200, 0, 0]]
    assert batch(binary, holds) == ["HOLD"] * len(holds)
    print(f"PASS {len(cases)} exact original result projections, {len(holds)} conservative holds; fictional markers only")


if __name__ == "__main__":
    main()
