#!/usr/bin/env python3
"""Actual original Axum realtime serve vs private C LWS fixture.
Only fixture substitutions: synthetic auth cookie, injected commit bus
and synthetic resource/queue/login snapshots; no DB, GPU or real data.
Raw test client sends/receives masked WebSocket frames, no live parser.
"""
import base64,concurrent.futures,datetime,hashlib,http.client,json,os,socket,struct,subprocess,sys,tempfile,time,uuid
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_realtime_ws_fixture_test"
S=(REPO/"rust/src/realtime.rs").read_text()
AUTH=(REPO/"rust/src/auth.rs").read_text()
COOKIE=AUTH[AUTH.index("pub(crate) fn cookie_from_headers("):AUTH.index("pub async fn password_hash(")]
RUST="#![allow(dead_code)]\n"+S[S.index("use axum::{"):S.index("const MAX_CLIENT_MESSAGE_BYTES:")].replace("use sqlx::postgres::PgListener;","")
RUST+=r'''
#[derive(Clone)]
pub struct AppState{db:(),config:()}
type AppResult<T>=Result<T,()>;
mod auth {
 use axum::http::{HeaderMap,header};
 const COOKIE_NAME:&str="videoroll_admin_device";
''' + COOKIE + r'''
 pub async fn request_authenticated(h:&HeaderMap,_db:&(),_config:&())->bool {
   cookie_from_headers(h).as_deref()==Some("synthetic-only")
 }
}
mod system_resources{
 pub async fn sample(_:&super::AppState)->super::AppResult<serde_json::Value>{
   Ok(serde_json::json!({"cpu":{"cores":2},"synthetic":true}))
 }
}
mod subtitle_queue_v1{
 pub async fn broker_snapshot(_:&super::AppState)->super::AppResult<serde_json::Value>{
   Ok(serde_json::json!({"queues":[{"name":"synthetic","ready":2}]}))
 }
}
async fn login_snapshots(_:&AppState)->AppResult<Vec<Value>>{
 Ok(vec![json!({"id":"00000000-0000-4000-8000-000000000002","platform":"douyin","status":"synthetic"})])
}
'''
RUST+=S[S.index("const MAX_CLIENT_MESSAGE_BYTES:"):S.index("/// One dedicated LISTEN")]
RUST+=S[S.index("async fn serve("):S.index("#[cfg(test)]\nmod tests")]
RUST+=r'''
async fn health()->axum::Json<Value>{axum::Json(json!({"status":"synthetic-only"}))}
async fn notify()->axum::Json<Value>{
 let _=BUS.send(decode_change(r#"{"topics":["tasks","task:00000000-0000-4000-8000-000000000003"],"kind":"task.deleted","entity_id":"00000000-0000-4000-8000-000000000003"}"#).unwrap());
 health().await
}
async fn gap()->axum::Json<Value>{let _=BUS.send(Change::Gap);health().await}
async fn run(){
 let listener=tokio::net::TcpListener::bind("127.0.0.1:18301").await.unwrap();
 let app=router().route("/health",get(health)).route("/fixture/notify",get(notify)).route("/fixture/gap",get(gap)).with_state(AppState{db:(),config:()});
 axum::serve(listener,app).await.unwrap();
}
fn main(){tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap().block_on(run());}
'''
COOKIE_VAL="videoroll_admin_device=synthetic-only"
class WS:
    def __init__(self,port,origin=True,cookie=COOKIE_VAL,path="/ws/events",extra=b""):
        self.sock=socket.create_connection(("127.0.0.1",port),timeout=6);self.pending=b""
        key=base64.b64encode(os.urandom(16)).decode()
        h=(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: {key}\r\n").encode()
        if origin is not None and origin is not False:
            h+=f"Origin: {'http://127.0.0.1:'+str(port) if origin is True else origin}\r\n".encode()
        if cookie is not None:h+=b"Cookie: "+cookie.encode("latin1")+b"\r\n"
        self.sock.sendall(h+extra+b"\r\n")
        while b"\r\n\r\n" not in self.pending:
            part=self.sock.recv(4096)
            if not part:raise EOFError("before upgrade")
            self.pending+=part
            assert len(self.pending)<=16384
        head,self.pending=self.pending.split(b"\r\n\r\n",1)
        self.status=int(head.split(b" ",2)[1])
        if self.status==101:
            expected=base64.b64encode(hashlib.sha1((key+"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
            headers={k.strip().lower():v.strip() for line in head.split(b"\r\n")[1:] if b":" in line for k,v in [line.split(b":",1)]}
            assert headers.get(b"sec-websocket-accept")==expected
    def close(self):self.sock.close()
    def send(self,payload,opcode=1,fin=True):
        if isinstance(payload,str):payload=payload.encode()
        n=len(payload);key=os.urandom(4);h=bytes([(128 if fin else 0)|opcode])
        h+=bytes([128|n]) if n<126 else (b"\xfe"+struct.pack("!H",n) if n<65536 else b"\xff"+struct.pack("!Q",n))
        self.sock.sendall(h+key+bytes(x^key[i%4] for i,x in enumerate(payload)))
    def obj(self,value):self.send(json.dumps(value,separators=(",",":")))
    def take(self,n):
        while len(self.pending)<n:
            p=self.sock.recv(65536)
            if not p:raise EOFError("WebSocket closed")
            self.pending+=p
        result,self.pending=self.pending[:n],self.pending[n:];return result
    def frame(self,timeout=5):
        self.sock.settimeout(timeout)
        a,b=self.take(2);n=b&127;assert not b&128
        if n==126:n=struct.unpack("!H",self.take(2))[0]
        elif n==127:n=struct.unpack("!Q",self.take(8))[0]
        assert n<1024*1024
        return a&15,self.take(n)
    def recv(self,timeout=5):
        end=time.monotonic()+timeout
        while True:
            op,data=self.frame(max(.01,end-time.monotonic()))
            if op==1:return json.loads(data)
            if op==8:return ("close",struct.unpack("!H",data[:2])[0],data[2:].decode()) if len(data)>=2 else ("close",None,"")
            if op==9:self.send(data,10)
    def where(self,pred,timeout=6):
        end=time.monotonic()+timeout;seen=[]
        while time.monotonic()<end:
            v=self.recv(max(.01,end-time.monotonic()));seen.append(v)
            if pred(v):return v
        raise AssertionError(seen)
def get(port,path):
    c=http.client.HTTPConnection("127.0.0.1",port,timeout=2)
    try:c.request("GET",path,headers={"x-vr-fixture-token":"synthetic-only"});r=c.getresponse();return r.status,json.loads(r.read())
    finally:c.close()
def normalized(v):
    if isinstance(v,dict):
        v=dict(v)
        for key in ("connection_id","event_id"):
            if key in v:assert uuid.UUID(v[key]).version==4;v[key]="uuid"
        if "occurred_at" in v:
            instant=datetime.datetime.fromisoformat(v["occurred_at"])
            assert abs((datetime.datetime.now(datetime.timezone.utc)-instant).total_seconds())<10
            v["occurred_at"]="time"
        if v.get("name")=="task.deleted":v["topics"].sort()
    return v
def ready(port,process):
    for _ in range(100):
        assert process.poll() is None
        try:
            if get(port,"/health")== (200,{"status":"synthetic-only"}):return
        except OSError:pass
        time.sleep(.03)
    raise AssertionError("listener absent")
def inside(root,rust,c,parent):
    ns=os.readlink("/proc/self/ns/net");assert ns!=parent
    subprocess.run(["/usr/sbin/ip","link","set","lo","up"],check=True)
    assert [x[1] for x in socket.if_nameindex()]==["lo"]
    env={"ASAN_OPTIONS":"detect_leaks=1:halt_on_error=1","UBSAN_OPTIONS":"halt_on_error=1"}
    with (root/"rust.log").open("wb") as rl,(root/"c.log").open("wb") as cl:
        rp=subprocess.Popen([str(rust)],stdout=rl,stderr=rl,env=env)
        cp=subprocess.Popen([str(c),"--fixture-only",parent,ns],stdout=cl,stderr=cl,env=env)
        sockets=[]
        try:
            ready(18301,rp);ready(18300,cp)
            for origin,cookie,code in [(None,None,4403),("http://other.invalid",COOKIE_VAL,4403),("http://127.0.0.1:1",COOKIE_VAL,4403),(True,None,4401),(True,"videoroll_admin_device=wrong",4401)]:
                pair=[WS(p,origin,cookie) for p in (18301,18300)];sockets+=pair
                assert all(w.status==101 for w in pair)
                values=[w.recv() for w in pair];assert values[0]==values[1]==("close",code,"authentication or origin rejected"),values
                for w in pair:w.close()
            print("PASS actual WS 101 then origin4403/auth4401 close ordering",flush=True)
            # Both heartbeat connections run concurrently while testing
            # other frames; preserve original 20 seconds wall timing.
            heart=[WS(p) for p in (18301,18300)];sockets+=heart
            started=time.monotonic();ids=[w.recv()["connection_id"] for w in heart]
            def wait_heartbeat(w):
                v=w.where(lambda x:isinstance(x,dict) and x.get("type")=="heartbeat",24)
                elapsed=time.monotonic()-started;assert 18.5<elapsed<24.5,(elapsed,v)
                w.obj({"op":"pong"});return v,elapsed
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                futures=[pool.submit(wait_heartbeat,w) for w in heart]
                pair=[WS(p,path="/ws/events?ignored=%2F") for p in (18301,18300)];sockets+=pair
                messages=[w.recv() for w in pair]
                assert normalized(messages[0])==normalized(messages[1])=={"type":"ready","connection_id":"uuid","heartbeat_seconds":20}
                old_ids=[m["connection_id"] for m in messages]
                for w in pair:
                    w.send(b"synthetic ping",opcode=9)
                    assert w.frame()==(10,b"synthetic ping")
                for w in pair:w.send("{")
                assert [w.recv() for w in pair]==[{"type":"error","detail":"invalid JSON"}]*2
                for w in pair:w.obj({"op":"unsupported"})
                assert [w.recv() for w in pair]==[{"type":"error","detail":"unsupported operation"}]*2
                for w in pair:w.obj({"op":"set_subscriptions","topics":["tasks"]*33})
                assert [w.recv() for w in pair]==[{"type":"error","detail":"too many realtime subscription topics"}]*2
                for w in pair:
                    w.send(b"x"*9000,opcode=2)
                    message=b'{"op":"set_subscriptions","topics":[" tasks ","task:00000000-0000-4000-8000-000000000003","tasks"]}'
                    w.send(message[:17],fin=False);w.send(message[17:],opcode=0)
                msgs=[w.recv() for w in pair];assert msgs[0]==msgs[1] and msgs[0]["type"]=="subscribed",msgs
                msgs=[w.where(lambda v:v.get("type")=="resync_required") for w in pair];assert msgs[0]==msgs[1],msgs
                for p in (18301,18300):assert get(p,"/fixture/notify")[0]==200
                msgs=[normalized(w.where(lambda v:v.get("name")=="task.deleted")) for w in pair];assert msgs[0]==msgs[1],msgs
                msgs=[w.where(lambda v:v.get("type")=="resync_required") for w in pair];assert msgs[0]==msgs[1],msgs
                for p in (18301,18300):assert get(p,"/fixture/gap")[0]==200
                msgs=[w.where(lambda v:v.get("type")=="resync_required") for w in pair];assert msgs[0]==msgs[1],msgs
                for w in pair:
                    raw='{"op":"pong"}';w.send(raw+" "*(8192-len(raw)))
                    w.obj({"op":"set_subscriptions","topics":["queue","resources","publishing"]})
                msgs=[w.recv() for w in pair];assert msgs[0]==msgs[1] and msgs[0]["type"]=="subscribed",msgs
                # Events can be ordered independently by Tokio select.
                expected={"resync_required","queue.broker.snapshot","system.resources.sample","login_session.updated"}
                collected=[]
                for w in pair:
                    data={}
                    deadline=time.monotonic()+6
                    while set(data)!=expected:
                        v=w.recv(max(.01,deadline-time.monotonic()))
                        key=v.get("name",v.get("type"))
                        if key in expected:data[key]=normalized(v)
                    collected.append(data)
                assert collected[0]==collected[1],collected
                # Remove publishing and re-add, equality cache must clear.
                for w in pair:w.obj({"op":"set_subscriptions","topics":[]})
                assert [w.recv() for w in pair]==[{"type":"subscribed","topics":[]}]*2
                for w in pair:w.obj({"op":"set_subscriptions","topics":["publishing"]})
                assert [w.recv() for w in pair]==[{"type":"subscribed","topics":["publishing"]}]*2
                login=[normalized(w.where(lambda v:v.get("name")=="login_session.updated")) for w in pair]
                assert login[0]==login[1]
                # Drain pending resync and wait past a full login poll:
                # neither fixture emits unchanged login data twice.
                for w in pair:
                    deadline=time.monotonic()+2.3
                    while time.monotonic()<deadline:
                        try:v=w.recv(max(.01,deadline-time.monotonic()))
                        except socket.timeout:break
                        assert v.get("name")!="login_session.updated",v
                # Reconnect resets topics, ready IDs differ; invalid
                # oversized message closes1009 before JSON processing.
                for w in pair:w.send(" "*8193)
                assert [w.where(lambda v:isinstance(v,tuple)) for w in pair]==[("close",1009,"message too large")]*2
                for w in pair:w.close()
                pair=[WS(p) for p in (18301,18300)];sockets+=pair
                for i,w in enumerate(pair):
                    v=w.recv();assert v["connection_id"]!=old_ids[i]
                    w.obj({"op":"set_subscriptions","topics":["tasks"]})
                    assert w.recv()=={"type":"subscribed","topics":["tasks"]}
                    assert w.where(lambda v:v.get("type")=="resync_required")["topics"]==["tasks"]
                # C-only conservative queue cap: synthetic burst staged
                # in one event loop callback; must not block health.
                assert get(18300,"/fixture/burst")[0]==200
                closed=pair[1].where(lambda v:isinstance(v,tuple));assert closed==("close",1013,"synthetic outgoing queue full"),closed
                assert get(18300,"/health")== (200,{"status":"synthetic-only"})
                for w in pair:w.close()
                for future in futures:assert future.result(timeout=25)[0]=={"type":"heartbeat"}
            print("PASS ping/pong, fragmented text/large binary/app pong/invalid JSON, subscription/resync/notify/gap, resource+queue+login snapshots and unchanged dedupe/reset, reconnect,new ready UUID, 8192/8193 limits, real 20s heartbeat; conservative C burst cap and health",flush=True)
            # Observational raw handshake blocker; denied auth prevents
            # synthetic data exposure even if LWS normalizes alias.
            for path in ("/%77s/events","/bogus/../ws/events"):
                results=[]
                for p in (18301,18300):
                    w=WS(p,cookie=None,path=path);sockets.append(w)
                    results.append((w.status,w.recv() if w.status==101 else None));w.close()
                assert results==[(404,None),(101,("close",4401,"authentication or origin rejected"))],(path,results)
            print("BLOCKER raw percent/dot WS aliases normalized before LWS handshake; unauthenticated close/no data, Rust404",flush=True)
            # Raw malformed and duplicate handshake headers. Synthetic
            # cookie only, no real credential or service data.
            bad=[]
            for p in (18301,18300):
                try:w=WS(p,cookie="videoroll_admin_device=synthetic-only\0tail");sockets.append(w)
                except (EOFError,OSError):bad.append(None);continue
                v=(w.status,w.recv() if w.status==101 else None);bad.append(v)
                if w.status==101:assert v[1][0]=="close"
                w.close()
            assert bad==[(400,None),(101,("close",4401,"authentication or origin rejected"))],bad
            for label,extra in (("duplicate-origin",b"Origin: http://other.invalid\r\n"),
                                ("duplicate-cookie",b"Cookie: videoroll_admin_device=wrong\r\n"),
                                ("later-cookie-NUL",b"Cookie: videoroll_admin_device=wrong\0tail\r\n")):
                results=[]
                for p in (18301,18300):
                    try:w=WS(p,extra=extra);sockets.append(w)
                    except (EOFError,OSError):results.append(None);continue
                    v=w.recv() if w.status==101 else None
                    results.append((w.status,normalized(v) if v is not None else None));w.close()
                code=4403 if label=="duplicate-origin" else 4401
                expected_rust=(400,None) if label=="later-cookie-NUL" else (101,{"connection_id":"uuid","heartbeat_seconds":20,"type":"ready"})
                assert results==[expected_rust,(101,("close",code,"authentication or origin rejected"))],(label,results)
            print("PASS raw cookie NUL and duplicate Origin/Cookie fail closed (conservative close vs original parser/first value)",flush=True)
            # Invalid UTF-8 text never emits app data; record transport
            # close behavior separately from JSON codec invalid text.
            results=[]
            for p in (18301,18300):
                w=WS(p);sockets.append(w);assert w.recv()["type"]=="ready";w.send(b"\xff")
                try:result=w.recv(3)
                except (EOFError,OSError):result=None
                results.append(result);w.close()
            assert results==[None,("close",1007,"bad utf8")],results
            print("PASS invalid UTF8 transport fail closed: original EOF, C1007 (stricter)",flush=True)
            assert subprocess.run([str(c),"--fixture-only",ns,ns],env=env,capture_output=True,timeout=3).returncode==2
        except Exception:
            print("C_LOG", (root/"c.log").read_text()[-2000:],flush=True)
            print("RUST_LOG", (root/"rust.log").read_text()[-2000:],flush=True)
            raise
        finally:
            for w in sockets:w.close()
            for proc in (rp,cp):
                if proc.poll() is None:proc.terminate()
                try:proc.wait(timeout=5)
                except subprocess.TimeoutExpired:proc.kill();proc.wait()
        assert cp.returncode==0,(cp.returncode,(root/"c.log").read_text()[-2000:])
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-realtime-ws-") as td:
        root=Path(td);src=root/"oracle.rs";out=root/"oracle";src.write_text(RUST)
        keys=("SERDE_JSON","HTTP","UUID","REQWEST","AXUM","TOKIO","CHRONO","FUTURES_UTIL")
        subprocess.run(["rustc","--edition","2024",str(src),"-L",f"dependency={libs}",
                        *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in keys],"-o",str(out)],check=True)
        parent=os.readlink("/proc/self/ns/net")
        subprocess.run(["unshare","--user","--map-root-user","--net",sys.executable,str(Path(__file__).resolve()),
                        "--inside",str(root),str(out),str(C),parent],check=True)
if __name__=="__main__":
    if len(sys.argv)>1 and sys.argv[1]=="--inside":inside(Path(sys.argv[2]),Path(sys.argv[3]),Path(sys.argv[4]),sys.argv[5])
    else:main()
