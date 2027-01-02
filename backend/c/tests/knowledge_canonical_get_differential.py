#!/usr/bin/env python3
"""Actual canonical GET knowledge/items Rust/C, isolated synthetic PG only.

No API mutation, provider/model, external network, path-alias probing, or
full contract_verified assertion. Scoped canonical pagination errors are compared.
"""
import argparse
import hashlib
import hmac
import http.client
import json
import math
import os
from pathlib import Path
import secrets
import signal
import socket
import subprocess
import tempfile
import time
from urllib.parse import quote, urlencode

ROOT=Path(__file__).resolve().parents[3]
PATH="/usr/bin:/bin:/usr/sbin:/sbin"
ROUTE="/subtitle/knowledge/items"
PUBLIC={"id","item_type","term","translation","target_lang","domain","aliases","title","content",
        "description","sources","confidence","status","created_by","usage_count","embedding_model",
        "last_verified_at","created_at","updated_at"}
API_HEADER="x-videoroll-v2-internal-token"
SERVICE_HEADER="x-videoroll-internal-token"

def checked(cmd,env,**kw):
    return subprocess.run(cmd,env=env,check=True,timeout=90,**kw)

def command(cmd,env):
    return checked(cmd,env,text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE).stdout.strip()

def wire(a,b):
    if type(a) is not type(b):return False
    if isinstance(a,list):return len(a)==len(b) and all(wire(x,y) for x,y in zip(a,b))
    if isinstance(a,dict):return a.keys()==b.keys() and all(wire(a[k],b[k]) for k in a)
    if isinstance(a,float) and a==b==0:return math.copysign(1,a)==math.copysign(1,b)
    return a==b

def namespace_check(env,parent):
    assert os.readlink("/proc/self/ns/net")!=parent,"external network namespace"
    def isolated():
        links=command(["ip","-o","link","show"],env).splitlines()
        assert len(links)==1 and ": lo:" in links[0],links
        assert not command(["ip","route","show"],env)
        assert not command(["ip","-6","route","show"],env)
        return links[0]
    isolated()
    checked(["ip","link","set","lo","up"],env)
    assert "UP" in isolated().split("<",1)[1].split(">",1)[0].split(",")

class Fixture:
    def __init__(self,root,env):
        self.root=root
        self.env=env
        self.password=secrets.token_hex(16)
        self.token=secrets.token_hex(32)
        self.secret=secrets.token_hex(24)
        self.hmac="v1."+hmac.new(self.secret.encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()
        self.label=secrets.token_hex(12)
        self.name="vr-knowledge-get-fixture-"+self.label
        self.sock=root/"pg"
        self.sock.mkdir(mode=0o777);self.sock.chmod(0o777)
        self.container=None
        self.db=None
    def docker(self,*argv):
        return ["docker","--host","unix:///var/run/docker.sock",*argv]
    def inspect(self):
        # Explicit local socket, no global Docker listing or inherited credentials.
        fmt='{{.Id}}|{{index .Config.Labels "vr.fixture"}}|{{.HostConfig.NetworkMode}}|{{json .HostConfig.PortBindings}}'
        p=subprocess.run(self.docker("inspect","--format",fmt,self.name),env=self.env,
                         text=True,capture_output=True,timeout=15)
        if p.returncode:return None
        values=p.stdout.strip().split("|")
        assert len(values)==4 and values[1]==self.label and values[2]=="none",values
        assert json.loads(values[3]) in ({},None),values
        return values[0]
    def init(self):
        # Cached image; no pull or port publication.
        self.container=command(self.docker("run","-d","--pull=never","--network","none","--name",self.name,
                       "--label","vr.fixture="+self.label,"-v",str(self.sock)+":/var/run/postgresql",
                       "-e","POSTGRES_PASSWORD="+self.password,"pgvector/pgvector:pg18"),self.env)
        assert len(self.container)==64 and all(c in "0123456789abcdef" for c in self.container)
        assert self.inspect()==self.container
        # The entrypoint can expose a temporary init server before exec'ing final postgres.
        deadline=time.monotonic()+60
        for _ in range(120):
            if time.monotonic()>=deadline:raise RuntimeError("private final PostgreSQL readiness deadline")
            pid=subprocess.run(self.docker("exec",self.container,"cat","/proc/1/comm"),
                               env=self.env,capture_output=True,timeout=5)
            if pid.returncode==0 and pid.stdout.strip()==b"postgres" and not pid.stderr.strip():
                p=subprocess.run(self.docker("exec",self.container,"pg_isready","-h","/var/run/postgresql","-U","postgres"),
                                 env=self.env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=5)
                if p.returncode==0 and (self.sock/".s.PGSQL.5432").exists():break
            time.sleep(.25)
        else:raise RuntimeError("private final PostgreSQL unavailable")
        for file in [ROOT/"backend/c/tests/bootstrap_legacy_for_integration.sql",*sorted((ROOT/"migrations/sql").glob("*.sql"))]:
            with file.open("rb") as source:
                try:
                    checked(self.docker("exec","-i",self.container,"psql","-U","postgres","-q","-v","ON_ERROR_STOP=1"),
                            self.env,stdin=source,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                except subprocess.CalledProcessError as exc:
                    raise RuntimeError(f"private psql failed: stage={file.name} rc={exc.returncode}") from None
        self.db=f"postgresql://postgres:{self.password}@localhost/postgres?host="+quote(str(self.sock),safe="")
    def sql(self,statement):
        assert self.container and self.inspect()==self.container
        return command(self.docker("exec",self.container,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",statement),self.env)
    def snapshot(self):
        # All relevant rows, not just counts, and no nonfixture database.
        return self.sql("""SELECT md5(jsonb_build_object(
          'knowledge',(SELECT jsonb_agg(to_jsonb(k) ORDER BY id) FROM translation_knowledge_items k),
          'settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a),
          'usage',(SELECT jsonb_agg(to_jsonb(u) ORDER BY id) FROM ai_usage_events u),
          'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
          'runs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY id) FROM translation_agent_runs r),
          'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM subtitle_jobs j),
          'operations',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o),
          'dictionary',(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM translation_dictionary_entries e),
          'sources',(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM translation_dictionary_sources s))::text)""")
    def close(self):
        owner=self.inspect()
        if owner is not None:
            assert self.container is None or owner==self.container
            checked(self.docker("rm","-f","-v",owner),self.env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
            assert self.inspect() is None

def request(port,path,headers=None):
    # Explicit numeric loopback, no proxy, no automatic redirects, GET only.
    assert path=="/health" or path.split("?",1)[0] in (ROUTE,"/api/v1"+ROUTE)
    c=http.client.HTTPConnection("127.0.0.1",port,timeout=10)
    try:
        c.request("GET",path,headers=headers or {})
        response=c.getresponse()
        assert response.getheader("Location") is None
        mime=response.getheader("Content-Type")
        raw=response.read(4*1024*1024+1)
        assert len(raw)<=4*1024*1024
        if mime and mime.split(";",1)[0].lower()=="application/json":
            body=json.loads(raw)
        else:
            body=raw.decode("utf-8",errors="strict")
        return response.status,mime,body
    finally:c.close()

def start(binary,label,service,fixture,*,role="subtitle-service",db=None,settings_fixture=False):
    root=fixture.root/label;root.mkdir()
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    tail=["service",role] if service else ["api"]
    argv=[str(binary),*tail]
    trace=root/"trace"
    log=(root/"server.log").open("wb")
    env={"PATH":PATH,"HOME":str(root),"DATABASE_URL":fixture.db if db is None else db,"VIDEOROLL_V2_STORAGE_ROOT":str(root),
         "VIDEOROLL_V2_INTERNAL_TOKEN":fixture.token,"INTERNAL_API_SECRET":fixture.secret,
         "VIDEOROLL_V2_BIND":f"127.0.0.1:{port}","VIDEOROLL_V2_YT_DLP":"/bin/false",
         "VIDEOROLL_V2_WORKERS":"1","VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI":"false",
         "VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH":"false","VIDEOROLL_V2_ENABLE_SAU_PUBLISH":"false",
         "VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP":"false",
         "VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES":"false",
         "NO_PROXY":"127.0.0.1,localhost","no_proxy":"127.0.0.1,localhost"}
    if settings_fixture:
        runtime = root / 'runtime'
        runtime.mkdir(mode=0o700)
        env.update(VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES='true',
                   VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime), VIDEOROLL_YOUDUB_RUNTIME=str(runtime))
    try:
        p=subprocess.Popen(["strace","-ff","-qq","-s","1024","-e","trace=execve,execveat,connect",
                            "-o",str(trace),*argv],env=env,stdout=log,stderr=log,start_new_session=True)
    except BaseException:
        log.close();raise
    inst=(p,log,port,trace,argv)
    try:
        for _ in range(120):
            if p.poll() is not None:break
            try:
                if request(port,"/health")[0]==200:return inst
            except (OSError,http.client.HTTPException):pass
            time.sleep(.1)
        raise RuntimeError("isolated application startup failed: "+label)
    except BaseException:
        stop(inst,fixture,require_connect=False);raise

def stop(inst,fixture,require_connect=True):
    p,log,_,trace,argv=inst
    try:
        try:os.killpg(p.pid,signal.SIGTERM)
        except ProcessLookupError:pass
        try:p.wait(timeout=8)
        except subprocess.TimeoutExpired:os.killpg(p.pid,signal.SIGKILL);p.wait(timeout=8)
    finally:log.close()
    lines=[line for t in trace.parent.glob(trace.name+".*") for line in t.read_text(errors="strict").splitlines()]
    execs=[x for x in lines if "execve(" in x or "execveat(" in x]
    expected=f"execve({json.dumps(argv[0])}, {json.dumps(argv)},"
    assert len(execs)==1 and expected in execs[0] and execs[0].endswith("= 0"),"unexpected exec identity"
    connects=[x for x in lines if "connect(" in x]
    pg=0
    for x in connects:
        if "AF_UNIX" in x and f'sun_path="{fixture.sock}/.s.PGSQL.5432"' in x:pg+=1
        elif "AF_UNIX" in x and 'sun_path="/var/run/nscd/socket"' in x and "= -1 ENOENT" in x:pass
        else:raise AssertionError("unexpected traced connect destination")
    if require_connect:assert pg>0

def seed(f):
    ids=[f"10000000-0000-0000-0000-{i:012d}" for i in range(1,4)]
    a,b,c=ids
    f.sql(f"""INSERT INTO translation_knowledge_items
      (id,item_type,term,normalized_term,translation,target_lang,domain,aliases,title,content,
       description,sources,confidence,status,created_by,usage_count,embedding,embedding_model,
       embedding_text_hash,last_verified_at,created_at,updated_at)
      VALUES
      ('{a}','term','fixture alpha','fixture-hidden-normalized','标记','zh','fiction-a',
       '["Alias","标记"]','','','fictional description',
       '[{{"source":"fixture","created_at":"opaque-not-a-timestamp"}}]',
       .9,'approved','dictionary_import',4,'[1,2,3]','fixture-model','fixture-hidden-hash',
       '2026-01-01T05:30:00.123+05:30','2026-01-01T00:00:00Z','2026-01-03T00:00:00.000999Z'),
      ('{b}','document','','','', 'zh','fiction-b',
       '{{"legacy":"bad"}}','fixture beta','fictional alpha','fixture detail',
       '"legacy-source"',.8,'pending','manual',1,NULL,'','','2026-01-02T05:30:00.123456+05:30',
       '2026-01-02T00:00:00.123Z','2026-01-03T00:00:00.001Z'),
      ('{c}','term','fixture gamma','fixture gamma','丙','zh','fiction-a',
       'null','','','fixture other','[]',.99,'rejected','manual',0,
       NULL,'','',NULL,'2026-01-01T00:00:00Z','2026-01-02T00:00:00Z')""")
    return ids

def seed_wire(f):
    tags=[("zero","0",0.0),("one","1",1.0),("negative-zero","'-0'::float8",-0.0),
          ("decimal","0.125",0.125),("tiny","0.000001",0.000001),("integer","42",42.0),
          ("nan","'NaN'::float8",None),("infinity","'Infinity'::float8",None),("negative-infinity","'-Infinity'::float8",None)]
    for i,(tag,confidence,_) in enumerate(tags,1):
        f.sql(f"""INSERT INTO translation_knowledge_items(id,item_type,term,normalized_term,domain,
         aliases,sources,confidence,embedding,embedding_model,embedding_text_hash,created_at,updated_at)
         VALUES ('20000000-0000-0000-0000-{i:012d}','term','wire-{tag}','fixture-hidden','wire',
         '[{{"created_at":"opaque","nested":[1,2]}}]','[{{"created_at":"opaque","nested":[1,2]}}]',
         {confidence},'[1,2,3]','fixture-model','fixture-hidden-hash',
         '2026-01-01T00:00:00.123456+08:00','2026-02-{i:02d}T00:00:00.120Z')""")
    return tags

def seed_bulk(f):
    f.sql("""INSERT INTO translation_knowledge_items(id,term,normalized_term,domain,created_at,updated_at)
      SELECT ('30000000-0000-0000-0000-'||lpad(i::text,12,'0'))::uuid,'bulk-marker-'||i,
      'bulk-marker-'||i,'bulk-fixture','2026-03-01T00:00:00Z',
      '2026-03-01T00:00:00Z'::timestamptz+i*interval '1 second' FROM generate_series(1,503) i""")

def verify_pair(f,instances):
    entries=[("api","/api/v1",API_HEADER,f.token,instances[0],instances[1]),
             ("service","",SERVICE_HEADER,f.hmac,instances[2],instances[3])]
    counts={"exact":0,"pagination_error_exact":0}
    def pair(entry,params,expected_status=200,auth="correct",before=None,error=None):
        name,prefix,header,token,r,c=entry
        path=prefix+ROUTE+("?" + urlencode(params) if params else "")
        headers={header:token if auth=="correct" else "fixture-wrong-token"} if auth!="missing" else {}
        a,b=[request(inst[2],path,headers) for inst in (r,c)]
        assert a[0]==b[0]==expected_status,(name,params,auth,a[0],b[0])
        if error is not None:
            expected="Failed to deserialize query string: "+error
            assert a[1]==b[1]=="text/plain; charset=utf-8",(name,params,a,b)
            assert a[2]==b[2]==expected,(name,params,a,b,expected)
            counts["pagination_error_exact"]+=1
            counts["exact"]+=1
        else:
            assert a[1]==b[1]=="application/json" and wire(a[2],b[2]),(name,params,auth,a,b)
            counts["exact"]+=1
        if before is not None:assert f.snapshot()==before
        if expected_status==200:
            assert isinstance(a[2],list)
            for row in a[2]:
                assert row.keys()==PUBLIC and isinstance(row["aliases"],list) and isinstance(row["sources"],list)
                assert type(row["confidence"]) in (float,type(None))
                assert "fixture-hidden" not in json.dumps(row,ensure_ascii=False)
        return a[2]
    before=f.snapshot()
    for e in entries:assert pair(e,{},before=before)==[]
    a,b,c=seed(f);before=f.snapshot()
    filters=[
     ({},[b,a,c]),({"item_type":"term"},[a,c]),({"item_type":" term "},[]),
     ({"status":"approved"},[a]),({"status":" pending "},[]),({"q":"alpha"},[b,a]),
     ({"q":"  ALPHA  "},[b,a]),({"q":"　标记　"},[a]),({"q":"beta"},[b]),
     ({"q":"fixture other"},[c]),({"q":"fiction-a"},[a,c]),({"domain":" fiction-a　"},[a,c]),
     ({"domain":"%tion-%"},[b,a,c]),({"item_type":"term","domain":"fiction-a","status":"rejected"},[c]),
     ({"q":"notfound"},[]),({"item":a},[b,a,c]),({"item_type":"","status":"","q":"","domain":""},[b,a,c]),
     ({"q":"　"},[b,a,c]),({"limit":1,"offset":1},[a]),({"limit":0,"offset":-1},[b]),
     ({"limit":999},[b,a,c]),({"offset":999},[])]
    for e in entries:
        for params,ids in filters:
            rows=pair(e,params,before=before)
            assert [x["id"] for x in rows]==ids,(params,ids)
            if not params:
                by={x["id"]:x for x in rows}
                assert by[a]["updated_at"]=="2026-01-03T00:00:00.000999Z"
                assert by[a]["last_verified_at"]=="2026-01-01T00:00:00.123Z"
                assert by[b]["aliases"]==by[b]["sources"]==[]
                assert by[b]["last_verified_at"]=="2026-01-02T00:00:00.123456Z"
                assert by[c]["last_verified_at"] is None
        pair(e,{},401,auth="missing",before=before)
        pair(e,{},401 if e[0]=="api" else 403,auth="wrong",before=before)
        for field in ("limit","offset"):
            for raw,reason in (
                ("nope","invalid digit found in string"),
                ("","cannot parse integer from empty string"),
                ("+","invalid digit found in string"),
                ("-","invalid digit found in string"),
                (" 1","invalid digit found in string"),
                ("1 ","invalid digit found in string"),
                ("9223372036854775808","number too large to fit in target type"),
                ("-9223372036854775809","number too small to fit in target type"),
            ):
                pair(e,{field:raw},400,before=before,error=field+": "+reason)
            pair(e,[(field,"1"),(field,"2")],400,before=before,
                 error="duplicate field `"+field+"`")
            pair(e,[(field,"1"),(field,"nope")],400,before=before,
                 error="duplicate field `"+field+"`")
            pair(e,[(field,"nope"),(field,"1")],400,before=before,
                 error=field+": invalid digit found in string")
        for first,second in (("limit","offset"),("offset","limit")):
            pair(e,[(first,"nope"),(second,"")],400,before=before,
                 error=first+": invalid digit found in string")
        for params,ids in (
            ({"limit":"+1","offset":"+1"},[a]),
            ({"limit":"-9223372036854775808","offset":"-9223372036854775808"},[b]),
            ({"limit":"9223372036854775807"},[b,a,c]),
            ({"offset":"9223372036854775807"},[]),
            ({"limit":"0"*70+"1","offset":"0"*70+"1"},[a]),
        ):
            assert [x["id"] for x in pair(e,params,before=before)]==ids
    tags=seed_wire(f);before=f.snapshot()
    for e in entries:
        rows=pair(e,{"domain":"wire"},before=before)
        assert [x["term"] for x in rows]==["wire-"+tag for tag,_,_ in reversed(tags)]
        for row,(_,_,val) in zip(rows,reversed(tags)):
            assert wire(row["confidence"],val)
            assert row["created_at"]=="2025-12-31T16:00:00.123456Z"
            assert row["aliases"]==row["sources"]==[{"created_at":"opaque","nested":[1,2]}]
        assert pair(e,{"domain":"wire","limit":2,"offset":1},before=before)==rows[1:3]
    seed_bulk(f);before=f.snapshot()
    for e in entries:
        for params,n,first in (({},100,503),({"limit":501},500,503),({"limit":0},1,503),
                              ({"limit":500,"offset":500},3,3),({"offset":503},0,0)):
            rows=pair(e,{"domain":"bulk-fixture",**params},before=before)
            assert len(rows)==n and (not n or rows[0]["term"]==f"bulk-marker-{first}")
    print("CANONICAL_KNOWLEDGE_GET",json.dumps(counts,sort_keys=True),flush=True)
    print("FULL_CONTRACT_NOT_VERIFIED: canonical GET only; other query/transport behavior and raw ingress untested",flush=True)

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--fixture-netns",action="store_true",required=True)
    p.add_argument("--parent-netns",required=True)
    p.add_argument("--rust",type=Path,required=True);p.add_argument("--rust-sha256",required=True)
    p.add_argument("--c",type=Path,required=True);p.add_argument("--c-sha256",required=True)
    a=p.parse_args()
    bins=[a.rust.resolve(),a.c.resolve()]
    for path,digest in zip(bins,[a.rust_sha256,a.c_sha256]):
        assert path.is_file() and os.access(path,os.X_OK)
        with path.open("rb") as stream:assert hashlib.file_digest(stream,"sha256").hexdigest()==digest
    with tempfile.TemporaryDirectory(prefix="vr-knread-") as tmp:
        root=Path(tmp);env={"PATH":PATH,"HOME":str(root)}
        namespace_check(env,a.parent_netns)
        f=Fixture(root,env);instances=[]
        try:
            f.init()
            for service in (False,True):
                for binary,label in zip(bins,("rust","c")):
                    instances.append(start(binary,label+("-service" if service else "-api"),service,f))
            verify_pair(f,instances)
        finally:
            try:
                failures=[]
                for instance in reversed(instances):
                    try:stop(instance,f)
                    except BaseException as exc:failures.append(exc)
                if failures:raise failures[0]
            finally:f.close()
        print("PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
if __name__=="__main__":main()
