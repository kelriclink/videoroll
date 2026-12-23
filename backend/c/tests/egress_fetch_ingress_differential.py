#!/usr/bin/env python3
"""Standalone original axum /fetch vs C test-only LWS ingress.
Private user/net namespace, synthetic HMAC and upstream numeric loopback,
no real credentials/network/default live mode.
"""
import concurrent.futures,hashlib,hmac,http.client,json,os,socket,subprocess,sys,tempfile,threading,time
from http.server import ThreadingHTTPServer
from pathlib import Path
from egress_fetch_loopback_differential import REPO,Mock,RUST as CORE
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_egress_fetch_ingress_test"
S=(REPO/"rust/src/egress_gateway_v1.rs").read_text()
SECRET="isolated-egress-secret-with-no-production-access"
TOKEN="v1."+hmac.new(SECRET.encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()
BASE="http://127.0.0.1:18098"
STATE=S[S.index("const AUTH_HEADER:"):S.index("#[derive(Deserialize)]")]
STATE=STATE[:STATE.index("const MAX_TIMEOUT:")]+STATE[STATE.index("#[derive(Clone)]"):]
ROUTER=S[S.index("async fn health()"):S.index("#[cfg(test)]\nmod tests")]
RUST=CORE[:CORE.index("async fn run()")].replace(",io::Read","")+r'''
use axum::{Json,Router,body::{Body,to_bytes},extract::Request,routing::{get,post}};
use hmac::{Hmac,Mac};
use sha2::Sha256;
use subtle::ConstantTimeEq;
''' + STATE + ROUTER + r'''
async fn run(){
 let state=EgressState::from_secret("isolated-egress-secret-with-no-production-access").unwrap();
 let listener=tokio::net::TcpListener::bind("127.0.0.1:18197").await.unwrap();
 axum::serve(listener,router(state)).await.unwrap();
}
fn main(){tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap().block_on(run());}
'''
def payload(path="/plain",**extra):return json.dumps(dict(url=BASE+path,**extra),separators=(",",":")).encode()
def call(port,method="POST",path="/fetch",raw=None,token=TOKEN,content_type="application/json"):
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=15)
    headers={}
    if content_type is not None:headers["Content-Type"]=content_type
    if token is not None:headers["X-Videoroll-Internal-Token"]=token
    try:
        conn.request(method,path,body=raw,headers=headers);r=conn.getresponse();data=r.read()
        return r.status,json.loads(data) if data and r.getheader("Content-Type","").startswith("application/json") else data
    finally:conn.close()
def raw_call(port,request):
    sock=socket.create_connection(("127.0.0.1",port),timeout=15)
    try:
        sock.sendall(request)
        r=http.client.HTTPResponse(sock);r.begin();data=r.read()
        return r.status,json.loads(data) if data and r.getheader("Content-Type","").startswith("application/json") else data
    except (OSError,http.client.HTTPException):return None
    finally:sock.close()
def packet(auth,body,extra=b"",path=b"/fetch"):
    return (b"POST "+path+b" HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"+
            auth+extra+b"Content-Length: "+str(len(body)).encode()+b"\r\n\r\n"+body)
def wait_health(port,process):
    for _ in range(100):
        assert process.poll() is None
        try:
            if call(port,"GET","/health",token=None)==(200,{"status":"ok"}):return
        except OSError:pass
        time.sleep(.03)
    raise AssertionError("listener absent")
def inside(root,rust,c,parent):
    ns=os.readlink("/proc/self/ns/net");assert ns!=parent
    subprocess.run(["/usr/sbin/ip","link","set","lo","up"],check=True)
    assert [x[1] for x in socket.if_nameindex()]==["lo"]
    upstream=ThreadingHTTPServer(("127.0.0.1",18098),Mock)
    thread=threading.Thread(target=upstream.serve_forever,daemon=True);thread.start()
    env={"VIDEOROLL_V2_TEST_EGRESS_LOOPBACK":"true","VIDEOROLL_V2_TEST_EGRESS_DB":"disposable",
         "HTTP_PROXY":"http://127.0.0.1:1","HTTPS_PROXY":"http://127.0.0.1:1","ALL_PROXY":"http://127.0.0.1:1"}
    with (root/"rust.log").open("wb") as rl,(root/"c.log").open("wb") as cl:
        rp=subprocess.Popen([str(rust)],env=env,stdout=rl,stderr=rl)
        cp=subprocess.Popen([str(c),"--fixture-only",parent,ns],env=env,stdout=cl,stderr=cl)
        try:
            wait_health(18197,rp);wait_health(18198,cp)
            cases=[
                ("GET","/health",None,None,None),("HEAD","/health",None,None,None),
                ("GET","/fetch",None,None,None),("POST","/health",b"x",None,None),
                ("GET","/missing",None,None,None),
                ("POST","/fetch",payload(),None,"application/json"),("POST","/fetch",payload(),"bad","application/json"),
                ("POST","/fetch",payload(),"","application/json"),
                ("POST","/fetch",payload()," "+TOKEN+"\t","application/json"),
                ("POST","/fetch",payload(),TOKEN,None),("POST","/fetch",payload(),TOKEN,"text/plain"),
                ("POST","/fetch",payload("/binary"),TOKEN,"application/json"),
                ("POST","/fetch",payload("/long",max_bytes=50),TOKEN,"application/json"),
                ("POST","/fetch",payload("/redirect"),TOKEN,"application/json"),
                ("POST","/fetch",payload("/echo",headers={"cookie":"synthetic","authorization":"synthetic","accept-language":"zh-CN"}),TOKEN,"application/json"),
                ("POST","/fetch",b"",TOKEN,"application/json"),("POST","/fetch",b"{",TOKEN,"application/json"),
                ("POST","/fetch",b'{"url":"a","url":"b"}',TOKEN,"application/json"),
                ("POST","/fetch",b'{"url":""}',TOKEN,"application/json"),
                ("POST","/fetch",payload(timeout=61),TOKEN,"application/json"),
                ("POST","/fetch",payload(headers={"x-bad":"one\r\ntwo"}),TOKEN,"application/json"),
                ("POST","/fetch",payload()+b" "*(32768-len(payload())),TOKEN,"application/json"),
                ("POST","/fetch",payload()+b" "*(32769-len(payload())),TOKEN,"application/json"),
                ("POST","/fetch",b"x"*32769,None,"application/json"),
                ("POST","/fetch",b"x"*32769,"bad","application/json"),
            ]
            for method,path,raw,token,mime in cases:
                mark=len(Mock.visits);want=call(18197,method,path,raw,token,mime);rv=Mock.visits[mark:]
                mark=len(Mock.visits)
                try:got=call(18198,method,path,raw,token,mime)
                except Exception as e:raise AssertionError((method,path,len(raw or b""),token and token[:4],want,(root/"c.log").read_text()[-2000:])) from e
                cv=Mock.visits[mark:]
                assert got==want and rv==cv,(method,path,len(raw or b""),token and token[:4],want,got,rv,cv)
            print(f"PASS {len(cases)} paired real ingress methods/auth/body/MIME/limits and upstream visits")
            # Raw malformed headers: valid token must not be allowed with
            # embedded NUL, obs-text, or invalid prefix. Parser disconnect
            # is acceptable where the original returns 400/403.
            for auth in (b"X-Videoroll-Internal-Token: "+TOKEN.encode()+b"\x00suffix\r\n",
                         b"X-Videoroll-Internal-Token: "+TOKEN.encode()+b"\xff\r\n",
                         b"X-Videoroll-Internal-Token: bad\r\nX-Videoroll-Internal-Token: "+TOKEN.encode()+b"\r\n"):
                before=len(Mock.visits)
                want=raw_call(18197,packet(auth,payload()));got=raw_call(18198,packet(auth,payload()))
                assert (want is None or want[0]>=400) and (got is None or got[0]>=400) and len(Mock.visits)==before,(auth[:40],want,got)
            # Duplicate valid-first original accepts; fixture conservatively
            # rejects any duplicate to avoid an uninspectable later value.
            auth=b"X-Videoroll-Internal-Token: "+TOKEN.encode()+b"\r\nX-Videoroll-Internal-Token: bad\r\n"
            want=raw_call(18197,packet(auth,payload()));got=raw_call(18198,packet(auth,payload()))
            assert want[0]==200 and got==(403,{"detail":"invalid internal service credentials"}),(want,got)
            for tail in (b"bad\x00suffix",b"bad\xff",b"",TOKEN.encode()):
                auth=b"X-Videoroll-Internal-Token: "+TOKEN.encode()+b"\r\nX-Videoroll-Internal-Token: "+tail+b"\r\n"
                before=len(Mock.visits);got=raw_call(18198,packet(auth,payload()))
                assert (got is None or got[0]>=400) and len(Mock.visits)==before,(tail,got)
            print("PASS raw NUL/obs-text/duplicate first/later fail-closed auth cases")
            auth=b"X-Videoroll-Internal-Token: "+TOKEN.encode()+b"\r\n"
            before=len(Mock.visits)
            for extra in (b"Content-Length: "+str(len(payload())).encode()+b"\r\n",
                          b"Content-Length: 1\r\n",b"Transfer-Encoding: chunked\r\n"):
                got=raw_call(18198,packet(auth,payload(),extra=extra))
                assert (got is None or got[0]>=400) and len(Mock.visits)==before,(extra,got)
            # Rejected first request + pipelined authenticated second:
            # first response MUST advertise close and never dispatch second.
            for first in (packet(b"X-Videoroll-Internal-Token: bad\r\n",payload()),
                          packet(auth,b"{"),
                          b"GET /fetch HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n",
                          b"GET /missing HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n"):
                sock=socket.create_connection(("127.0.0.1",18198),timeout=3)
                try:
                    sock.sendall(first.replace(b"Connection: close",b"Connection: keep-alive")+packet(auth,payload()))
                    response=b""
                    while True:
                        try:part=sock.recv(65536)
                        except ConnectionResetError:break
                        if not part:break
                        response+=part
                    assert response.count(b"HTTP/1.1")==1 and b"connection: close" in response.lower() and len(Mock.visits)==before,response[:300]
                finally:sock.close()
            print("PASS duplicate CL/CL+TE rejection and pipelined rejected-first close (no second dispatch)")
            raw=payload()
            chunks=b"".join(f"{len(part):x}\r\n".encode()+part+b"\r\n" for part in (raw[:11],raw[11:]))+b"0\r\n\r\n"
            request=(b"POST /fetch HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nX-Videoroll-Internal-Token: "+
                     TOKEN.encode()+b"\r\nTransfer-Encoding: chunked\r\n\r\n"+chunks)
            before=len(Mock.visits);want=raw_call(18197,request);got=raw_call(18198,request)
            assert want[0]==200 and got==(501,{"detail":"fixture transfer-encoding is unsupported"}) and len(Mock.visits)==before+1
            print("BLOCKER original chunked 200, fixture explicit 501; no C dial",flush=True)
            before=len(Mock.visits)
            for path in (b"/%66etch",b"/bogus/../fetch",b"/fetch%3Fanything"):
                req=packet(b"X-Videoroll-Internal-Token: "+TOKEN.encode()+b"\r\n",b"{",path=path)
                want=raw_call(18197,req);got=raw_call(18198,req)
                assert want==(404,b"")
                expected=(404,b"") if path==b"/fetch%3Fanything" else (422,{"detail":"invalid egress request JSON"})
                assert got==expected,(path,want,got)
            print("BLOCKER raw percent/dot aliases normalized before LWS callback; invalid body probe never dialed",flush=True)
            assert len(Mock.visits)==before
            for args in ([str(c),"--fixture-only",ns,ns],[str(c),"--live",parent,ns],[str(c)]):
                assert subprocess.run(args,env=env,capture_output=True,timeout=3).returncode==2

            # Both original and C body deadline measured concurrently;
            # body must not reach upstream if incomplete.
            def incomplete(port):
                sock=socket.create_connection(("127.0.0.1",port),timeout=14);start=time.monotonic()
                try:
                    sock.sendall((f"POST /fetch HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Videoroll-Internal-Token: {TOKEN}\r\nContent-Length: 100\r\nConnection: close\r\n\r\n{{").encode())
                    r=http.client.HTTPResponse(sock);r.begin();body=json.loads(r.read());return (r.status,body),time.monotonic()-start
                finally:sock.close()
            before=len(Mock.visits)
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                a=pool.submit(incomplete,18197);b=pool.submit(incomplete,18198)
                want,rt=a.result(timeout=15);got,ct=b.result(timeout=15)
            assert want==got==(408,{"detail":"egress request body deadline exceeded"}) and 9.5<rt<12 and 9.5<ct<12
            assert len(Mock.visits)==before
            print("PASS original and C 10s incomplete body deadline")
            # Eight incomplete authenticated bodies consume bounded slots;
            # ninth fails closed without allocating or entering transport.
            peers=[]
            try:
                for i in range(8):
                    peer=socket.create_connection(("127.0.0.1",18198),timeout=2);peers.append(peer)
                    peer.sendall((f"POST /fetch HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Videoroll-Internal-Token: {TOKEN}\r\nContent-Length: 100\r\n\r\n{{").encode())
                time.sleep(.12)
                assert call(18198,"GET","/health")== (200,{"status":"ok"})
                assert call(18198,raw=payload())==(503,{"detail":"synthetic fixture body admission busy"})
            finally:
                for peer in peers:peer.close()
            for _ in range(50):
                if call(18198,raw=payload())[0]==200:break
                time.sleep(.02)
            else:raise AssertionError("body slots not released")
            print("PASS C bounded eight body slots and disconnect admission release")
            # C-specific bounded fixture admission and off-loop health.
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                mark=len(Mock.visits)
                jobs=[pool.submit(call,18198,"POST","/fetch",payload("/slow-hold",timeout=5)) for _ in range(4)]
                for _ in range(100):
                    if len(Mock.visits)>=mark+4:break
                    time.sleep(.02)
                else:raise AssertionError("four workers not active")
                start=time.monotonic();assert call(18198,"GET","/health")== (200,{"status":"ok"}) and time.monotonic()-start<.5
                assert call(18198,raw=payload())[0]==503
                assert all(f.result(timeout=6)[0]==200 for f in jobs)
            # Disconnect active request then shutdown must drain bounded worker.
            sock=socket.create_connection(("127.0.0.1",18198),timeout=3)
            mark=len(Mock.visits);sock.sendall(packet(b"X-Videoroll-Internal-Token: "+TOKEN.encode()+b"\r\n",payload("/slow-hold",timeout=20)))
            for _ in range(100):
                if len(Mock.visits)>mark:break
                time.sleep(.02)
            else:raise AssertionError("worker not active")
            sock.close();start=time.monotonic();cp.terminate()
            assert cp.wait(timeout=6)==0 and time.monotonic()-start<5.5
            print("PASS C bounded four worker admissions, responsive health, disconnect and active shutdown")
        finally:
            for proc in (rp,cp):
                if proc.poll() is None:proc.terminate()
                try:proc.wait(timeout=7)
                except subprocess.TimeoutExpired:proc.kill();proc.wait()
            upstream.shutdown();upstream.server_close();thread.join(3)
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-egress-ingress-",dir="/tmp") as td:
        root=Path(td);src=root/"oracle.rs";out=root/"oracle";src.write_text(RUST)
        names=("SERDE_JSON","SERDE","HTTP","BASE64","TOKIO","REQWEST","IPNET","AXUM","HMAC","SHA2","SUBTLE","HEX")
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}",
                        "--cfg",'feature="egress-test-loopback"',
                        *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in names],"-o",str(out)],check=True)
        parent=os.readlink("/proc/self/ns/net")
        subprocess.run(["unshare","--user","--map-root-user","--net",sys.executable,str(Path(__file__).resolve()),
                        "--inside",str(root),str(out),str(C),parent],check=True)
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5])
    else:main()
