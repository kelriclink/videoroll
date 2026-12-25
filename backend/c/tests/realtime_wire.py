#!/usr/bin/env python3
"""Private Rust/C actual WS protocol differential; no real accounts, GPU,
provider, production DB, or internet. C resources use the existing separate
noninstallable B72 fixture executable; Rust never subscribes to resources.
Run only after exact independent source review in fresh net+mount namespace.
"""
import base64
import hashlib
import hmac
import json
import os
from pathlib import Path
import re
import secrets
import shlex
import signal
import stat
import socket
import struct
import subprocess
import tempfile
import time
from uuid import UUID, uuid4

import canonical_import_presets_wire as wire
import system_resource_runtime_wire as resources
from system_resource_envelope_differential import make

SECRET="isolated-websocket-fixture-secret"
TOKEN=secrets.token_hex(32)
HASH="isolated-fixture-password-hash"

def cookie(hash_value=HASH,expires=None,secret=SECRET):
    text=f"{uuid4().hex}.{int(time.time())+300 if expires is None else expires}"
    key="v1."+hmac.new(secret.encode(),b"videoroll-admin-cookie:v1",hashlib.sha256).hexdigest()
    signing=hashlib.sha256(f"videoroll-admin-cookie-key:v1:{key}:{hash_value}".encode()).digest()
    mac=base64.urlsafe_b64encode(hmac.new(signing,text.encode(),hashlib.sha256).digest()).decode().rstrip("=")
    return "videoroll_admin_device="+text+"."+mac

def literal(text):
    return "'"+text.replace("'","''")+"'"

def identity(path):
    s=path.lstat()
    assert stat.S_ISDIR(s.st_mode) and path.resolve(strict=True)==path
    return (s.st_dev,s.st_ino,s.st_uid,s.st_gid,stat.S_IMODE(s.st_mode))

class OwnedPG(wire.PrivatePG):
    def __init__(self,root,env):
        super().__init__(root,env);self.label=secrets.token_hex(16)
        self.root_id=identity(root);self.socket_id=None;self.close_attempted=False
    def check_paths(self):
        assert identity(self.root)==self.root_id
        if self.socket_id is not None:
            current=identity(self.socket)
            assert current[:2]==self.socket_id[:2]
            return current
        return None
    def owned(self,ident):
        self.check_paths()
        info=json.loads(super().docker("inspect",ident,stdout=subprocess.PIPE,text=True).stdout)[0]
        assert info["Id"]==ident and info["Name"].startswith("/vr-b62-presets-")
        assert info["Config"]["Labels"]["videoroll.fixture.b77"]==self.label
        assert info["HostConfig"]["NetworkMode"]=="none" and not info["HostConfig"]["PortBindings"]
        binds=[m for m in info["Mounts"] if m["Type"]=="bind"]
        assert len(binds)==1 and binds[0]["Source"]==str(self.socket) and binds[0]["Destination"]=="/var/run/postgresql" and binds[0]["RW"]
        # The pinned pg18 image chowns/chmods the mounted socket directory
        # at startup (observed root -> postgres UID999, GID0, sticky 1775).
        # Dev+inode never change; ownership transition is accepted only
        # after the exact owned container/label/bind/network check.
        current=self.check_paths()
        assert current is not None and (current==self.socket_id or
            current[2:]==(999,0,0o1775))
    def docker(self,*args,**kw):
        if args[0]=="create":
            assert self.socket_id is None;self.check_paths();self.socket_id=identity(self.socket)
            assert self.socket_id[2:]==(os.geteuid(),os.getegid(),0o777)
            args=(*args[:-1],"--label","videoroll.fixture.b77="+self.label,args[-1])
        elif args[0] in ("exec","start","rm"):
            ident=args[1] if args[0]=="start" else args[-1] if args[0]=="rm" else args[2] if args[1]=="-i" else args[1]
            assert ident==self.container;self.owned(ident)
        return super().docker(*args,**kw)
    def execute(self,query):
        self.owned(self.container)
        return self.docker("exec",self.container,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1",
             "-c",query,stdout=subprocess.PIPE,text=True).stdout.strip()
    def close(self):
        assert not self.close_attempted;self.close_attempted=True
        self.check_paths();ident=self.container
        super().close()
        if ident:
            assert not super().docker("ps","-a","--no-trunc","--filter","id="+ident,
                "--format","{{.ID}}",stdout=subprocess.PIPE,text=True).stdout.strip()


# An owned child group is signaled only while the original group leader
# remains unreaped and its /proc stat identifies our exact created session.
# Once wait() reaps it, never issue another signal to its numeric PID/PGID.
# Ambiguous or surviving descendants retain the fixture root.
def proc_stat(pid):
    try:raw=Path(f"/proc/{pid}/stat").read_text()
    except (FileNotFoundError,ProcessLookupError):return None
    values=raw.rsplit(")",1)[1].split()
    return values[0],int(values[2]),int(values[3]),int(values[19])

def group_absent(group):
    for p in Path("/proc").iterdir():
        if not p.name.isdigit():continue
        st=proc_stat(int(p.name))
        if st is not None and (st[1]==group or st[2]==group):return False
    return True

class OwnedApi:
    def __init__(self,binary,root,db,token,env):
        self.root=root;self.root_id=identity(root);self.attempted=False;self.absent=False
        with socket.socket() as s:s.bind(("127.0.0.1",0));port=s.getsockname()[1]
        argv=[str(binary),"api"];trace=root/"trace"
        api_env=dict(env,HOME=str(root),DATABASE_URL=db,VIDEOROLL_V2_STORAGE_ROOT=str(root),
            VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",VIDEOROLL_V2_INTERNAL_TOKEN=token,
            VIDEOROLL_V2_YT_DLP="/bin/false",VIDEOROLL_V2_WORKERS="1",
            VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false",VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false",
            VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false",VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="false")
        log=(root/"api.log").open("wb")
        try:
            p=subprocess.Popen(["strace","-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
              "-o",str(trace),*argv],env=api_env,stdout=log,stderr=log,start_new_session=True)
        except BaseException:log.close();raise
        self.instance=(p,log,port,trace,argv)
        try:self.leader=proc_stat(p.pid)
        except (OSError,ValueError,IndexError):self.leader=None
    def wait_ready(self):
        p,_,port,*_=self.instance
        assert self.leader is not None and self.leader[1:3]==(p.pid,p.pid)
        for _ in range(150):
            # Do not poll/reap the leader here; stop() is the sole owner.
            st=proc_stat(p.pid)
            assert st is not None and st[0]!="Z" and st[1:]==self.leader[1:],"owned API exited"
            try:
                if wire.request(port,"/health")[0]==200:return
            except OSError:pass
            time.sleep(.1)
        raise AssertionError("owned API unavailable")
    def stop(self):
        assert not self.attempted;self.attempted=True
        p,log,*_=self.instance
        try:
            assert identity(self.root)==self.root_id
            st=proc_stat(p.pid)
            if st is not None and st[0]!="Z":
                assert self.leader is not None and st[1:]==self.leader[1:] and st[1:3]==(p.pid,p.pid) and p.returncode is None
                try:os.killpg(p.pid,signal.SIGTERM)
                except ProcessLookupError:pass
            try:p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                st=proc_stat(p.pid)
                if st is not None and st[0]!="Z":
                    assert self.leader is not None and st[1:]==self.leader[1:] and p.returncode is None
                    try:os.killpg(p.pid,signal.SIGKILL)
                    except ProcessLookupError:pass
                p.wait(timeout=5)
            self.absent=group_absent(p.pid)
            assert self.absent,"owned process group absence unproved; no repeated signal"
        finally:log.close()

def checked_trace(api,lang,pg,fixture):
    assert identity(api.root)==api.root_id
    if lang=="C":resources.trace_check(api.instance,pg.socket,fixture)
    else:wire.trace_check(api.instance,pg.socket)

class WS:
    def __init__(self,port,path="/api/v1/ws/events",origin=None,auth=None,extra=None,expected_status=101):
        self.sock=socket.create_connection(("127.0.0.1",port),timeout=5);self.buf=b""
        try:
            host=f"127.0.0.1:{port}";key=base64.b64encode(os.urandom(16)).decode()
            headers={"Host":host,"Upgrade":"websocket","Connection":"Upgrade","Sec-WebSocket-Version":"13",
                "Sec-WebSocket-Key":key}
            if origin is not False:headers["Origin"]=origin or "http://"+host
            if auth is not None:headers["Cookie"]=auth
            if extra:headers.update(extra)
            self.sock.sendall((f"GET {path} HTTP/1.1\r\n"+"".join(f"{k}: {v}\r\n" for k,v in headers.items())+"\r\n").encode())
            while b"\r\n\r\n" not in self.buf:
                data=self.sock.recv(4096);assert data;self.buf+=data;assert len(self.buf)<32768
            raw,self.buf=self.buf.split(b"\r\n\r\n",1)
            lines=raw.decode("ascii").split("\r\n")
            assert int(lines[0].split(" ",2)[1])==expected_status,lines[0]
            if expected_status!=101:return
            hdr={k.lower():v.strip() for k,v in (line.split(":",1) for line in lines[1:])}
            expected=base64.b64encode(hashlib.sha1((key+"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            assert hdr["sec-websocket-accept"]==expected
        except BaseException:self.sock.close();raise
    def __enter__(self):return self
    def __exit__(self,*_):self.close()
    def close(self):
        self.sock.close()
    def ensure(self,n,deadline):
        while len(self.buf)<n:
            left=deadline-time.monotonic()
            if left<=0:raise TimeoutError
            self.sock.settimeout(left);data=self.sock.recv(min(65536,n-len(self.buf)))
            if not data:raise EOFError
            self.buf+=data
    def send(self,raw,op=1,fin=True):
        assert len(raw)<=65536
        key=os.urandom(4);length=len(raw);b=bytes([op+(0x80 if fin else 0)])
        if length<126:b+=bytes([length+128])
        elif length<65536:b+=bytes([254])+struct.pack("!H",length)
        else:b+=bytes([255])+struct.pack("!Q",length)
        self.sock.settimeout(5)
        self.sock.sendall(b+key+bytes(v^key[i%4] for i,v in enumerate(raw)))
    def frame(self,deadline):
        self.ensure(2,deadline);hdr=self.buf[:2];fin=hdr[0]&128;op=hdr[0]&15;n=hdr[1]&127;pos=2
        assert not hdr[1]&128 and not hdr[0]&112
        if n==126:self.ensure(4,deadline);n=struct.unpack("!H",self.buf[2:4])[0];pos=4
        if n==127:self.ensure(10,deadline);n=struct.unpack("!Q",self.buf[2:10])[0];pos=10
        assert n<=4*1024*1024
        self.ensure(pos+n,deadline);raw=self.buf[pos:pos+n];self.buf=self.buf[pos+n:]
        return bool(fin),op,raw
    def recv(self,deadline):
        text=b""
        while True:
            fin,op,raw=self.frame(deadline)
            if op==8:raise ConnectionError(struct.unpack("!H",raw[:2])[0] if len(raw)>=2 else 1005)
            if op==9:self.send(raw,10);continue
            if op==10:continue
            assert op in (0,1)
            text+=raw;assert len(text)<=4*1024*1024
            if fin:return json.loads(text)
    def where(self,pred,timeout=8):
        deadline=time.monotonic()+timeout
        while time.monotonic()<deadline:
            value=self.recv(deadline)
            if pred(value):return value
        raise TimeoutError
    def quiet(self,pred,timeout=1.4):
        deadline=time.monotonic()+timeout
        while time.monotonic()<deadline:
            try:v=self.recv(deadline)
            except TimeoutError:return
            assert not pred(v),v
    def ready(self):
        v=self.where(lambda x:x.get("type")=="ready")
        assert set(v)=={"type","connection_id","heartbeat_seconds"} and v["heartbeat_seconds"]==20
        assert UUID(v["connection_id"]).version==4
    def subscribe(self,topics,fragmented=False):
        data=json.dumps({"op":"set_subscriptions","topics":topics},ensure_ascii=False).encode()
        if fragmented:self.send(data[:5],fin=False);self.send(data[5:],op=0)
        else:self.send(data)
        got=self.where(lambda x:x.get("type")=="subscribed")
        assert got=={"type":"subscribed","topics":sorted(set(t.strip() for t in topics))}
    def expect_close(self,code):
        try:self.recv(time.monotonic()+6)
        except ConnectionError as e:assert e.args==(code,),e.args
        else:raise AssertionError("expected websocket close")

def resync(v):return v.get("type")=="resync_required"
def event(name):return lambda v:v.get("name")==name
def check_topics(v,topics):
    assert v=={"type":"resync_required","reason":"committed_changes","topics":sorted(topics)},v
def check_event(v,name,topics,entity=None):
    assert v["v"]==1 and v["type"]=="event" and v["name"]==name
    assert UUID(v["event_id"]).version==4 and sorted(v["topics"])==sorted(topics)
    if entity is None:assert set(v)=={"v","type","event_id","name","topics","data"}
    else:assert v["entity_id"]==entity and v["occurred_at"].endswith("Z")
def task_insert(id):
    return f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count) VALUES('{id}','local','own','created','rust',0,0)"

def main_wire(port,pg,lang):
    # Actual API main nests the legacy WS router at /api/v1; the bare
    # inventory path is not a top-level route.
    with WS(port,"/api/v1/ws/events",auth=cookie()) as w:w.ready()
    with WS(port,"/ws/events",auth=cookie(),expected_status=404):pass
    # V2 is outside the V1 inventory. Record original outer auth behavior,
    # and C's explicit fail-closed hold rather than premature upgrade.
    if lang=="RUST":
        with WS(port,"/api/v2/ws/events",expected_status=401):pass
        with WS(port,"/api/v2/ws/events",auth=cookie()) as w:w.ready()
        with WS(port,"/api/v2/ws/events",extra={"x-videoroll-v2-internal-token":TOKEN}) as w:w.expect_close(4401)
    else:
        with WS(port,"/api/v2/ws/events",expected_status=404):pass
        with WS(port,"/api/v2/ws/events",auth=cookie(),expected_status=404):pass
        with WS(port,"/api/v2/ws/events",extra={"x-videoroll-v2-internal-token":TOKEN},expected_status=404):pass
    for kwargs,code in (({"origin":False,"auth":cookie()},4403),
      ({"origin":"http://127.0.0.1:1","auth":cookie()},4403),
      ({"origin":f"http://127.0.0.1:{port}/no","auth":cookie()},4403),
      ({"auth":None,"extra":{"Authorization":"Bearer "+TOKEN,"x-videoroll-v2-internal-token":TOKEN}},4401),
      ({"auth":cookie(expires=int(time.time())-1)},4401)):
        with WS(port,**kwargs) as w:w.expect_close(code)
    # A noncanonical final MAC sextet represents the same bytes but Rust
    # base64url rejects its nonzero pad bits. Use only a synthetic cookie.
    alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
    canonical=cookie();tail=alphabet.index(canonical[-1]);assert tail%4==0
    with WS(port,auth=canonical[:-1]+alphabet[tail+1]) as w:w.expect_close(4401)
    # Unicode-only hash must not establish an authenticated socket even
    # when HMAC is otherwise correct for that exact stored hash.
    whitespace="\u0085\u00a0\u2003\u202f\u3000"
    pg.execute("UPDATE app_settings SET value_json="+literal(json.dumps({"password_hash":whitespace}))+"::jsonb WHERE key='admin.auth'")
    try:
        with WS(port,auth=cookie(hash_value=whitespace)) as w:w.expect_close(4401)
    finally:pg.execute("UPDATE app_settings SET value_json="+literal(json.dumps({"password_hash":HASH}))+"::jsonb WHERE key='admin.auth'")
    with WS(port,auth=cookie()) as w:w.ready()
    a,b,c,d=map(str,(uuid4(),uuid4(),uuid4(),uuid4()))
    ta,tb,tc,td=("task:"+x for x in (a,b,c,d))
    with WS(port,auth=cookie()) as w,WS(port,auth=cookie()) as other:
        w.ready();other.ready()
        for raw,msg in ((b"{","invalid JSON"),(b"{}","unsupported operation"),
            (b'{"op":"set_subscriptions","topics":"tasks"}',"topics must be an array"),
            (b'{"op":"set_subscriptions","topics":[1]}',"realtime subscription topic must be a string"),
            (b'{"op":"set_subscriptions","topics":["invalid"]}',"invalid realtime subscription topics"),
            (json.dumps({"op":"set_subscriptions","topics":["tasks"]*33}).encode(),"too many realtime subscription topics")):
            w.send(raw);assert w.where(lambda v:v.get("type")=="error")=={"type":"error","detail":msg}
        w.send(b"synthetic-binary",2);w.send(b'{"op":"pong"}')
        w.send(b"private-ping",9);f,op,raw=w.frame(time.monotonic()+3);assert f and op==10 and raw==b"private-ping"
        w.subscribe([ta,tb,tc,td,ta," \u3000"+tb],fragmented=True)
        other.subscribe(["agents"])
        check_topics(w.where(resync),[ta,tb,tc,td]);check_topics(other.where(resync),["agents"])
        # While a transaction containing a is uncommitted, b is committed.
        # SQL is only executed by the exact owned PG container.
        pg.owned(pg.container)
        proc=subprocess.Popen(["docker","--host","unix:///var/run/docker.sock","exec","-i",pg.container,
          "psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
          env=pg.env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,text=True)
        try:
            proc.stdin.write("BEGIN;\n"+task_insert(a)+";\nSELECT 'fixture-held';\n");proc.stdin.flush()
            import select
            assert select.select([proc.stdout],[],[],5)[0] and proc.stdout.readline().strip()=="fixture-held"
            pg.execute(task_insert(b));check_topics(w.where(resync),[tb]);other.quiet(resync)
            proc.stdin.write("COMMIT;\n");proc.stdin.close();assert proc.wait(timeout=5)==0
            check_topics(w.where(resync),[ta])
        finally:
            if proc.poll() is None:
                if proc.stdin and not proc.stdin.closed:proc.stdin.close()
                proc.wait(timeout=5)
        pg.execute("BEGIN; "+task_insert(c)+"; ROLLBACK;")
        w.quiet(lambda v:resync(v) and tc in v["topics"])
        pg.execute(task_insert(d));check_topics(w.where(resync),[td])
        pg.execute(f"DELETE FROM tasks WHERE id='{d}'")
        deleted=w.where(event("task.deleted"));check_event(deleted,"task.deleted",[td],d);assert deleted["data"]=={"id":d}
        check_topics(w.where(resync),[td]);other.quiet(event("task.deleted"))
        # Malformed notify -> full Gap, no payload reflection.
        pg.execute("SELECT pg_notify('videoroll_ui_commit_v1','not-json')")
        check_topics(w.where(resync),[ta,tb,tc,td]);check_topics(other.where(resync),["agents"])
        # Terminate only exact LISTEN session of owned isolated PG.
        predicate="application_name='videoroll-c-realtime'" if lang=="C" else "query='LISTEN \"videoroll_ui_commit_v1\"' OR query='LISTEN videoroll_ui_commit_v1'"
        ids=pg.sql("SELECT pid FROM pg_stat_activity WHERE datname=current_database() AND pid<>pg_backend_pid() AND ("+predicate+")").splitlines()
        assert len(ids)==1 and ids[0].isdigit(),ids
        pg.execute("SELECT pg_terminate_backend("+ids[0]+")")
        check_topics(w.where(resync,12),[ta,tb,tc,td]);check_topics(other.where(resync,12),["agents"])
        pg.execute(f"UPDATE tasks SET priority=88 WHERE id='{a}'")
        check_topics(w.where(resync),[ta])
        w.subscribe(["queue","publishing"]);check_topics(w.where(resync),["queue","publishing"])
        q=w.where(event("queue.broker.snapshot"),timeout=25)
        check_event(q,"queue.broker.snapshot",["queue"]);assert q["data"]["scheduler"]=="rust-v2" and isinstance(q["data"]["queues"],list)
        queue_projection=dict(q["data"]);queue_projection.pop("observed_at")
        session=str(uuid4());req={"platform":"douyin","account_name":"fixture-account","browser_url":"/social-login/fixture","private":"never-reflect"}
        result={"state":"starting","message":None,"private":"never-reflect"}
        pg.execute(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json) VALUES('{session}','sau-login:{session}','rust-sau-login','pending',{literal(json.dumps(req))}::jsonb,{literal(json.dumps(result))}::jsonb)")
        v=w.where(event("login_session.updated"));check_event(v,"login_session.updated",["publishing"],session)
        assert set(v["data"])=={"id","platform","account_name","state","message","browser_url","created_at","finished_at"}
        assert v["data"]["id"]==session and v["data"]["state"]=="starting" and "never-reflect" not in json.dumps(v)
        login_projection=dict(v["data"]);login_projection.pop("id");login_projection.pop("created_at")
        w.quiet(event("login_session.updated"),2.5)
        pg.execute(f"UPDATE operation_inbox SET result_json='{{\"state\":\"done\",\"message\":\"fixture-updated\"}}'::jsonb WHERE id='{session}'")
        v=w.where(event("login_session.updated"));assert v["data"]["state"]=="done"
        w.subscribe(["agents"]);check_topics(w.where(resync),["agents"])
        pg.execute(f"UPDATE tasks SET priority=89 WHERE id='{a}'");w.quiet(resync)
        # Compare periodic heartbeat, independent of subscription changes.
        assert w.where(lambda v:v.get("type")=="heartbeat",22)=={"type":"heartbeat"}
        assert wire.request(port,"/health")[0]==200
    with WS(port,auth=cookie()) as w:
        w.ready();w.send(b"x"*8193);w.expect_close(1009)
    # Disconnect while the auth SELECT is fenced by an owned PG lock.
    pg.owned(pg.container)
    proc=subprocess.Popen(["docker","--host","unix:///var/run/docker.sock","exec","-i",pg.container,
       "psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],env=pg.env,
       stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,text=True)
    try:
        proc.stdin.write("BEGIN;\nLOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE;\nSELECT 'fixture-held';\n");proc.stdin.flush()
        import select
        assert select.select([proc.stdout],[],[],5)[0] and proc.stdout.readline().strip()=="fixture-held"
        # C upgrades before auth worker; Rust upgrades only after auth.
        if lang=="C":
            with WS(port,auth=cookie()):pass
            with WS(port,auth=cookie()) as w:
                assert wire.request(port,"/health")[0]==200
                # Let the bounded auth query expire and close, then release.
                w.expect_close(4401)
        proc.stdin.write("ROLLBACK;\n");proc.stdin.close();assert proc.wait(timeout=5)==0
    finally:
        if proc.poll() is None:
            if proc.stdin and not proc.stdin.closed:proc.stdin.close()
            proc.wait(timeout=5)
    with WS(port,auth=cookie()) as w:w.ready()
    print(lang,"PASS canonical V1 and bare 404, separate V2 hold/original auth, cookie/origin, fragmentation, errors, ping, commit/rollback/delete/filter/gap/reconnect, queue/login/heartbeat/auth-timeout",flush=True)
    return queue_projection,login_projection

def resource_case(port):
    with WS(port,auth=cookie()) as w:
        w.ready();w.subscribe(["resources"])
        v=w.where(event("system.resources.sample"),15)
        check_event(v,"system.resources.sample",["resources"])
        d=v["data"];assert set(d)=={"sampled_at","cpu","memory","cgroup_memory","intel_gpu","nvidia_gpu","cuda_readiness","disks"}
        assert d["memory"]["total_bytes"]==8192*1024
        assert "Synthetic V100" in json.dumps(d["nvidia_gpu"])
        assert "synthetic-hidden" not in json.dumps(v)
    print("C PASS actual resources event via B72 fixed synthetic provider",flush=True)

def pressure(port,pg):
    # Own synthetic notification burst; a stalled client's bounded TX is
    # allowed to close, healthy new connections remain responsive.
    with WS(port,auth=cookie()) as slow:
        slow.ready();slow.subscribe(["tasks"]);check_topics(slow.where(resync),["tasks"])
        slow.sock.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,1024)
        payloads=[literal(json.dumps({"kind":"task.deleted","topics":["tasks"],"entity_id":str(uuid4())})) for _ in range(300)]
        pg.execute(";".join("SELECT pg_notify('videoroll_ui_commit_v1',"+p+")" for p in payloads))
        time.sleep(1)
        assert wire.request(port,"/health")[0]==200
        with WS(port,auth=cookie()) as healthy:healthy.ready()
        deadline=time.monotonic()+6
        while True:
            try:slow.recv(deadline)
            except (ConnectionError,EOFError,ConnectionResetError):break
    print("PASS bounded stalled client, health and following upgrade",flush=True)

def run():
    resources.namespace()
    paths={lang:resources.checked(Path(os.environ[f"VIDEOROLL_B77_{lang}_BINARY"]),f"VIDEOROLL_B77_{lang}_SHA256") for lang in ("RUST","C")}
    root=Path(tempfile.mkdtemp(prefix="vr-resource-probe-",dir="/tmp"))
    env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C","INTERNAL_API_SECRET":SECRET}
    root_id=identity(root);pg=OwnedPG(root,env);instances=[];clean=False
    try:
        db=pg.start()
        pg.execute("INSERT INTO app_settings(key,value_json,version) VALUES('admin.auth',"+literal(json.dumps({"password_hash":HASH}))+"::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
        pg.execute("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile','{\"use_intel_gpu\":true}'::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
        fixture=root/"fixture";fixture.mkdir();make(fixture,{})
        (fixture/"readiness").write_text('{"ready":true,"sampled_at_unix":1}')
        for pid,role in ((1,"synthetic CUDA_ASR"),(2,"synthetic demucs"),(3,"synthetic resident")):
            d=fixture/"proc"/str(pid);d.mkdir();(d/"cmdline").write_text(role)
        projections={}
        for lang in ("RUST","C"):
            app=root/lang;app.mkdir()
            case_env=dict(env)
            if lang=="C":
                for script in (fixture/"bin").iterdir():
                    if script.name.startswith("."):continue
                    raw=script.read_text()
                    for name in ("df_root","df_media","gpu","procs","pmu"):
                        raw=raw.replace("cat "+name,"cat "+shlex.quote(str(fixture/name)))
                    raw=raw.replace('"/synthetic media;not-a-shell")',f'"/synthetic media;not-a-shell"|{shlex.quote(str(app))})')
                    script.write_text(raw)
                case_env.update(VR_RESOURCE_TEST_ROOT=str(fixture),VR_RESOURCE_TEST_PARENT_MNT=os.environ["VR_RESOURCE_TEST_PARENT_MNT"],
                  VR_RESOURCE_TEST_PARENT_NET=os.environ["VR_RESOURCE_TEST_PARENT_NET"],INTEL_GPU_RENDER_DEVICE="/dev/dri/renderD128")
            if lang=="C":
                pg.execute("DELETE FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND request_json->>'account_name'='fixture-account'")
            api=OwnedApi(paths[lang],app,db,TOKEN,case_env);instances.append(api)
            try:
                api.wait_ready();instance=api.instance
                projections[lang]=main_wire(instance[2],pg,lang)
                if lang=="C":
                    before=resources.snapshot(pg);resource_case(instance[2]);pressure(instance[2],pg)
                    assert resources.snapshot(pg)==before
            finally:
                faults=[]
                try:api.stop()
                except Exception as e:faults.append(e)
                try:checked_trace(api,lang,pg,fixture)
                except Exception as e:faults.append(e)
                if faults:raise RuntimeError("owned instance cleanup/trace failed") from faults[0]
            # Separate owned API with whitespace-only signing secret;
            # ordinary hash still valid and exact HMAC is intentionally made.
            bad_app=root/(lang+"-unicode-secret");bad_app.mkdir()
            bad_secret="\u0085\u00a0\u2003\u202f\u3000"*4
            bad_env=dict(case_env,INTERNAL_API_SECRET=bad_secret)
            bad=OwnedApi(paths[lang],bad_app,db,TOKEN,bad_env);instances.append(bad)
            try:
                bad.wait_ready()
                with WS(bad.instance[2],auth=cookie(secret=bad_secret)) as w:w.expect_close(4401)
            finally:
                faults=[]
                try:bad.stop()
                except Exception as e:faults.append(e)
                try:checked_trace(bad,lang,pg,fixture)
                except Exception as e:faults.append(e)
                if faults:raise RuntimeError("owned Unicode secret fixture cleanup/trace failed") from faults[0]
        assert projections["RUST"]==projections["C"],projections
        clean=True
    finally:
        errors=[]
        for api in instances:
            # Stop is single-attempt; do not signal a stale/reaped leader.
            if not api.attempted:
                try:api.stop()
                except Exception as e:errors.append(e)
            if not api.absent:errors.append(RuntimeError("owned API group absence unproved"))
        try:pg.close()
        except Exception as e:errors.append(e)
        # Preserve root for inspection if any test/cleanup failed.
        if clean and not errors:
            assert identity(root)==root_id and all(api.absent for api in instances)
            import shutil
            shutil.rmtree(root)
        if errors:raise RuntimeError("private cleanup failed") from errors[0]
    print("PASS B77 private actual WebSocket wire + guarded synthetic resources; no deployment",flush=True)
if __name__=="__main__":
    assert __debug__
    run()
