#!/usr/bin/env python3
"""Original response headers/content decisions/base64/chunk truncation,
pure C vs extracted Rust using synthetic responses, no HTTP/network.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_egress_fetch_response_test"
S=(REPO/"rust/src/egress_gateway_v1.rs").read_text()
FUN=S[S.index("fn content_type_ok("):S.index("async fn fetch(req:")].replace("reqwest::header","http::header")
DTO=S[S.index("#[derive(Serialize)]"):S.index("\n/// Conservative subset")]
BODY=S[S.index("        if redirect_status(code)"):S.index("    }\n    Err(denied(\"egress redirect limit exceeded\"))")]
BODY=BODY.replace("response\n                .headers()", "raw").replace("response.headers()", "raw").replace("reqwest::header","http::header")
BODY=BODY.replace('return Ok(FetchResponse {','return Ok(json!({"status":200,"response":FetchResponse {').replace('});','}}));',2)
start=BODY.index("            let next = url")
end=BODY.index("            continue;",start)+len("            continue;")
BODY=BODY[:start]+'            return Ok(json!({"status":0,"location":location}));'+BODY[end:]
BODY=BODY.replace("while let Some(chunk) = response.chunk().await.map_err(|_| failed())? {","for chunk in chunks {")
RUST=r'''
#![allow(dead_code)]
use serde::Serialize;
use serde_json::{Value,json};
use http::{HeaderName,HeaderValue,HeaderMap,StatusCode};
use std::{collections::BTreeMap,io::Read};
use base64::{Engine,engine::general_purpose::STANDARD};
''' + DTO + FUN + r'''
fn hex(s:&str)->Vec<u8>{(0..s.len()).step_by(2).map(|i|u8::from_str_radix(&s[i..i+2],16).unwrap()).collect()}
struct Req {max_bytes:usize,redirects:u8}
fn run(v:Value)->Result<Value,Failure>{
 let req=Req{max_bytes:v["limit"].as_u64().unwrap() as usize,redirects:v["redirects"].as_u64().unwrap() as u8};
 let code=v["code"].as_u64().unwrap() as u16;let hop=v["hop"].as_u64().unwrap() as u8;
 let current=v["url"].as_str().unwrap().to_owned();
 let mut map=HeaderMap::new();
 for field in v["headers"].as_array().unwrap(){
    let name=HeaderName::from_bytes(field[0].as_str().unwrap().as_bytes()).map_err(|_|failed())?;
    let value=HeaderValue::from_bytes(&hex(field[1].as_str().unwrap())).map_err(|_|failed())?;
    map.append(name,value);
 }
 let raw=&map;let headers=response_headers(raw);
 let chunks=v["chunks"].as_array().unwrap().iter().map(|v|hex(v.as_str().unwrap()));
''' + BODY + r'''
}
fn main(){
 let mut body=String::new();std::io::stdin().read_to_string(&mut body).unwrap();
 let input=serde_json::from_str(&body).unwrap();
 println!("{}",match run(input){Ok(v)=>v,Err((s,d))=>json!({"status":s.as_u16(),"detail":d})});
}
'''
def case(headers=None,chunks=None,code=200,limit=50,hop=0,redirects=5):
    if headers is None:headers=[("Content-Type",b"text/plain")]
    if chunks is None:chunks=[b"synthetic"]
    return {"code":code,"url":"https://synthetic.invalid/path","headers":[(k,v.hex()) for k,v in headers],
            "chunks":[b.hex() for b in chunks],"limit":limit,"hop":hop,"redirects":redirects}
def vectors():
    for mime in (b"text/plain",b"TeXt/HTML; charset=UTF-8",b"  text/plain \t; x=1",b"text/",
                 b"application/json",b"application/problem+json",b"+json",b"application/xml",b"application/xhtml+xml",
                 b"image/svg+xml",b"+xml",b"image/png",b"application/octet-stream",b"",b"\ttext/plain\t",b"\xfftext/plain",b"text/plain;\xff",
                 b"application/JSON\t",b"application/jsonx",b"\ntext/plain"):
        yield case(headers=[("Content-Type",mime)])
    yield case(headers=[])
    yield case(headers=[("content-type",b"image/png"),("Content-Type",b"text/plain")])
    yield case(headers=[("content-type",b"text/plain"),("Content-Type",b"image/png"),("x-evidence",b"one"),("X-Evidence",b"caf\xe9"),
                        ("X-Evidence",b"\xc3\xa9"),("x-evidence",b""),("x-evidence",bytes(range(128,256)))],code=429)
    yield case(headers=[("content-type",b"text/plain"),("x-evidence",b"\t"),("x-empty",b"")])
    yield case(headers=[("bad key",b"abc")])
    yield case(headers=[("Content-Type",b"text/plain"),("x-ctrl",b"\x00")])
    for code in (301,302,303,307,308,300,304,305,306,309,399,404,429,500):
        for location in (None,b"/next",b"",b"\xff",b"\t/next"):
            headers=[("content-type",b"text/plain")]
            if location is not None:headers.append(("Location",location))
            yield case(headers=headers,code=code)
    for hop,redirects in [(0,0),(1,1),(4,5),(5,5)]:
        yield case(headers=[("Location",b"/next"),("location",b"/ignored")],code=302,hop=hop,redirects=redirects)
    for chunks,limit in [([],1),([b""],1),([b"a"],1),([b"a",b""],1),([b"a",b"b"],1),
                         ([bytes(range(256))],255),([b"123",b"456",b"7"],6),([b"123",b"456",b""],6),
                         ([b"x"*1999999,b"y",b"z"],2000000),([b"x"*2000000],2000000)]:
        yield case(chunks=chunks,limit=limit)
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-egress-response-") as td:
        src=Path(td)/"main.rs";out=Path(td)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}",
            *[f"--extern={k}={os.environ[e]}" for k,e in (("serde_json","VIDEOROLL_SERDE_JSON_RLIB"),("serde","VIDEOROLL_SERDE_RLIB"),
                                                        ("http","VIDEOROLL_HTTP_RLIB"),("base64","VIDEOROLL_BASE64_RLIB"))],"-o",str(out)],check=True)
        count=0
        for v in vectors():
            raw=json.dumps(v).encode()
            want=json.loads(subprocess.check_output([str(out)],input=raw));got=json.loads(subprocess.check_output([str(C)],input=raw))
            assert want==got,(raw[:180],str(want)[:180],str(got)[:180]);count+=1
        for v in (case(headers=[("content-type",b"text/plain")]+[("x"+str(i),b"a") for i in range(256)]),
                  case(headers=[("content-type",b"text/plain"),("x",b"a"*131072)])):
            got=json.loads(subprocess.check_output([str(C)],input=json.dumps(v).encode()))
            assert got=={"status":502,"detail":"egress fetch failed"}
        print(f"PASS {count} exact original Rust/C response DTO/MIME/Latin1/redirect and chunk-limit vectors + 2 conservative header bounds")
if __name__=="__main__":main()
