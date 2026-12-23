#!/usr/bin/env python3
"""Private TLS fixture with original Rust target/fetch/client behavior.
Two explicit test injections only: fixed allowed synthetic hostname -> numeric
loopback endpoint on default 443, and synthetic trusted CA. No arbitrary DNS,
public endpoint, actual credentials, production HTTP route or TLS relaxation.
"""
import json,os,socket,ssl,subprocess,sys,tempfile,threading,time
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
from pathlib import Path
from egress_fetch_loopback_differential import REPO,RUST as ORIGINAL_RUST
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_egress_fetch_loopback_test"
BASE="https://synthetic.invalid"
WRONG="https://wrong.synthetic.invalid"
a=ORIGINAL_RUST.index("async fn endpoint(");b=ORIGINAL_RUST.index("fn request_headers(",a)
RUST=ORIGINAL_RUST[:a]+'''
async fn endpoint(host:&str,port:u16)->Result<IpAddr,Failure>{
 if port!=443 || !matches!(host,"synthetic.invalid"|"wrong.synthetic.invalid"){
    return Err(denied("egress URL port is not allowed"));
 }
 Ok(IpAddr::V4(std::net::Ipv4Addr::LOCALHOST))
}
'''+ORIGINAL_RUST[b:]
needle=".resolve(&host, SocketAddr::new(ip, port))"
assert RUST.count(needle)==1
RUST=RUST.replace(needle,needle+'''
            .add_root_certificate(reqwest::Certificate::from_pem(
                &std::fs::read(std::env::var("VR_TLS_FIXTURE_CA").expect("fixture CA")).expect("fixture CA")
            ).expect("fixture CA"))
''')
RUST=RUST.replace(",ToSocketAddrs","")
RUST=RUST.replace('assert!(req.url.starts_with("http://127.0.0.1:18098/"));',
                  'assert!(req.url.starts_with("https://synthetic.invalid/") || req.url.starts_with("https://wrong.synthetic.invalid/"));')
class Mock(BaseHTTPRequestHandler):
    protocol_version="HTTP/1.1"
    visits=[];lock=threading.Lock()
    def do_GET(self):
        assert self.client_address[0]=="127.0.0.1" and self.connection.getsockname()==("127.0.0.1",443)
        with self.lock:self.visits.append((self.path,self.headers.get("Host")))
        code=200;mime="text/plain";data=b"synthetic TLS";location=None
        if self.path=="/echo":
            mime="application/json";data=json.dumps({k:self.headers.get(k) for k in ("host","cookie","authorization","accept-language","x-videoroll-internal-token")}).encode()
        elif self.path=="/rate-limit":code=429;data=b"synthetic rate limited"
        elif self.path=="/long":data=b"x"*5000
        elif self.path=="/redirect":code=302;location="/echo";data=b""
        elif self.path=="/redirect-tls-valid":code=302;location=BASE+"/plain";data=b""
        elif self.path=="/redirect-tls-wrong":code=302;location=WRONG+"/plain";data=b""
        elif self.path=="/redirect-tls-port":code=302;location=BASE+":444/plain";data=b""
        elif self.path=="/redirect-tls-scheme":code=302;location="http://synthetic.invalid/plain";data=b""
        elif self.path=="/redirect-tls-other":code=302;location="https://other.synthetic.invalid/plain";data=b""
        elif self.path=="/redirect-tls-slow":code=302;location="/plain";data=b"ignored"
        self.send_response_only(code)
        self.send_header("Date","Wed, 23 Dec 2026 00:00:00 GMT")
        self.send_header("Server","Synthetic TLS only")
        self.send_header("Content-Type",mime)
        if location is not None:self.send_header("Location",location)
        if code==429:
            self.send_header("Retry-After","7");self.send_header("X-Evidence","one");self.send_header("X-Evidence","caf\xe9")
        self.send_header("Content-Length",str(len(data)));self.end_headers()
        try:self.wfile.write(data)
        except (BrokenPipeError,ConnectionResetError,ssl.SSLError):pass
    def handle(self):
        try:super().handle()
        except (BrokenPipeError,ConnectionResetError,ssl.SSLError):pass
    def log_message(self,*args):pass
def certificates(root):
    def run(*args):subprocess.run(["openssl",*args],cwd=root,check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    for name in ("ca","other-ca"):
        run("req","-x509","-newkey","rsa:2048","-nodes","-days","2","-subj","/CN=Synthetic "+name,
            "-addext","basicConstraints=critical,CA:TRUE","-addext","keyUsage=critical,keyCertSign,cRLSign",
            "-keyout",name+".key","-out",name+".pem")
    run("req","-newkey","rsa:2048","-nodes","-subj","/CN=synthetic.invalid","-keyout","server.key","-out","server.csr")
    (root/"ext.cnf").write_text("basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\nsubjectAltName=DNS:synthetic.invalid\n")
    run("x509","-req","-in","server.csr","-CA","ca.pem","-CAkey","ca.key","-CAcreateserial","-days","2",
        "-extfile","ext.cnf","-out","server.pem")
    (root/".vr_tls_fixture").write_text("synthetic-only")
def inside(root,rust,c,parent):
    ns=os.readlink("/proc/self/ns/net");assert ns!=parent
    subprocess.run(["/usr/sbin/ip","link","set","lo","up"],check=True)
    assert [x[1] for x in socket.if_nameindex()]==["lo"]
    sni=[];lock=threading.Lock()
    ctx=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(str(root/"server.pem"),str(root/"server.key"))
    def on_sni(ssl_socket,name,context):
        with lock:sni.append(name)
    ctx.set_servername_callback(on_sni)
    upstream=ThreadingHTTPServer(("127.0.0.1",443),Mock)
    upstream.socket=ctx.wrap_socket(upstream.socket,server_side=True)
    thread=threading.Thread(target=upstream.serve_forever,daemon=True);thread.start()
    env={"HTTP_PROXY":"http://127.0.0.1:1","HTTPS_PROXY":"http://127.0.0.1:1","ALL_PROXY":"http://127.0.0.1:1",
         "CURL_CA_BUNDLE":str(root/"other-ca.pem"),"SSL_CERT_FILE":str(root/"other-ca.pem"),"SSL_CERT_DIR":str(root/"absent")}
    try:
        cases=[
            (BASE+"/plain",{},"ca.pem",["synthetic.invalid"],[("/plain","synthetic.invalid")]),
            (BASE+"/echo",{"headers":{"cookie":"synthetic","authorization":"synthetic","accept-language":"zh-CN","x-videoroll-internal-token":"synthetic","host":"evil.invalid"}},"ca.pem",["synthetic.invalid"],[("/echo","synthetic.invalid")]),
            (BASE+"/long",{"max_bytes":50},"ca.pem",["synthetic.invalid"],[("/long","synthetic.invalid")]),
            (BASE+"/rate-limit",{},"ca.pem",["synthetic.invalid"],[("/rate-limit","synthetic.invalid")]),
            (BASE+"/redirect",{},"ca.pem",["synthetic.invalid"]*2,[("/redirect","synthetic.invalid"),("/echo","synthetic.invalid")]),
            (BASE+"/redirect-tls-valid",{},"ca.pem",["synthetic.invalid"]*2,[("/redirect-tls-valid","synthetic.invalid"),("/plain","synthetic.invalid")]),
            (BASE+"/redirect-tls-wrong",{},"ca.pem",["synthetic.invalid","wrong.synthetic.invalid"],[("/redirect-tls-wrong","synthetic.invalid")]),
            (BASE+"/redirect-tls-port",{},"ca.pem",["synthetic.invalid"],[("/redirect-tls-port","synthetic.invalid")]),
            (BASE+"/redirect-tls-scheme",{},"ca.pem",["synthetic.invalid"],[("/redirect-tls-scheme","synthetic.invalid")]),
            (BASE+"/redirect-tls-other",{},"ca.pem",["synthetic.invalid"],[("/redirect-tls-other","synthetic.invalid")]),
            (WRONG+"/plain",{},"ca.pem",["wrong.synthetic.invalid"],[]),
            (BASE+"/plain",{},"other-ca.pem",["synthetic.invalid"],[]),
            (BASE+"/redirect",{"redirects":0},"ca.pem",["synthetic.invalid"],[("/redirect","synthetic.invalid")]),
        ]
        for url,extra,ca,expected_sni,expected_visits in cases:
            raw=json.dumps(dict(url=url,**extra)).encode();env["VR_TLS_FIXTURE_CA"]=str(root/ca)
            mark_sni=len(sni);mark_visits=len(Mock.visits)
            want=json.loads(subprocess.check_output([str(rust)],input=raw,env=env,timeout=5))
            assert sni[mark_sni:]==expected_sni and Mock.visits[mark_visits:]==expected_visits,(url,"Rust",sni[mark_sni:],Mock.visits[mark_visits:])
            mark_sni=len(sni);mark_visits=len(Mock.visits)
            got=json.loads(subprocess.check_output([str(c),"--tls-fixture-only",parent,ns,str(root),ca],input=raw,env=env,timeout=5))
            assert got==want,(url,ca,want,got)
            assert sni[mark_sni:]==expected_sni and Mock.visits[mark_visits:]==expected_visits,(url,"C",sni[mark_sni:],Mock.visits[mark_visits:])
            if url in (WRONG+"/plain",BASE+"/redirect-tls-wrong") or ca=="other-ca.pem":assert got["status"]==502
        before=(len(sni),len(Mock.visits))
        for bad in ("http://synthetic.invalid/plain",BASE+":444/plain","https://other.synthetic.invalid/plain",
                    "https://127.0.0.1/plain","https://user@synthetic.invalid/plain",BASE+"/plain#frag",
                    BASE+"/../plain",BASE+"/plain?unexpected=1"):
            got=json.loads(subprocess.check_output([str(c),"--tls-fixture-only",parent,ns,str(root),"ca.pem"],input=json.dumps({"url":bad}).encode(),env=env))
            assert got["status"]==403
        # Trust root guards refuse before any TLS/socket activity.
        marker=root/".vr_tls_fixture";marker.unlink()
        command=[str(c),"--tls-fixture-only",parent,ns,str(root),"ca.pem"]
        assert subprocess.run(command,input=b'{}',env=env,capture_output=True).returncode==2
        marker.write_text("synthetic-only")
        (root/"ca.pem").rename(root/"real-ca.pem");(root/"ca.pem").symlink_to(root/"real-ca.pem")
        assert subprocess.run(command,input=b'{}',env=env,capture_output=True).returncode==2
        assert subprocess.run([str(c),"--tls-fixture-only",ns,ns,str(root),"ca.pem"],input=b'{}',env=env,capture_output=True).returncode==2
        assert (len(sni),len(Mock.visits))==before
    finally:upstream.shutdown();upstream.server_close();thread.join(3)
    print(f"PASS {len(cases)} original Rust client/C private TLS pin fixture results + exact SNI/Host/visit sequences, CA and hostname checks, redirect revalidation, 8 target/3 trust/namespace refusals with no handshake")
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-egress-tls-",dir="/tmp") as td:
        root=Path(td);certificates(root);src=root/"oracle.rs";out=root/"oracle";src.write_text(RUST)
        keys=(("serde_json","VIDEOROLL_SERDE_JSON_RLIB"),("serde","VIDEOROLL_SERDE_RLIB"),("http","VIDEOROLL_HTTP_RLIB"),
              ("base64","VIDEOROLL_BASE64_RLIB"),("tokio","VIDEOROLL_TOKIO_RLIB"),("reqwest","VIDEOROLL_REQWEST_RLIB"),("ipnet","VIDEOROLL_IPNET_RLIB"))
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}",
            *[f"--extern={k}={os.environ[e]}" for k,e in keys],"-o",str(out)],check=True)
        parent=os.readlink("/proc/self/ns/net")
        subprocess.run(["unshare","--user","--map-root-user","--net",sys.executable,str(Path(__file__).resolve()),
                        "--inside",str(root),str(out),str(C),parent],check=True)
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5])
    else:main()
