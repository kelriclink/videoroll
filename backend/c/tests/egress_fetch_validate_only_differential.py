#!/usr/bin/env python3
"""Offline typed FetchRequest + original target/IP policy comparison.
No endpoint(), DNS, HTTP, socket, actual network or production ingress.
501 is explicit validation-only result in both oracle and C.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
from egress_fetch_contract_differential import REPO,RUST as CORE,body
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_egress_fetch_validate_only_test"
S=(REPO/"rust/src/egress_gateway_v1.rs").read_text()
TARGET=S[S.index("fn public_ip("):S.index("async fn endpoint(")]
a=CORE.index("fn run(body:")
RUST=CORE[:a]+r'''
use reqwest::Url;
use std::{net::IpAddr,str::FromStr};
''' + TARGET + CORE[a:]
start=RUST.index(" let h=request_headers(");end=RUST.index("\n}\nfn main()",start)
RUST=RUST[:start]+r'''
 let _=request_headers(&req.headers)?;
 let (_url,host,_port)=target(&req.url)?;
 if let Ok(ip)=IpAddr::from_str(host.trim_start_matches('[').trim_end_matches(']')){
    if !public_ip(ip){return Err(denied("egress DNS resolution returned a non-global address"));}
 }
 Err((StatusCode::NOT_IMPLEMENTED,"C egress fetch is not migrated yet"))
''' + RUST[end:]
def vectors():
    for url in ("https://synthetic.invalid/path","http://synthetic.invalid/path","HTTPS://synthetic.invalid/path",
                "https://synthetic.invalid:443/path","http://synthetic.invalid:80/path","https://synthetic.invalid/path?x=1",
                "http://8.8.8.8/","https://[2001:4860::8888]/","http://127.0.0.1/","http://10.2.3.4/",
                "http://169.254.169.254/latest/meta-data/","http://192.168.1.1/","http://172.16.0.1/","http://0.0.0.0/",
                "http://100.64.0.1/","http://198.51.100.2/","http://203.0.113.10/","http://224.0.0.1/",
                "http://255.255.255.255/","http://[::1]/","http://[fc00::1]/","http://[fe80::1]/",
                "http://[::ffff:127.0.0.1]/","http://[2001:db8::1]/","http://[2002::1]/","file:///etc/passwd",
                "ftp://synthetic.invalid/x","http://user:password@synthetic.invalid/","https://synthetic.invalid/#f",
                "http://synthetic.invalid:18098/x","https://synthetic.invalid:444/x",""):
        yield body({"url":url})
    for extra in ({"timeout":61},{"timeout":.099},{"timeout":"a"},{"max_bytes":0},{"max_bytes":-1},{"max_bytes":2000001},
                  {"redirects":6},{"redirects":256},{"headers":{"x":"abc\0"}},{"headers":{"x":"one\r\ntwo"}},
                  {"headers":{"cookie":"synthetic\r\n","authorization":"synthetic","accept-language":"zh-CN"}},
                  {"headers":{"X-Safe":"synthetic"}},{"headers":{"x":1}}):
        yield body(dict(url="https://synthetic.invalid",**extra))
    for raw in (b"",b"{",b'{"url":"a","url":"b"}',b'{"url":1}',b'{"url":"a","max_bytes":-0}',
                b'{"url":"https://synthetic.invalid"}'+b" "*32769):
        yield raw
# Intentional strict C differences; assert both original pure-policy
# result and C exact rejection reason, never silently accept mismatch.
DIVERGENT=[
 ("http://localhost/",501,"C egress fetch is not migrated yet","egress URL has an invalid hostname"),
 ("http://127.1/",403,"egress DNS resolution returned a non-global address","egress URL has an invalid hostname"),
 ("http://0x7f000001/",403,"egress DNS resolution returned a non-global address","egress URL has an invalid hostname"),
 ("https://synthetic.invalid:0443/",501,"C egress fetch is not migrated yet","egress URL port is not allowed"),
 ("https://synthetic.invalid/路径",501,"C egress fetch is not migrated yet","egress URL is invalid"),
 (" https://synthetic.invalid/",501,"C egress fetch is not migrated yet","egress URL is invalid"),
 ("https://synthetic%2einvalid/",501,"C egress fetch is not migrated yet","egress URL has an invalid hostname"),
 ("https://[3fff::1]/",501,"C egress fetch is not migrated yet","egress DNS resolution returned a non-global address"),
]
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-egress-validation-") as td:
        src=Path(td)/"main.rs";out=Path(td)/"oracle";src.write_text(RUST)
        keys=("SERDE_JSON","SERDE","HTTP","REQWEST","IPNET")
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}",
                        *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in keys],"-o",str(out)],check=True)
        def compare(raw):
            want=json.loads(subprocess.check_output([str(out)],input=raw));got=json.loads(subprocess.check_output([str(C)],input=raw))
            return want,got
        count=0
        for raw in vectors():
            want,got=compare(raw);assert want==got,(raw[:180],want,got);count+=1
        for url,code,detail,c_detail in DIVERGENT:
            want,got=compare(body({"url":url}))
            assert want=={"status":code,"detail":detail} and got=={"status":403,"detail":c_detail},(url,want,got)
        print(f"PASS {count} exact original typed/target/IP policy validation outcomes + {len(DIVERGENT)} explicit conservative no-DNS refusals; allowed501 only")
if __name__=="__main__":main()
