#!/usr/bin/env python3
"""Actual canonical GET Rust/C paired render management read contracts.
Only a disposable no-network PostgreSQL and fabricated rows; no control routes.
This is bounded HTTP evidence, not approval to operate any execution.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import signal
import socket
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.parse import urlencode
from urllib.request import Request, build_opener, ProxyHandler, HTTPRedirectHandler
from uuid import UUID, uuid4

import source_recovery_differential as f
from manual_publish_admission_differential import stop_trace
from subtitle_dictionary_differential import wire_equal

PREFIX="/api/v1/render-management/"
ENROLL="enrollments"
EXE="executions"
FIELDS={"id","render_job_id","worker_id","attempt","state","transfer_mode","progress","lease_until",
        "render_spec","worker_name","task_id","job_status","metrics","log_tail","error_message",
        "heartbeat_at","started_at","finished_at"}
NATIVE_FIELDS={"runtime_engine","control_supported","cancel_supported","requeue_supported"}
ENROLL_FIELDS={"id","label","status","expires_at","consumed_at","worker_id","created_at"}
MARKER="synthetic-render-read-fixture"
STAMP="2026-01-01T00:00:00Z"
OPAQUE={"marker":MARKER,"nested":[None,True,7,1.25,{"started_at":"opaque-date +08:00","unicode":"合成 Ω"}]}

class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self,*args,**kwargs):
        return None

OPENER=build_opener(ProxyHandler({}),NoRedirect())
def request(port, endpoint, query=None, auth="valid"):
    if endpoint=="health":
        path="/health"
    else:
        assert endpoint in (ENROLL,EXE) or re.fullmatch(r"executions/[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}",endpoint)
        path=PREFIX+endpoint
    if query:
        assert endpoint==EXE and set(query)<= {"worker_id","task_id","state","limit"}
        path+="?"+urlencode(query)
    url=f"http://127.0.0.1:{port}{path}"
    headers={}
    if auth=="valid":headers["x-videoroll-v2-internal-token"]=f.TOKEN
    if auth=="wrong":headers["x-videoroll-v2-internal-token"]="wrong-fabricated-token"
    try:r=OPENER.open(Request(url,headers=headers,method="GET"),timeout=15)
    except HTTPError as e:r=e
    with r:
        assert r.geturl()==url,"redirect blocked"
        mime=r.headers.get("Content-Type")
        raw=r.read()
        body=json.loads(raw) if mime=="application/json" else raw.decode("utf-8",errors="replace")
        return (r.status,mime,body)

def start(binary,root,db,label,native):
    binary=binary.resolve(strict=True)
    with socket.socket() as sock:sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    trace=root/(label+".trace");log=(root/(label+".log")).open("wb")
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",
        VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE="true" if native else "false",
        VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="false",VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL="false")
    proc=subprocess.Popen(["strace","-f","-qq","-s","1024","-e","trace=execve,execveat,connect",
       "-o",str(trace),str(binary),"api"],env=env,stdout=log,stderr=log,start_new_session=True)
    inst=(proc,log,port,trace);ready=False
    try:
        for _ in range(120):
            if proc.poll() is not None:break
            try:
                if request(port,"health")[0]==200:
                    ready=True;return inst
            except OSError:pass
            time.sleep(.1)
        raise RuntimeError("isolated API startup failed: "+label)
    finally:
        if not ready:
            errors=stop_owned(inst)
            if errors:raise RuntimeError("owned startup cleanup failure") from errors[0]

def stop_owned(inst):
    errors=[]
    try:stop_trace(inst)
    except Exception as error:
        errors.append(error)
        try:os.killpg(inst[0].pid,signal.SIGKILL)
        except ProcessLookupError:pass
        except Exception as kill_error:errors.append(kill_error)
        try:inst[0].wait(timeout=8)
        except Exception as wait_error:errors.append(wait_error)
        try:inst[1].close()
        except Exception as close_error:errors.append(close_error)
    return errors

def trace_only(inst,binary,root):
    lines=inst[3].read_text(errors="replace").splitlines()
    execs=[l for l in lines if "execve(" in l or "execveat(" in l]
    path=str(binary.resolve(strict=True))
    assert len(execs)==1 and f'execve({json.dumps(path)}, [{json.dumps(path)}, "api"],' in execs[0] and "= 0" in execs[0],"unexpected argv"
    conns=[l for l in lines if "connect(" in l]
    pg='sun_path='+json.dumps(str(root/"pg"/".s.PGSQL.5432"))
    permitted_pg=[l for l in conns if "AF_UNIX" in l and pg in l]
    permitted_nscd=[l for l in conns if "AF_UNIX" in l and 'sun_path="/var/run/nscd/socket"' in l and "= -1 ENOENT" in l]
    assert permitted_pg and len(conns)==len(permitted_pg)+len(permitted_nscd),"unexpected nonfixture connection"

def js(value):
    return f.literal(json.dumps(value,ensure_ascii=False))+"::jsonb"

class PrivatePG:
    """One owned local Docker container; never address an existing one."""
    def __init__(self,root):
        self.root=root
        self.label=secrets.token_hex(16)
        self.name="vr-render-read-fixture-"+secrets.token_hex(8)
        self.container=None
        self.sock=root/"pg";self.sock.mkdir(mode=0o777);os.chmod(self.sock,0o777)
        self.config=root/"docker";self.config.mkdir(mode=0o700)
        self.argv=["docker","--host","unix:///var/run/docker.sock","--config",str(self.config)]
        self.env={"PATH":os.environ["PATH"],"HOME":str(root)}
    def call(self,*args,**kw):
        return subprocess.run(self.argv+list(args),env=self.env,check=True,**kw)
    def capture(self,*args):
        return self.call(*args,capture_output=True,text=True).stdout.strip()
    def proof(self,ident,*,inspect_isolation=False):
        rows=json.loads(self.capture("inspect",ident));assert len(rows)==1
        item=rows[0]
        assert re.fullmatch(r"[0-9a-f]{64}",item["Id"]) and item["Name"]=="/"+self.name
        assert item["Config"]["Labels"].get("vr.render-read-fixture")==self.label
        if inspect_isolation:
            assert item["HostConfig"]["NetworkMode"]=="none"
            assert not item["HostConfig"].get("PortBindings")
            assert any(m["Source"]==str(self.sock) and m["Destination"]=="/var/run/postgresql" for m in item["Mounts"])
        return item["Id"]
    def init(self):
        from urllib.parse import quote
        ident=self.capture("create","--pull=never","--network","none","--name",self.name,
            "--label","vr.render-read-fixture="+self.label,"-v",str(self.sock)+":/var/run/postgresql",
            "-e","POSTGRES_PASSWORD="+f.PASSWORD,"pgvector/pgvector:pg18")
        assert re.fullmatch(r"[0-9a-f]{64}",ident)
        self.container=self.proof(ident)
        assert self.container==ident and self.proof(ident,inspect_isolation=True)==ident
        self.call("start",self.container,stdout=subprocess.DEVNULL)
        for _ in range(120):
            ready=subprocess.run(self.argv+["exec",self.container,"pg_isready","-h","127.0.0.1","-U","postgres"],
                env=self.env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            if ready.returncode==0 and (self.sock/".s.PGSQL.5432").exists():break
            time.sleep(.25)
        else:raise RuntimeError("owned private PG unavailable")
        for path in [f.ROOT/"backend/c/tests/bootstrap_legacy_for_integration.sql",*sorted((f.ROOT/"migrations/sql").glob("*.sql"))]:
            with path.open("rb") as src:
                self.call("exec","-i",self.container,"psql","-U","postgres","-q","-v","ON_ERROR_STOP=1",
                    stdin=src,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
        return f"postgresql://postgres:{f.PASSWORD}@localhost/postgres?host="+quote(str(self.sock),safe="")
    def sql(self,q):
        assert self.container is not None
        return self.capture("exec",self.container,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",q)
    def cleanup(self):
        ident=self.container
        if ident is None:
            # Creation may have failed after Docker reserved the name. Never
            # remove by that name: require our unique ownership label and ID.
            try:ident=self.proof(self.name)
            except subprocess.CalledProcessError:return
        assert self.proof(ident)==ident
        self.call("rm","-f","-v",ident,stdout=subprocess.DEVNULL)

def binary_fence():
    for binary,key in ((f.RUST,"VIDEOROLL_RUST_TEST_SHA256"),(f.C,"VIDEOROLL_C_TEST_SHA256")):
        expected=os.environ[key];assert re.fullmatch(r"[0-9a-f]{64}",expected)
        assert binary.is_absolute() and binary.is_file()
        with binary.open("rb") as source:actual=hashlib.file_digest(source,"sha256").hexdigest()
        assert actual==expected,"exact binary provenance fence failed"

def snapshot():
    # Entire synthetic public base-table population, not real records; only
    # return digests to ensure API reads did not mutate any fixture table.
    tables=f.sql("SELECT tablename FROM pg_tables WHERE schemaname='public' ORDER BY tablename").splitlines()
    assert tables and all(re.fullmatch(r"[a-zA-Z0-9_]+",t) for t in tables)
    expressions=[f"(SELECT md5(COALESCE(string_agg(to_jsonb(x)::text,E'\\n' ORDER BY to_jsonb(x)::text),'')) FROM public.\"{t}\" x)" for t in tables]
    return hashlib.sha256((str(tables)+f.sql("SELECT concat_ws('|',"+",".join(expressions)+")")).encode()).hexdigest()

def synthetic_uuid(prefix,n):
    return UUID(f"{prefix}-0000-4000-8000-{n:012d}").hex[:8]+"-0000-4000-8000-"+f"{n:012d}"

def seed():
    w1,w2,wn,t1,t2,tn,j1,j2=[str(uuid4()) for _ in range(8)]
    f.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,runtime_engine)
      VALUES('{w1}','fixture-p1','marker-P1','linux','python'),
            ('{w2}','fixture-p2','marker-P2','linux','python'),
            ('{wn}','fixture-n1','marker-N1','linux','rust-v2');
      INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
      VALUES('{t1}','local','own','created','python'),('{t2}','local','own','created','python'),
            ('{tn}','local','own','created','rust');
      INSERT INTO render_jobs(id,task_id,status) VALUES('{j1}','{t1}','running'),('{j2}','{t2}','failed');
      INSERT INTO render_executions(id,render_job_id,worker_id,attempt,state,transfer_mode,progress,
        render_spec,metrics,log_tail,error_message,started_at,finished_at,heartbeat_at,lease_until,created_at,updated_at)
      SELECT ('10000001-0000-4000-8000-'||lpad(n::text,12,'0'))::uuid,
        CASE WHEN n%2=0 THEN '{j1}'::uuid ELSE '{j2}'::uuid END,
        CASE WHEN n%2=0 THEN '{w1}'::uuid ELSE '{w2}'::uuid END,n,
        CASE WHEN n%3=0 THEN 'failed' WHEN n%3=1 THEN 'running' ELSE 'succeeded' END,
        'http',n%101,{js(OPAQUE)},{js({"marker":MARKER,"fps":18.5})},'marker log',
        CASE WHEN n%3=0 THEN 'marker error' ELSE NULL END,
        '2026-01-01T08:00:00.120+08:00','2026-01-01T00:00:01.123450Z',NULL,NULL,
        '2026-01-01'::timestamptz+n*interval '1 second','2026-01-01T00:00:03Z'
      FROM generate_series(1,505) n;
      INSERT INTO render_worker_enrollments(id,label,status,expires_at,consumed_at,worker_id,created_at,runtime_engine)
      SELECT ('10000002-0000-4000-8000-'||lpad(n::text,12,'0'))::uuid,'py-'||n,
        CASE WHEN n%2=0 THEN 'consumed' ELSE 'active' END,'2099-01-01T08:00:00.010+08:00',
        CASE WHEN n%2=0 THEN '2026-01-01T00:00:00.123450Z'::timestamptz ELSE NULL END,
        CASE WHEN n%2=0 THEN '{w1}'::uuid ELSE NULL END,
        '2026-01-01'::timestamptz+n*interval '1 second','python' FROM generate_series(1,103) n;
      INSERT INTO render_worker_enrollments(id,label,status,expires_at,consumed_at,worker_id,created_at,runtime_engine)
      SELECT ('10000003-0000-4000-8000-'||lpad(n::text,12,'0'))::uuid,'native-'||n,
        CASE WHEN n%2=0 THEN 'consumed' ELSE 'active' END,'2099-01-01T08:00:00.010+08:00',
        CASE WHEN n%2=0 THEN '2026-01-01T00:00:00.123450Z'::timestamptz ELSE NULL END,
        CASE WHEN n%2=0 THEN '{wn}'::uuid ELSE NULL END,
        '2026-01-01'::timestamptz+n*interval '1 second','rust-v2' FROM generate_series(1,104) n;""")
    native=[]
    for n,state in enumerate(("completed","running","uploading","queued"),1):
        run,job,execution=[str(uuid4()) for _ in range(3)]
        f.sql(f"""INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,current_stage)
          VALUES('{run}','{tn}',{n},'rust-v2','videoroll.rust.pipeline','succeeded','render');
          INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status)
          VALUES('{job}','fixture:{job}','rust-v2','{tn}','{run}','render',{n},'succeeded');
          INSERT INTO render_executions(id,job_id,task_id,workflow_id,worker_id,runtime_engine,state,attempt,lease_until,
            started_at,updated_at,heartbeat_at,created_at,render_spec,metrics)
          VALUES('{execution}','{job}','{tn}','{run}',{"NULL" if state in ("completed","queued") else f.literal(wn)},
            'rust-v2','{state}',1,NULL,'2026-01-01T00:00:00.010Z',
            '2026-01-01T08:00:00.123456+08:00','2026-01-01T00:00:00Z',
            '2099-01-01'::timestamptz+{n}*interval '1 second',{js(OPAQUE)},{js({"heartbeat_at":"opaque +08:00"})})""")
        native.append((execution,job,state))
    return dict(w1=w1,w2=w2,wn=wn,t1=t1,t2=t2,tn=tn,native=native)

def run_mode(root,db,data,native):
    tag="native" if native else "legacy"
    instances=[]
    n=0;mismatches=[]
    before=snapshot()
    try:
        for binary,label in ((f.RUST,"rust"),(f.C,"c")):
            instances.append((binary,start(binary,root,db,tag+"-"+label,native)))
        def pair(endpoint,query=None,auth="valid",expected=200):
            nonlocal n
            a,b=(request(inst[2],endpoint,query,auth) for _,inst in instances)
            assert snapshot()==before,"read mutated fixture DB"
            assert a[0]==b[0]==expected and a[1]==b[1]=="application/json" and wire_equal(a[2],b[2]),(tag,endpoint,query,auth,a[0:2],b[0:2],repr(a[2])[:600],repr(b[2])[:600])
            n+=1
            return a[2]
        by_number=lambda i:synthetic_uuid("10000001",i)
        all_py=[by_number(i) for i in range(505,0,-1)]
        all_native=[r[0] for r in reversed(data["native"])]
        all_visible=(all_native if native else [])+all_py
        invites=pair(ENROLL)
        assert len(invites)==100 and [x["id"] for x in invites]==[synthetic_uuid("10000003" if native else "10000002",i) for i in range(104 if native else 103,4 if native else 3,-1)]
        for x in invites:
            assert set(x)==ENROLL_FIELDS and x["expires_at"]=="2099-01-01T00:00:00.010Z"
            i=int(x["label"].split("-")[1]);assert (x["status"],x["worker_id"],x["consumed_at"])==(
                ("consumed",data["wn"] if native else data["w1"],"2026-01-01T00:00:00.123450Z") if i%2==0 else ("active",None,None))
        def list_ids(query,expected_ids):
            rows=pair(EXE,query)
            assert [r["id"] for r in rows]==expected_ids
            for r in rows:assert set(r)==FIELDS|(NATIVE_FIELDS if native else set())
            return rows
        list_ids(None,all_visible[:100])
        for limit in (-1,0,1,2,100,499,500,501,9223372036854775807,-9223372036854775808):
            list_ids({"limit":limit},all_visible[:max(1,min(500,limit))])
        list_ids({"state":""},all_visible[:100])
        for state,mod in (("failed",0),("running",1),("succeeded",2)):
            prefix=[r[0] for r in reversed(data["native"]) if (r[2]=="completed" and state=="succeeded") or r[2]==state] if native else []
            list_ids({"state":state,"limit":500},prefix+[by_number(i) for i in range(505,0,-1) if i%3==mod])
        list_ids({"state":"completed"},[])
        list_ids({"state":"unknown-marker"},[])
        for key,ident,mod in (("worker_id",data["w1"],0),("worker_id",data["w2"],1),("task_id",data["t1"],0),("task_id",data["t2"],1)):
            list_ids({key:ident,"limit":500},[by_number(i) for i in range(505,0,-1) if i%2==mod])
            list_ids({key:ident,"state":"failed","limit":500},[by_number(i) for i in range(505,0,-1) if i%2==mod and i%3==0])
        list_ids({"worker_id":data["w1"],"task_id":data["t2"]},[])
        list_ids({"worker_id":str(uuid4())},[])
        list_ids({"task_id":str(uuid4())},[])
        list_ids({"task_id":data["tn"]},all_native if native else [])
        list_ids({"worker_id":data["wn"]},[r[0] for r in reversed(data["native"]) if r[2] in ("running","uploading")] if native else [])
        for i in (1,2,3,100,505):
            r=pair(EXE+"/"+by_number(i))
            assert set(r)==FIELDS|(NATIVE_FIELDS if native else set())
            assert r["id"]==by_number(i) and r["attempt"]==i and r["progress"]==i%101 and r["render_spec"]==OPAQUE
            assert r["started_at"]=="2026-01-01T00:00:00.120Z" and r["finished_at"]=="2026-01-01T00:00:01.123450Z"
            assert r["lease_until"] is None and r["heartbeat_at"] is None
        for ident,job,state in data["native"]:
            r=pair(EXE+"/"+ident,expected=200 if native else 404)
            if native:
                assert set(r)==FIELDS|NATIVE_FIELDS and r["runtime_engine"]=="rust-v2"
                assert r["render_job_id"]==job and r["state"]==("succeeded" if state=="completed" else state)
                assert r["heartbeat_at"]==("2026-01-01T00:00:00.123456Z" if state in ("running","uploading") else "2026-01-01T00:00:00Z")
                assert r["metrics"]=={"heartbeat_at":"opaque +08:00"}
                assert not any(r[k] for k in ("control_supported","cancel_supported","requeue_supported"))
            else:assert r=={"detail":"resource not found: render execution not found"}
        missing=str(uuid4())
        assert pair(EXE+"/"+missing,expected=404)=={"detail":"resource not found: render execution not found"}
        for auth in ("none","wrong"):
            for endpoint in (ENROLL,EXE,EXE+"/"+by_number(1)):
                assert pair(endpoint,auth=auth,expected=401)=={"detail":"not authorized"}
        assert snapshot()==before
        print("PASS",tag,n,"canonical GET status/MIME/exact typed DTO pairs; DB unchanged",flush=True)
    finally:
        cleanup_errors=[]
        # Stop every owned group first, regardless of any individual stop or
        # trace failure; only then inspect strictly retained trace evidence.
        for _,inst in reversed(instances):
            cleanup_errors.extend(stop_owned(inst))
        for binary,inst in instances:
            try:trace_only(inst,binary,root)
            except Exception as error:cleanup_errors.append(error)
        if cleanup_errors:raise RuntimeError("owned API cleanup/trace failure") from cleanup_errors[0]
    return n

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert not any("proxy" in key.lower() or key.startswith("DOCKER_") for key in os.environ)
    links=json.loads(subprocess.check_output(["ip","-json","link","show"],text=True))
    assert len(links)==1 and links[0]["ifname"]=="lo" and "UP" in links[0]["flags"]
    for family in ("-4","-6"):
        assert json.loads(subprocess.check_output(["ip","-json",family,"route","show"],text=True))==[]
    current=os.stat("/proc/self/ns/net");host=os.stat("/proc/1/ns/net")
    assert (current.st_dev,current.st_ino)!=(host.st_dev,host.st_ino),"not in private netns"
    binary_fence()
    with tempfile.TemporaryDirectory(prefix="vr-render-canon-") as tmp:
        root=Path(tmp);pg=PrivatePG(root)
        try:
            db=pg.init();f.sql=pg.sql;data=seed()
            count=run_mode(root,db,data,False)+run_mode(root,db,data,True)
            print("PASS",count,"exact canonical HTTP GET pairs across three routes; no contract promotion",flush=True)
        finally:
            try:pg.cleanup()
            finally:binary_fence()

if __name__=="__main__":main()
