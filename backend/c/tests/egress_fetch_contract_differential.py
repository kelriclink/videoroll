#!/usr/bin/env python3
"""Offline original FetchRequest/headers Rust source vs native C projection.
No URL resolution, HTTP transport, server, real credentials or account data.
The output includes synthetic arbitrary headers for behavioral comparison
only; never use this projection as outbound transport authorization.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_egress_fetch_contract_test"
S=(REPO/"rust/src/egress_gateway_v1.rs").read_text()
CONSTANTS=S[S.index("const MAX_TIMEOUT:"):S.index("\n#[derive(Clone)]")]
REQ=S[S.index("#[derive(Deserialize)]"):S.index("#[derive(Serialize)]")]
ERROR=S[S.index("type Failure ="):S.index("\n/// Conservative subset")]
HEADERS=S[S.index("fn request_headers("):S.index("fn content_type_ok(")]
LIMIT=S[S.index("    if !req.timeout.is_finite()"):S.index("    static FETCHES:")]
URL=S[S.index("    if payload.url.is_empty()"):S.index("    let seconds = payload.timeout;")]
URL=URL.replace("Err(err((", "Err((").replace(")));", "));")
RUST=r'''
#![allow(dead_code)]
use serde::Deserialize;
use serde_json::{Value,json};
use http::{HeaderMap,HeaderName,HeaderValue,StatusCode};
use std::{collections::BTreeMap,io::Read};
''' + CONSTANTS + REQ + ERROR + HEADERS + r'''
fn run(body:&[u8])->Result<Value,Failure> {
 if body.len()>32768{return Err((StatusCode::PAYLOAD_TOO_LARGE,"egress request body is too large"));}
 let payload:FetchRequest=serde_json::from_slice(body).map_err(|_|(StatusCode::UNPROCESSABLE_ENTITY,"invalid egress request JSON"))?;
''' + URL + r'''
 let req=payload;
''' + LIMIT + r'''
 let h=request_headers(&req.headers)?;
 let headers:BTreeMap<_,_>=h.iter().map(|(k,v)|(k.as_str(),String::from_utf8_lossy(v.as_bytes()))).collect();
 Ok(json!({"status":200,"url":req.url,"timeout":req.timeout,"max_bytes":req.max_bytes,"redirects":req.redirects,"headers":headers}))
}
fn main(){
 let mut body=Vec::new();std::io::stdin().take(32769).read_to_end(&mut body).unwrap();
 let value=match run(&body){Ok(v)=>v,Err((s,d))=>json!({"status":s.as_u16(),"detail":d})};
 println!("{}",value);
}
'''
def body(x):return json.dumps(x,ensure_ascii=False,separators=(",",":")).encode()
def vectors():
    url="https://synthetic.invalid/path"
    for fields in ({},{"timeout":.1,"max_bytes":1,"redirects":0},{"timeout":60,"max_bytes":2000000},
                   {"timeout":.099},{"timeout":61},{"timeout":0},{"timeout":-1},{"timeout":"20"},
                   {"max_bytes":0},{"max_bytes":-1},{"max_bytes":1.0},{"max_bytes":2**64-1},{"max_bytes":2**64},
                   {"redirects":6},{"redirects":255},{"redirects":256},{"redirects":-1},{"headers":None},{"headers":[]},
                   {"headers":{"ok":False}},{"headers":{"accept":"x","user-agent":"synthetic","accept-language":"zh"}},
                   {"headers":{" X-TEST ":"\u3000café\u3000","Accept":"ONE","accept":"TWO"}},
                   {"headers":{"a":"x\ty","b":"é🙂","c":"\u001c","d":"ignored"}},
                   {"headers":{"x":"x\ty","y":"é🙂","z":"\u00a0trim\u2028"}},
                   {"headers":{"x":"x\r\ny"}},{"headers":{"X Bad":"x"}},{"headers":{"x\x00":"val"}},
                   {"headers":{"x":"abc\x00"}},{"headers":{"x":"x\x7f"}},{"headers":{"x":"y\n"}},
                   {"headers":{"x":"a"*1024+"\0"}},{"headers":{"x":"a"*1024+"\n"+"x"}},
                   {"headers":{"x":"🙂"*1025}},{"headers":{"x":"\u3000\t\u00a0"," : ":" "}},
                   {"headers":{"cookie":"synthetic\r\n","host":"synthetic","authorization":"synthetic",
                               "proxy-authorization":"synthetic","proxy-connection":"synthetic","connection":"synthetic",
                               "transfer-encoding":"synthetic","te":"synthetic","upgrade":"synthetic","content-length":"synthetic",
                               "x-forwarded-for":"synthetic","x-real-ip":"synthetic","x-videoroll-internal-token":"synthetic",
                               "x-videoroll-v2-internal-token":"synthetic"}},
                   {"headers":{**{f"z{i:02}":"ok" for i in range(20)},"a":"first"}},
                   {"headers":{**{f"a{i:02}":"ok" for i in range(16)},"z bad":"ignored"}},
                   {"headers":{**{f"a{i:02}":"ok" for i in range(16)},"z":1}},
                   {"headers":{"cookie\x00":"abc"}},{"headers":{"É":"x"}},{"headers":{"x/y":"x"}},
                   {"headers":{"Connection":"X-Synthetic-Hop","X-Synthetic-Hop":"comparison-only","keep-alive":"comparison-only"}},
                   {"headers":{"cookie":" "},"unknown":{"x":1}},{"headers":{"x":"valid"},"unknown":None}):
        yield body(dict(url=url,**fields))
    for val in ("","x"*4096,"x"*4097,"\0", "not a url", "https://synthetic.invalid/#frag",None,12):
        yield body({"url":val})
    for value in (None,{},[],[url],[url,20],[url,20,10],[url,20,10,0],[url,20,10,0,{}],
                  [url,20,10,0,{},0],{"URL":url},{"url":"","headers":{"x":1}}, {"url":"","timeout":0}):
        yield body(value)
    for raw in (b"",b"null",b"{",b'{"url":"a","url":"b"}',b'{"url":"a","timeout":2,"timeout":2}',
                b'{"url":"a","timeout":1e400}',b'{"url":"a","max_bytes":-0}',b'{"url":"a","redirects":-0}',
                b'{"url":"a","max_bytes":01}',b'{"url":"a","headers":{"X":"one","X":"two","x":"three"}}',
                b'{"url":"a","headers":{"X":1,"X":"two"}}',b'{"url":"\xff"}',b'{"url":"a","x":[1,]}',
                b'{"url":"a"}'+b' '*32757,b'{"url":"a"}'+b' '*32758):
        yield raw
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-egress-contract-") as td:
        src=Path(td)/"main.rs";out=Path(td)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}",
            "--extern",f"serde_json={os.environ['VIDEOROLL_SERDE_JSON_RLIB']}",
            "--extern",f"serde={os.environ['VIDEOROLL_SERDE_RLIB']}",
            "--extern",f"http={os.environ['VIDEOROLL_HTTP_RLIB']}","-o",str(out)],check=True)
        count=0
        for raw in vectors():
            want=json.loads(subprocess.check_output([str(out)],input=raw))
            got=json.loads(subprocess.check_output([str(C)],input=raw))
            assert want==got,(raw[:180],want,got)
            count+=1
        # Separate conservative projection never becomes transport admission.
        # Inspect ALL original Connection values, even discarded duplicate
        # keys or entries beyond the original BTreeMap 16-entry iteration.
        safe_vectors=[
            (body({"url":"a","headers":{"Accept":"a","User-Agent":"u","Accept-Language":"l","Connection":" ACCEPT, user-agent ","X-Api-Key":"synthetic","keep-alive":"synthetic","trailer":"synthetic"}}),{"accept-language":"l"}),
            (b'{"url":"a","headers":{"Connection":"accept","Connection":"user-agent","Accept-Language":"l"}}',{"accept-language":"l"}),
            (body({"url":"a","headers":{**{f" A{i:02}":"ok" for i in range(16)},"connection":"accept"}}),{"user-agent":"VideoRoll-Egress-Gateway/1.0"}),
            (body({"url":"a","headers":{"accept-language":"🙂"*400}}),{"accept":"application/json, text/html;q=0.9, text/plain;q=0.8, */*;q=0.1","user-agent":"VideoRoll-Egress-Gateway/1.0"}),
        ]
        for raw,want in safe_vectors:
            got=json.loads(subprocess.check_output([str(C),"--safe"],input=raw))
            assert got["status"]==200 and got["headers"]==want,(raw[:150],got,want)
        print(f"PASS {len(safe_vectors)} conservative hop-by-hop nomination/allowlist/byte-bound guards")
        print(f"PASS {count} actual Rust/C original typed request + header projection vectors (offline only)")
if __name__=="__main__":main()
