#!/usr/bin/env python3
"""Real original Rust fetch and C restricted loopback-only fixture.
Private net namespace with sole lo, fixed synthetic 127.0.0.1:18098,
no public DNS, TLS, real account or production route.
"""
import json,os,socket,subprocess,sys,tempfile,threading,time
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_egress_fetch_loopback_test"
S=(REPO/"rust/src/egress_gateway_v1.rs").read_text()
SRC=S[S.index("const MAX_TIMEOUT:"):S.index("\n#[derive(Clone)]")]
SRC+=S[S.index("#[derive(Deserialize)]"):S.index("// Internal research adapter.")]
# Exact original fetch, target, endpoint and client policy with only the
# original test-loopback cfg. Test-only executable and harness guard.
RUST=r'''
#![allow(dead_code)]
use http::{HeaderName,HeaderValue,HeaderMap,StatusCode};
use base64::{Engine,engine::general_purpose::STANDARD};
use reqwest::{Client,Url,redirect::Policy};
use serde::{Deserialize,Serialize};
use serde_json::json;
use std::{collections::BTreeMap,net::{IpAddr,SocketAddr,ToSocketAddrs},str::FromStr,time::Duration,io::Read};
''' + SRC + r'''
async fn run() {
 let mut body=Vec::new();std::io::stdin().take(32769).read_to_end(&mut body).unwrap();
 let req:FetchRequest=serde_json::from_slice(&body).unwrap();
 assert!(req.url.starts_with("http://127.0.0.1:18098/"));
 let seconds=req.timeout;
 let result=tokio::time::timeout(Duration::from_secs_f64(seconds.min(60.0).max(0.1)),fetch(req)).await;
 let value=match result {
   Ok(Ok(response))=>json!({"status":200,"response":response}),
   Ok(Err((s,d)))=>json!({"status":s.as_u16(),"detail":d}),
   Err(_)=>json!({"status":502,"detail":"egress fetch failed"})
 };
 println!("{}",value);
}
fn main(){tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap().block_on(run());}
'''
BASE="http://127.0.0.1:18098"
class Mock(BaseHTTPRequestHandler):
    protocol_version="HTTP/1.1"
    visits=[];lock=threading.Lock()
    def do_GET(self):
        with self.lock:self.visits.append(self.path)
        code=200;mime="text/plain";data=b"synthetic plain original";location=None
        if self.path=="/echo":
            mime="application/json";data=json.dumps({k:self.headers.get(k) for k in ("cookie","authorization","accept-language","x-videoroll-internal-token")}).encode()
        elif self.path=="/long":data=b"x"*5000
        elif self.path=="/exact":data=b"x"*50
        elif self.path in ("/binary","/binary-slow"):mime="image/png";data=b"\x89PNG"
        elif self.path=="/rate-limit":code=429;data=b"synthetic rate limited"
        elif self.path=="/redirect":code=302;location="/echo";data=b""
        elif self.path=="/redirect-slow-payload":code=302;location="/plain";data=b"ignored"
        elif self.path=="/redirect-absolute":code=302;location=BASE+"/plain";data=b""
        elif self.path=="/redirect-private":code=302;location="http://127.0.0.2:18098/private";data=b""
        elif self.path=="/redirect-loop":code=302;location="/redirect-loop";data=b""
        elif self.path=="/redirect-missing":code=302;data=b"ignored";mime="image/png"
        elif self.path=="/slow-redirect":time.sleep(.08);code=302;location="/slow-body";data=b""
        elif self.path=="/slow-body":data=b"12345"
        elif self.path=="/slow-hold":time.sleep(2.0);data=b"synthetic hold"
        self.send_response_only(code)
        self.send_header("Date","Wed, 23 Dec 2026 00:00:00 GMT")
        self.send_header("Server","Synthetic-only")
        self.send_header("Content-Type",mime)
        if location is not None:self.send_header("Location",location)
        if code==429:
            self.send_header("Retry-After","7");self.send_header("X-Evidence","one");self.send_header("X-Evidence","caf\xe9")
        self.send_header("Content-Length",str(len(data)));self.end_headers()
        try:
            if self.path in ("/redirect-slow-payload","/binary-slow"):time.sleep(.6)
            if self.path=="/slow-body":
                for b in data:time.sleep(.06);self.wfile.write(bytes([b]));self.wfile.flush()
            else:self.wfile.write(data)
        except (BrokenPipeError,ConnectionResetError):pass
    def handle(self):
        try:super().handle()
        except ConnectionResetError:pass # expected header/body abort
    def log_message(self,*args):pass
def inside(rust,c,parent):
    ns=os.readlink("/proc/self/ns/net");assert ns!=parent
    subprocess.run(["/usr/sbin/ip","link","set","lo","up"],check=True)
    assert [x[1] for x in socket.if_nameindex()]==["lo"]
    upstream=ThreadingHTTPServer(("127.0.0.1",18098),Mock)
    thread=threading.Thread(target=upstream.serve_forever,daemon=True);thread.start()
    env={"VIDEOROLL_V2_TEST_EGRESS_LOOPBACK":"true","VIDEOROLL_V2_TEST_EGRESS_DB":"disposable",
         "HTTP_PROXY":"http://127.0.0.1:1","HTTPS_PROXY":"http://127.0.0.1:1","ALL_PROXY":"http://127.0.0.1:1"}
    try:
        for path,extra in [
           ("/plain",{}),("/echo",{"headers":{"cookie":"synthetic","authorization":"synthetic","accept-language":"zh-CN","x-videoroll-internal-token":"synthetic"}}),
           ("/long",{"max_bytes":50}),("/exact",{"max_bytes":50}),("/binary",{}),("/rate-limit",{}),
           ("/redirect",{}),("/redirect-absolute",{}),("/redirect-missing",{}),("/redirect",{"redirects":0}),
           ("/redirect-private",{}),("/redirect-loop",{"redirects":2}),("/slow-redirect",{"timeout":.18}),
           ("/slow-body",{"timeout":.1}),("/redirect-slow-payload",{"timeout":.2}),("/binary-slow",{"timeout":.2}),("/plain",{"timeout":61})]:
            raw=json.dumps(dict(url=BASE+path,**extra)).encode()
            mark=len(Mock.visits)
            before=time.monotonic();want=json.loads(subprocess.check_output([str(rust)],input=raw,env=env,timeout=5))
            rust_elapsed=time.monotonic()-before
            rust_visits=Mock.visits[mark:];mark=len(Mock.visits)
            before=time.monotonic();got=json.loads(subprocess.check_output([str(c),"--fixture-only",parent,ns],input=raw,env=env,timeout=5))
            elapsed=time.monotonic()-before
            assert want==got,(path,want,got)
            assert Mock.visits[mark:]==rust_visits,(path,rust_visits,Mock.visits[mark:])
            if path.startswith("/slow") or path.endswith("-slow") or path.endswith("slow-payload"):assert elapsed<1.0 and rust_elapsed<1.0
        visits=len(Mock.visits)
        for bad in ("http://127.0.0.2:18098/plain","http://127.0.0.1:18097/plain",
                    "http://127.0.0.1:18098/unknown","http://127.0.0.1:18098/../../plain",
                    "https://127.0.0.1:18098/plain","http://synthetic.invalid/plain"):
            got=json.loads(subprocess.check_output([str(c),"--fixture-only",parent,ns],input=json.dumps({"url":bad}).encode(),env=env))
            assert got["status"]==403
        assert len(Mock.visits)==visits and "/private" not in Mock.visits
        denied=subprocess.run([str(c),"--fixture-only",ns,ns],input=b'{}',env=env,capture_output=True)
        assert denied.returncode==2 and len(Mock.visits)==visits
    finally:upstream.shutdown();upstream.server_close();thread.join(3)
    print("PASS 17 actual original Rust/C fixed mock HTTP fetch fixtures, redirect, truncation, Latin-1, headers, proxy disabled and total timeout; 6 target denials + namespace guard no dial")
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-egress-loopback-") as td:
        src=Path(td)/"main.rs";out=Path(td)/"oracle";src.write_text(RUST)
        keys=(("serde_json","VIDEOROLL_SERDE_JSON_RLIB"),("serde","VIDEOROLL_SERDE_RLIB"),("http","VIDEOROLL_HTTP_RLIB"),
              ("base64","VIDEOROLL_BASE64_RLIB"),("tokio","VIDEOROLL_TOKIO_RLIB"),("reqwest","VIDEOROLL_REQWEST_RLIB"),("ipnet","VIDEOROLL_IPNET_RLIB"))
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}",
            "--cfg",'feature="egress-test-loopback"',*[f"--extern={k}={os.environ[e]}" for k,e in keys],"-o",str(out)],check=True)
        parent=os.readlink("/proc/self/ns/net")
        subprocess.run(["unshare","--user","--map-root-user","--net",sys.executable,str(Path(__file__).resolve()),
                        "--inside",str(out),str(C),parent],check=True)
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),sys.argv[4])
    else:main()
