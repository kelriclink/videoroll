#!/usr/bin/env python3
"""Installed libevent 2.1.x capability probe. Private loopback only.
No service dispatch or auth implementation. Actual original Axum ingress
oracle from neighboring fixture provides request-target and auth timing.
"""
import http.client,json,os,select,socket,subprocess,sys,tempfile,threading,time
from http.server import ThreadingHTTPServer
from pathlib import Path
from egress_fetch_ingress_differential import REPO,RUST,TOKEN,payload
from egress_fetch_loopback_differential import Mock
RAW_SOURCE=Path(__file__).with_suffix(".c")
def raw(port,request):
    sock=socket.create_connection(("127.0.0.1",port),timeout=5)
    try:
        sock.sendall(request);r=http.client.HTTPResponse(sock);r.begin();data=r.read()
        return r.status,json.loads(data) if data and r.getheader("Content-Type","").startswith("application/json") else data
    except (OSError,http.client.HTTPException):return None
    finally:sock.close()
def request(path,body=b"{",headers=b"",marker=True):
    token=b"X-Videoroll-Internal-Token: synthetic-marker\r\n" if marker else b""
    return (b"POST "+path+b" HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"+
            token+headers+b"Content-Length: "+str(len(body)).encode()+b"\r\n\r\n"+body)
def ready(port,process):
    for _ in range(100):
        assert process.poll() is None
        try:
            x=raw(port,b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
            if x is not None:return
        except OSError:pass
        time.sleep(.02)
    raise AssertionError("listener absent")
def inside(root,rust,probe,parent):
    ns=os.readlink("/proc/self/ns/net");assert ns!=parent
    subprocess.run(["/usr/sbin/ip","link","set","lo","up"],check=True)
    assert [x[1] for x in socket.if_nameindex()]==["lo"]
    upstream=ThreadingHTTPServer(("127.0.0.1",18098),Mock)
    th=threading.Thread(target=upstream.serve_forever,daemon=True);th.start()
    env={"VIDEOROLL_V2_TEST_EGRESS_LOOPBACK":"true","VIDEOROLL_V2_TEST_EGRESS_DB":"disposable",
         "ASAN_OPTIONS":"detect_leaks=1:halt_on_error=1","UBSAN_OPTIONS":"halt_on_error=1"}
    with (root/"rust.log").open("wb") as rl,(root/"probe.log").open("wb") as pl:
        rp=subprocess.Popen([str(rust)],stdout=rl,stderr=rl,env=env)
        cp=subprocess.Popen([str(probe),"--fixture-only",parent,ns],stdout=pl,stderr=pl,env=env)
        try:
            ready(18197,rp);ready(18200,cp)
            auth=b"X-Videoroll-Internal-Token: "+TOKEN.encode()+b"\r\n"
            paths=[(b"/fetch",422),(b"/%66etch",404),(b"/bogus/../fetch",404),(b"/fetch%3Fanything",404),
                   (b"//fetch",404),(b"/fetch?x=1&x=2",422),(b"/fetch%2f",404),(b"/fetch%00",404)]
            for path,status in paths:
                want=raw(18197,request(path,headers=auth,marker=False));got=raw(18200,request(path))
                assert want and want[0]==status,(path,want)
                assert got and got[0]==200 and bytes.fromhex(got[1]["raw_hex"])==path and got[1]["body_hex"]=="7b",(path,got)
            print("PASS installed libevent preserves eight raw percent/dot/query targets before application policy; original statuses differ correctly",flush=True)
            body=payload()
            chunks=b"".join(f"{len(part):x}\r\n".encode()+part+b"\r\n" for part in (body[:11],body[11:]))+b"0\r\n\r\n"
            prefix=b"POST /fetch HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nTransfer-Encoding: chunked\r\n"
            before=len(Mock.visits)
            want=raw(18197,prefix+auth+b"\r\n"+chunks)
            got=raw(18200,prefix+b"X-Videoroll-Internal-Token: synthetic-marker\r\n\r\n"+chunks)
            assert want and want[0]==200 and got and got[0]==200 and bytes.fromhex(got[1]["body_hex"])==body and len(Mock.visits)==before+1,(want,got,body,Mock.visits[before:])
            print("PASS installed libevent generic callback sees entire decoded chunked body; original synthetic fetch succeeded, probe never dialed",flush=True)
            # Incomplete unauthorized body. Original responds before body;
            # generic libevent callback has not run and sends no response.
            initial=b"POST /fetch HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: 100\r\n\r\n{"
            sockets=[socket.create_connection(("127.0.0.1",p),timeout=3) for p in (18197,18200)]
            try:
                for s in sockets:s.sendall(initial)
                r,_,_=select.select([sockets[0]],[],[],.5);assert r
                rr=http.client.HTTPResponse(sockets[0]);rr.begin();result=json.loads(rr.read())
                assert rr.status==401 and result=={"detail":"internal service credentials required"}
                r,_,_=select.select([sockets[1]],[],[],.3);assert not r
                sockets[1].sendall(b"x"*99)
                rr=http.client.HTTPResponse(sockets[1]);rr.begin();result=json.loads(rr.read())
                assert rr.status==401 and result["body_bytes"]==100 and result["auth_count"]==0
            finally:
                for s in sockets:s.close()
            assert len(Mock.visits)==before+1
            print("BLOCKER libevent installed generic auth callback runs after entire body; original 401 before any complete upload",flush=True)
            # Expect: 100-continue exposes the same timing boundary.
            initial=b"POST /fetch HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: 100\r\nExpect: 100-continue\r\n\r\n"
            sockets=[socket.create_connection(("127.0.0.1",p),timeout=3) for p in (18197,18200)]
            try:
                for s in sockets:s.sendall(initial)
                first=sockets[0].recv(4096);assert first.startswith(b"HTTP/1.1 401"),first
                first=sockets[1].recv(4096);assert first.startswith(b"HTTP/1.1 100"),first
                sockets[1].sendall(b"x"*100)
                rr=http.client.HTTPResponse(sockets[1]);rr.begin();result=json.loads(rr.read())
                assert rr.status==401 and result["body_bytes"]==100
            finally:
                for s in sockets:s.close()
            assert len(Mock.visits)==before+1
            print("BLOCKER libevent sends 100 Continue before generic auth callback; original directly 401",flush=True)
            # Observe malformed bytes at the library boundary without
            # routing/dispatch or claims of original-equivalent handling.
            got=raw(18200,request(b"/fetch\x00tail"));assert got and got[0]==400,got
            want=raw(18197,request(b"/fetch",headers=auth.rstrip(b"\r\n")+b"\x00tail\r\n",marker=False))
            got=raw(18200,request(b"/fetch",headers=b"X-Videoroll-Internal-Token: synthetic-marker\x00tail\r\n",marker=False))
            assert (want is None or want[0]>=400) and got and got[0]==200 and got[1]["first_marker"] and got[1]["first_auth_len"]==16,(want,got)
            print("BLOCKER libevent header NUL suffix discarded before callback (marker looks exact); original rejects",flush=True)
            got=raw(18200,request(b"/fetch",headers=b"X-Videoroll-Internal-Token: bad\r\n"))
            assert got and got[0]==200 and got[1]["auth_count"]==2,got
            got=raw(18200,request(b"/fetch",headers=b"Content-Length: 1\r\n"))
            assert got and got[0]==200 and got[1]["cl_count"]==2,got
            print("PASS raw URI NUL rejected; duplicate auth/CL occurrences observable but library does not reject them automatically",flush=True)
            assert len(Mock.visits)==before+1
            assert subprocess.run([str(probe),"--fixture-only",ns,ns],env=env,capture_output=True,timeout=3).returncode==2
        finally:
            for proc in (rp,cp):
                if proc.poll() is None:proc.terminate()
                try:proc.wait(timeout=5)
                except subprocess.TimeoutExpired:proc.kill();proc.wait()
            upstream.shutdown();upstream.server_close();th.join(3)
    assert cp.returncode==0,(cp.returncode,(root/"probe.log").read_text()[-2000:])
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-libevent-probe-",dir="/tmp") as td:
        root=Path(td);src=root/"oracle.rs";rust=root/"oracle";src.write_text(RUST);probe=root/"probe"
        names=("SERDE_JSON","SERDE","HTTP","BASE64","TOKIO","REQWEST","IPNET","AXUM","HMAC","SHA2","SUBTLE","HEX")
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}","--cfg",'feature="egress-test-loopback"',
                        *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in names],"-o",str(rust)],check=True)
        flags=subprocess.check_output(["pkg-config","--cflags","--libs","libevent"],text=True).split()
        sanitize=["-g","-O0","-fsanitize=address,undefined","-fno-omit-frame-pointer","-fno-pie","-no-pie"] if os.environ.get("VR_LIBEVENT_PROBE_SANITIZE")=="1" else []
        subprocess.run(["cc","-std=c17","-Wall","-Wextra","-Werror",*sanitize,str(RAW_SOURCE),*flags,"-o",str(probe)],check=True)
        parent=os.readlink("/proc/self/ns/net")
        subprocess.run(["unshare","--user","--map-root-user","--net",sys.executable,str(Path(__file__).resolve()),
                        "--inside",str(root),str(rust),str(probe),parent],check=True)
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5])
    else:main()
