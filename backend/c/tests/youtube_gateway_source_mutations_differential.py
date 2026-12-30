#!/usr/bin/env python3
"""Canonical YouTube source mutation and manual ingest differential only."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta, timezone
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import tempfile
from uuid import uuid4

import dubbing_retry_completion_differential as owned
from manual_dubbing_completion_differential import StartupOwnedPG
from knowledge_canonical_get_differential import namespace_check, PATH

START=datetime.now(timezone.utc)
BROWSER="x-videoroll-v2-internal-token"
SERVICE="x-videoroll-internal-token"
JSON="application/json"
PLAIN="text/plain; charset=utf-8"
DENIED=(404,JSON,{"detail":"youtube browser operation not found"})
NOTFOUND=(404,JSON,{"detail":"Not Found"})
SOURCE_MISSING=(404,JSON,{"detail":"resource not found: source not found"})

class RoleApi(owned.OwnedApi):
    """Reuse reviewed identity/reaping/trace methods, role-specific argv only."""
    def __init__(self,binary,root,pg,internal,env):
        self.root=root;self.root_id=owned.identity(root);self.attempted=False;self.absent=False
        self.netns=os.readlink("/proc/self/ns/net");self.mntns=os.readlink("/proc/self/ns/mnt")
        strace=shutil.which("strace",path=PATH);assert strace is not None
        self.strace_exe=str(Path(strace).resolve(strict=True))
        self.argv_mismatches=0;self.last_argv_observation=(0,0,0,False)
        with socket.socket() as s:s.bind(("127.0.0.1",0));port=s.getsockname()[1]
        argv=[str(binary),*(["service","youtube-ingest"] if internal else ["api"])]
        trace=root/"trace"
        api_env=dict(env,HOME=str(root),DATABASE_URL=pg.db,VIDEOROLL_V2_STORAGE_ROOT=str(root),
            VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",VIDEOROLL_V2_INTERNAL_TOKEN=pg.token,
            INTERNAL_API_SECRET=pg.secret,VIDEOROLL_V2_YT_DLP="/bin/false",VIDEOROLL_V2_WORKERS="1",
            VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false",VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false",
            VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false",VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="false")
        log=(root/"api.log").open("wb")
        self.cmd=[self.strace_exe,"-ff","-qq","-s","4096","-e","trace=execve,execveat,connect",
                  "-o",str(trace),*argv]
        self.expected_argv=bytes((0,)).join(os.fsencode(x) for x in self.cmd)+bytes((0,))
        try:p=subprocess.Popen(self.cmd,env=api_env,stdout=log,stderr=log,start_new_session=True)
        except BaseException:log.close();raise
        self.instance=(p,log,port,trace,argv)
        try:self.leader=owned.proc_stat(p.pid)
        except (OSError,ValueError,IndexError):self.leader=None

def lit(v):return "'"+str(v).replace("'","''")+"'"
def js(v):return json.dumps(v,ensure_ascii=False,separators=(",",":")).encode()

def request(port,method,path,headers,body=None):
    assert method in ("GET","POST","PATCH","DELETE")
    assert path.startswith(("/api/v1/youtube/","/youtube/"))
    assert "%" not in path and "\\" not in path and "//" not in path
    c=http.client.HTTPConnection("127.0.0.1",port,timeout=15)
    try:
        c.request(method,path,headers=headers,body=body)
        r=c.getresponse();raw=r.read(65537);assert len(raw)<=65536 and r.getheader("Location") is None
        mime=r.getheader("Content-Type")
        return r.status,mime,json.loads(raw) if mime==JSON else raw.decode("utf-8",errors="strict")
    finally:c.close()

def snapshot(pg):
    return json.loads(pg.sql("""SELECT jsonb_build_object(
      'sources',(SELECT COALESCE(jsonb_agg(to_jsonb(s) ORDER BY id),'[]') FROM youtube_sources s),
      'ingested',(SELECT COALESCE(jsonb_agg(to_jsonb(v) ORDER BY id),'[]') FROM ingested_videos v),
      'tasks',(SELECT COALESCE(jsonb_agg(to_jsonb(t) ORDER BY id),'[]') FROM tasks t),
      'flows',(SELECT COALESCE(jsonb_agg(to_jsonb(w) ORDER BY id),'[]') FROM pipeline_runs w),
      'jobs',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY id),'[]') FROM operation_inbox j),
      'events',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY id),'[]') FROM workflow_events e),
      'settings',(SELECT COALESCE(jsonb_agg(to_jsonb(s) ORDER BY key),'[]') FROM app_settings s),
      'outbox',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY id),'[]') FROM outbox_events o))"""))

def seed(pg,*,active=False,optional=True):
    t=str(uuid4());external="UC"+uuid4().hex[:22]
    start="'2025-01-02T03:04:05.120+08:00'" if optional else "NULL"
    finish="'2025-01-02T03:04:06.000001+08:00'" if optional else "NULL"
    nonempty="'2025-01-02T03:04:07Z'" if optional else "NULL"
    lock="'fixture-lease'" if active else "NULL";until="'2099-01-01'" if active else "NULL"
    pg.sql(f"""INSERT INTO youtube_sources(id,source_type,source_id,source_url,display_name,license,proof_url,enabled,
       scan_interval_minutes,scan_limit,auto_process,scan_lock_owner,scan_lock_until,last_scan_started_at,
       last_scan_finished_at,last_nonempty_scan_finished_at,last_scan_discovered_count,last_scan_created_count,
       last_scan_started_pipeline_count,last_scan_skipped_duplicates,last_scan_error,last_nonempty_discovered_count,
       total_scan_count,total_failed_scan_count,total_created_count,total_started_pipeline_count,created_at,updated_at)
       VALUES('{t}','channel','{external}',' ','Original display','authorized','https://example.invalid/fixture',
       true,60,20,true,{lock},{until},{start},{finish},{nonempty},9,5,4,3,'fixture error',8,13,2,7,6,
       '2025-01-02T03:04:05.123456+08:00','2025-01-02T03:04:06.123Z')""")
    return t,external

def source(s,t):return next(row for row in s["sources"] if row["id"]==t)
def only_target(before,after,t,delete=False):
    for key in before:
        if key!="sources":assert before[key]==after[key],key
    assert [r for r in before["sources"] if r["id"]!=t]==[r for r in after["sources"] if r["id"]!=t]
    assert len(after["sources"])==len(before["sources"])-(1 if delete else 0)
    if delete:assert all(r["id"]!=t for r in after["sources"])

def utc(value):
    if value is None:return None
    dt=datetime.fromisoformat(value).astimezone(timezone.utc)
    micro=dt.microsecond
    tail="" if micro==0 else f".{micro//1000:03d}" if micro%1000==0 else f".{micro:06d}"
    return dt.strftime("%Y-%m-%dT%H:%M:%S")+tail+"Z"

def checked_dto(body,row,*,active):
    expected=dict(row)
    del expected["scan_lock_owner"];del expected["scan_lock_until"]
    expected["scan_running"]=active
    expected["source_url"]=f"https://www.youtube.com/channel/{row['source_id']}"
    for field in ("created_at","updated_at","last_scan_started_at","last_scan_finished_at","last_nonempty_scan_finished_at"):
        expected[field]=utc(row[field])
    assert body==expected,(set(body)^set(expected),"SourceRead mismatch")
    stamp=datetime.fromisoformat(body["updated_at"].replace("Z","+00:00"))
    assert START-timedelta(seconds=5)<=stamp<=datetime.now(timezone.utc)+timedelta(seconds=5)

def norm(t,external,row):
    expect=dict(row);expect["id"]="SOURCE";expect["source_id"]="CHANNEL"
    if expect.get("source_url"):expect["source_url"]=expect["source_url"].replace(external,"CHANNEL")
    expect["updated_at"]="TRANSACTION_TIME"
    return expect

def changed_exact(pg,port,path,headers,body,t,external,expected,active):
    before=snapshot(pg);reply=request(port,"PATCH",path,headers,body);after=snapshot(pg)
    assert reply[:2]==(200,JSON),reply
    only_target(before,after,t)
    old=source(before,t);new=source(after,t)
    wanted={**old,**expected,"updated_at":new["updated_at"]}
    assert new==wanted,"unrequested field mutation"
    assert new["updated_at"]!=old["updated_at"]
    checked_dto(reply[2],new,active=active)
    return norm(t,external,new),norm(t,external,reply[2])

def run_pair(pg,ports,internal):
    prefix="" if internal else "/api/v1"
    auth={SERVICE:pg.hmac} if internal else {BROWSER:pg.token}
    json_auth={**auth,"Content-Type":"application/json"}
    cases=0;qualified_holds=0
    values=[
      ({},{},False,True),
      ({"license":None,"proof_url":None,"display_name":None,"scan_interval_minutes":None,
        "scan_limit":None,"auto_process":None,"enabled":None},{},True,True),
      ({"proof_url":" \u00a0 ","display_name":"\u2003  "},{"proof_url":None,"display_name":None},False,False),
      ({"proof_url":" \u00a0 https://example.invalid/new \u2003 ","display_name":"  "+("译"*260)+"  ",
        "license":"cc","enabled":False,"auto_process":False,"scan_interval_minutes":1,"scan_limit":200},
       {"proof_url":"https://example.invalid/new","display_name":"译"*255,"license":"cc","enabled":False,
        "auto_process":False,"scan_interval_minutes":1,"scan_limit":200},True,True),
      ({"license":"own","scan_interval_minutes":1440,"scan_limit":1,"enabled":True},
       {"license":"own","scan_interval_minutes":1440,"scan_limit":1},False,True),
      ({"license":"unknown","ignored":{"nested":[1,False,None]}},{"license":"unknown"},False,False),
    ]
    for payload,changes,active,optional in values:
        pair=[]
        for port in ports:
            t,external=seed(pg,active=active,optional=optional)
            path=prefix+"/youtube/sources/"+t+"?ignored=1"
            pair.append(changed_exact(pg,port,path,json_auth,js(payload),t,external,changes,active))
        assert pair[0]==pair[1],"physical and wire pair mismatch";cases+=1
    # application/*+json and parameterized JSON are valid Axum MIME forms.
    for mime in ("application/problem+json","application/json; charset=utf-8"):
        pair=[]
        for port in ports:
            t,external=seed(pg)
            pair.append(changed_exact(pg,port,prefix+"/youtube/sources/"+t,{**auth,"Content-Type":mime},
                b'{"enabled":false}',t,external,{"enabled":False},False))
        assert pair[0]==pair[1];cases+=1

    t,_=seed(pg,active=True)
    target=prefix+"/youtube/sources/"+t
    before=snapshot(pg)
    # Stable business rejection messages and exact validation precedence.
    for payload,detail in [
       ({"scan_interval_minutes":0,"scan_limit":0,"license":"bad"},"scan_interval_minutes must be 1..1440"),
       ({"scan_limit":0,"license":"bad"},"scan_limit must be 1..200"),
       ({"scan_interval_minutes":1441},"scan_interval_minutes must be 1..1440"),
       ({"scan_limit":201},"scan_limit must be 1..200"),
       ({"license":" authorized "},"unsupported source license"),
       ({"license":""},"unsupported source license")]:
        expected=(400,JSON,{"detail":"invalid input: "+detail})
        assert [request(p,"PATCH",target,json_auth,js(payload)) for p in ports]==[expected,expected]
        assert snapshot(pg)==before;cases+=1
    # Typed/syntax/Path error text contains dynamic serde/Axum diagnostics:
    # qualify status+MIME/no-write, not exact dynamic error bytes.
    invalid_bodies=[(b'{"enabled":1}',422),(b'{"auto_process":"false"}',422),
        (b'{"license":false}',422),(b'{"proof_url":1}',422),(b'{"display_name":{}}',422),
        (b'{"scan_limit":1.5}',422),(b'{"scan_interval_minutes":2147483648}',422),
        (b'{"scan_interval_minutes":-2147483649}',422),(b'{"scan_limit":"2"}',422),
        (b'{"scan_limit":1,"scan_limit":2}',422),(b'{"proof_url":null,"proof_url":"set"}',422),
        (b'{"enabled":null,"enabled":true}',422),(b'{"license":"own","licen\\u0073e":"cc"}',422),
        (b'{"scan_interval_minutes":0,"enabled":1}',422),(b'null',422),(b'42',422),(b'[]',422),
        (b'{',400),(b'{"enabled":}',400),(b'{"enabled":true} trailing',400)]
    for data,status in invalid_bodies:
        answers=[request(p,"PATCH",target,json_auth,data) for p in ports]
        assert [x[:2] for x in answers]==[(status,PLAIN)]*2,(status,answers)
        assert snapshot(pg)==before;qualified_holds+=1
    # Duplicate unknown properties are ignored, not a known-field error.
    pair=[]
    for port in ports:
        i,external=seed(pg)
        pair.append(changed_exact(pg,port,prefix+"/youtube/sources/"+i,json_auth,
          b'{"unknown":1,"unknown":2,"enabled":false}',i,external,{"enabled":False},False))
    assert pair[0]==pair[1];cases+=1
    # Original Rust serde positional struct order: license, proof_url,
    # enabled, scan_interval_minutes, scan_limit, auto_process, display_name.
    # Exercise both the API wildcard and independent service role with the
    # same immutable row audit. Literal null is outer None (not SQL NULL).
    for payload,changes in [
        ([None,None,None,None,None,None,None],{}),
        (["cc","  https://example.invalid/new  ",False,1440,1,False,"  "+("译"*260)+"  "],
         {"license":"cc","proof_url":"https://example.invalid/new","enabled":False,
          "scan_interval_minutes":1440,"scan_limit":1,"auto_process":False,"display_name":"译"*255}),
        ([None,"  ",None,None,None,None,"  "],{"proof_url":None,"display_name":None}),
        ([None,None,False,1,200,True,None],
         {"enabled":False,"scan_interval_minutes":1,"scan_limit":200,"auto_process":True}),
    ]:
        pair=[]
        for port in ports:
            i,external=seed(pg,active=True)
            pair.append(changed_exact(pg,port,prefix+"/youtube/sources/"+i,json_auth,
                         js(payload),i,external,changes,True))
        assert pair[0]==pair[1];cases+=1
    before=snapshot(pg)
    # Deserialization must win over later business range validation.
    for payload in ([None,None,None,None,None,None],
                    [None,None,1,None,None,None,None],
                    [None,None,None,0,None,None,False],
                    [None,None,None,2147483648,None,None,None]):
        answers=[request(port,"PATCH",target,json_auth,js(payload)) for port in ports]
        assert [x[:2] for x in answers]==[(422,PLAIN)]*2,answers
        assert snapshot(pg)==before;qualified_holds+=1
    for payload,detail in [
        (["bad",None,None,0,0,None,None],"scan_interval_minutes must be 1..1440"),
        (["bad",None,None,None,201,None,None],"scan_limit must be 1..200"),
        (["bad",None,None,None,None,None,None],"unsupported source license"),
    ]:
        expected=(400,JSON,{"detail":"invalid input: "+detail})
        assert [request(port,"PATCH",target,json_auth,js(payload)) for port in ports]==[expected]*2
        assert snapshot(pg)==before;cases+=1
    # A NUL inside SQL-bound text cannot be represented in PostgreSQL.
    # C fails closed earlier without expanding accepted request shapes.
    for field in ("proof_url","display_name"):
        data=js({field:"fixture"+chr(0)+"value"});before=snapshot(pg)
        a,b=[request(port,"PATCH",target,json_auth,data) for port in ports]
        assert a==(500,JSON,{"detail":"internal server error"}) and b[0]==400
        assert snapshot(pg)==before;qualified_holds+=1
    before=snapshot(pg)
    expected=(400,PLAIN,"Failed to parse the request body as JSON: EOF while parsing a value at line 1 column 0")
    for port in ports:
        reply=request(port,"PATCH",target,{**json_auth,"Content-Length":"0"},b'')
        assert reply==expected,reply
        assert snapshot(pg)==before
    cases+=1
    for mime in (None,"text/plain","application/x-www-form-urlencoded"):
        headers=auth if mime is None else {**auth,"Content-Type":mime}
        expected=(415,PLAIN,"Expected request with `Content-Type: application/json`")
        assert [request(p,"PATCH",target,headers,b'{}') for p in ports]==[expected]*2
        assert snapshot(pg)==before;cases+=1
    # Unknown canonical operations deny before any service write. No raw
    # encoded/dot/slash aliases or new UUID lexical acceptance are exercised.
    for sub in ("/youtube/sources","/youtube/unknown","/youtube/scan","/youtube/ingest",
                "/youtube/sources/"+t+"/scan","/youtube/sources/"+t+"/scan/start",
                "/youtube/sources/"+t+"/other"):
        for method in ("PATCH","DELETE"):
            expected=NOTFOUND if internal else DENIED
            assert [request(p,method,prefix+sub,json_auth,b'{}') for p in ports]==[expected]*2
            assert snapshot(pg)==before;cases+=1
    for method in ("PATCH","DELETE"):
        # Non-UUID plain segment; do not broaden current canonical UUID acceptance.
        invalid=prefix+"/youtube/sources/not-a-uuid"
        answers=[request(p,method,invalid,json_auth,b'{}') for p in ports]
        assert [x[:2] for x in answers]==[(400,PLAIN)]*2
        assert snapshot(pg)==before;qualified_holds+=1
        missing=prefix+"/youtube/sources/"+str(uuid4())
        assert [request(p,method,missing,json_auth,b'{}') for p in ports]==[SOURCE_MISSING]*2
        assert snapshot(pg)==before;cases+=1
        scenarios=[({},(401,JSON,{"detail":"internal service credentials required" if internal else "not authorized"})),
                   ({BROWSER:pg.token} if internal else {SERVICE:pg.hmac},
                    (401,JSON,{"detail":"internal service credentials required" if internal else "not authorized"})),
                   ({SERVICE:"wrong"} if internal else {BROWSER:"wrong"},
                    (403,JSON,{"detail":"invalid internal service credentials"}) if internal else (401,JSON,{"detail":"not authorized"}))]
        for headers,expected in scenarios:
            assert [request(p,method,target,{**headers,"Content-Type":"application/json"},b'{}') for p in ports]==[expected]*2
            assert snapshot(pg)==before;cases+=1
    # Rust registers get_one, but the standalone catalog guard excludes GET by ID.
    detail_before=snapshot(pg)
    if internal:
        details=[request(p,"GET",target,auth) for p in ports]
        assert details==[NOTFOUND]*2,details
        for p in ports:
            assert request(p,"GET",target,{})[0]==401
            assert request(p,"GET",prefix+"/youtube/sources/"+str(uuid4()),auth)==NOTFOUND
    else:
        assert [request(p,"GET",target,auth) for p in ports]==[DENIED]*2
    assert snapshot(pg)==detail_before
    cases+=1
    # Actual DELETE ignores body, retains every unrelated source and ingested
    # ledger row, returns exactly ok=true, then the original not-found replay.
    for port in ports:
        victim,_=seed(pg,active=True)
        path=prefix+"/youtube/sources/"+victim
        before=snapshot(pg)
        assert request(port,"DELETE",path+"?ignored=1",auth,b"non-json body")== (200,JSON,{"ok":True})
        after=snapshot(pg);only_target(before,after,victim,True)
        assert request(port,"DELETE",path,auth)==SOURCE_MISSING
        assert snapshot(pg)==after
    cases+=1
    # Path<Uuid> also accepts literal simple hex without dashes. Exercise
    # mutation through both spellings without any raw percent/dot alias.
    for port in ports:
        victim,external=seed(pg,active=True)
        path=prefix+"/youtube/sources/"+victim.replace("-", "").upper()
        changed_exact(pg,port,path,json_auth,b'{"enabled":false}',victim,external,{"enabled":False},True)
        before=snapshot(pg)
        assert request(port,"DELETE",path,auth)==(200,JSON,{"ok":True})
        after=snapshot(pg);only_target(before,after,victim,True)
        assert request(port,"DELETE",prefix+"/youtube/sources/"+victim,auth)==SOURCE_MISSING
        assert snapshot(pg)==after
    cases+=1
    # Transaction/statement failures produce stable 500 and unchanged rows.
    for verb in ("PATCH","DELETE"):
        pg.sql(f"CREATE FUNCTION b88_fail_source() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RAISE EXCEPTION 'fixture rollback'; END $$; CREATE TRIGGER b88_fail_source BEFORE {('UPDATE' if verb=='PATCH' else 'DELETE')} ON youtube_sources FOR EACH ROW EXECUTE FUNCTION b88_fail_source()")
        try:
            before=snapshot(pg)
            assert [request(p,verb,target,json_auth,b'{"enabled":false}') for p in ports]==[(500,JSON,{"detail":"internal server error"})]*2
            assert snapshot(pg)==before
        finally:pg.sql("DROP TRIGGER b88_fail_source ON youtube_sources; DROP FUNCTION b88_fail_source()")
        cases+=1
    print("PASS",("standalone" if internal else "browser"),cases,"exact canonical PATCH/DELETE/wildcard/auth/ledger families;",
          qualified_holds,"typed or UUID status/MIME/no-write diagnostic-text holds",flush=True)

def manual_ingest_lock(pg,ports,internal):
    """No downloader, metadata fetch or provider: ingest creates task ledger only.
    Check the actual lock held by the current task-insertion backend rather
    than inferring locking from successful unique-index dedupe.
    """
    prefix="" if internal else "/api/v1"
    auth={SERVICE:pg.hmac} if internal else {BROWSER:pg.token}
    headers={**auth,"Content-Type":"application/json"}
    path=prefix+"/youtube/ingest"
    pg.sql("""CREATE FUNCTION b88_assert_yt_intake_lock() RETURNS trigger LANGUAGE plpgsql AS $$
      DECLARE k bigint;
      BEGIN
        IF NEW.source_type::text <> 'youtube' THEN RETURN NEW; END IF;
        IF NEW.source_url !~ '^https://www.youtube.com/watch[?]v=[a-zA-Z0-9_-]{11}$' THEN
          RAISE EXCEPTION 'fixture requires canonical URL';
        END IF;
        k := hashtextextended('youtube:' || right(NEW.source_url,11),0);
        IF NOT EXISTS (
          SELECT 1 FROM pg_locks WHERE pid=pg_backend_pid()
            AND locktype='advisory' AND granted AND mode='ExclusiveLock'
            AND classid::bigint=((k >> 32) & 4294967295::bigint)
            AND objid::bigint=(k & 4294967295::bigint) AND objsubid=1
            AND database=(SELECT oid FROM pg_database WHERE datname=current_database())
        ) THEN RAISE EXCEPTION 'fixture expected namespaced YouTube advisory lock'; END IF;
        RETURN NEW;
      END $$;
      CREATE TRIGGER b88_assert_yt_intake_lock BEFORE INSERT ON tasks
        FOR EACH ROW EXECUTE FUNCTION b88_assert_yt_intake_lock()""")
    proof="https://example.invalid/fixture"
    def payload(video):
        return {"url":"https://youtu.be/"+video,"license":"cc","proof_url":proof,
                "auto_publish":True}
    def verify_new(before,video,receipt):
        task_id=receipt["task_id"]
        assert receipt=={"task_id":task_id,"deduped":False,"source_id":video}
        after=snapshot(pg)
        for key in before:
            if key not in ("tasks","ingested"):assert before[key]==after[key],key
        task=next(t for t in after["tasks"] if t["id"]==task_id)
        ingest=next(v for v in after["ingested"] if v["task_id"]==task_id)
        assert [t for t in after["tasks"] if t["id"]!=task_id]==before["tasks"]
        assert [v for v in after["ingested"] if v["id"]!=ingest["id"]]==before["ingested"]
        expected={"source_type":"youtube","source_url":"https://www.youtube.com/watch?v="+video,
                  "source_license":"cc","source_proof_url":proof,"runtime_owner":"rust",
                  "runtime_origin":"youtube_manual","status":"created","priority":0,
                  "origin_kind":"source_scan","created_by":"source_scan","retry_count":0,
                  "restart_generation":0}
        assert {k:task[k] for k in expected}==expected,task
        assert re.fullmatch(r"[a-f0-9]{32}",task["origin_run_id"])
        assert ingest["source_id"]==video and ingest["platform"]=="youtube"
        assert ingest["published_at"] is None
        assert pg.sql("SELECT count(*) FROM vr2_workflows WHERE task_id="+lit(task_id))=="0"
        return after
    try:
        for port in ports:
            video=uuid4().hex[:11];data=payload(video)
            before=snapshot(pg)
            status,mime,receipt=request(port,"POST",path,headers,js(data))
            assert (status,mime)==(201,JSON),(status,receipt)
            after=verify_new(before,video,receipt)
            replay={**receipt,"deduped":True}
            assert request(port,"POST",path,headers,js({**data,"proof_url":"https://example.invalid/other"}))==(200,JSON,replay)
            assert snapshot(pg)==after
            assert request(port,"POST",path,{},js(data))[0]==401
            assert snapshot(pg)==after
        # Both runtimes contend on the same source. The trigger separately
        # proves the correct lock at insertion, even if the unique index
        # alone would have made these receipts appear correct.
        video=uuid4().hex[:11];data=payload(video);before=snapshot(pg)
        with ThreadPoolExecutor(2) as pool:
            answers=list(pool.map(lambda port:request(port,"POST",path,headers,js(data)),ports))
        answers.sort(key=lambda x:x[0])
        assert [r[:2] for r in answers]==[(200,JSON),(201,JSON)],answers
        winner=answers[1][2]
        assert answers[0][2]=={**winner,"deduped":True}
        verify_new(before,video,winner)
    finally:
        pg.sql("DROP TRIGGER b88_assert_yt_intake_lock ON tasks; DROP FUNCTION b88_assert_yt_intake_lock()")
    print("PASS",("standalone" if internal else "browser"),
          "manual ingest namespaced intake lock, replay, cross-runtime dedupe and ledger",flush=True)

def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.add_argument("--parent-netns",required=True)
    for engine in ("rust","c"):
        parser.add_argument("--"+engine,type=Path,required=True);parser.add_argument("--"+engine+"-sha256",required=True)
    args=parser.parse_args();assert __debug__;owned.identity_vectors()
    bins=[args.rust.resolve(),args.c.resolve()]
    def hashes():
        for binary,expected in zip(bins,(args.rust_sha256,args.c_sha256)):
            assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",expected)
            with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==expected
    hashes();assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    root=Path(tempfile.mkdtemp(prefix="vr-b88-source-gateway-",dir="/tmp"))
    identity=owned.identity(root);assert identity[2:4]==(os.geteuid(),os.getegid())
    env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
    instances=[];uncertain=False;clean=False
    def stop_all(pg):
        nonlocal uncertain
        errors=[]
        for api in reversed(instances):
            if not api.attempted:
                try:api.stop()
                except BaseException as exc:errors.append(exc)
            if not api.absent:errors.append(RuntimeError("owned process group absence unproved"))
        for api in instances:
            try:api.trace(pg)
            except BaseException as exc:errors.append(exc)
            try:
                trace=api.instance[3]
                files=list(trace.parent.glob(trace.name+".*"));assert files
                for file in files:
                    assert file.is_file() and not file.is_symlink()
                    tid=file.name[len(trace.name)+1:]
                    assert re.fullmatch(r"[1-9][0-9]*",tid)
                    assert not Path("/proc",tid).exists(),"owned trace PID/TID absence unproved"
            except BaseException as exc:errors.append(exc)
        instances.clear()
        if errors:uncertain=True;raise errors[0]
    try:
        namespace_check(env,args.parent_netns)
        pg=StartupOwnedPG(root,env)
        try:
            pg.init()
            # Real unrelated physical task+ingest rows prove neither route
            # touches scheduling or existing dedupe history.
            task=str(uuid4())
            pg.sql(f"INSERT INTO tasks(id,source_type,source_license,runtime_owner,status) VALUES('{task}','local','authorized','rust','downloaded'); INSERT INTO ingested_videos(id,platform,source_id,task_id) VALUES(gen_random_uuid(),'youtube','synthetic01','{task}')")
            for internal in (False,True):
                for engine,binary in zip(("rust","c"),bins):
                    path=root/(engine+("-service" if internal else "-api"));path.mkdir()
                    uncertain=True
                    api=RoleApi(binary,path,pg,internal,env);instances.append(api)
                    uncertain=False;api.wait_ready()
                ports=[api.instance[2] for api in instances]
                run_pair(pg,ports,internal)
                manual_ingest_lock(pg,ports,internal)
                stop_all(pg)
            assert pg.sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
        finally:
            errors=[]
            try:stop_all(pg)
            except BaseException as exc:errors.append(exc)
            try:
                pg.close();assert pg.inspect() is None
            except BaseException as exc:errors.append(exc)
            try:hashes()
            except BaseException as exc:errors.append(exc)
            if errors:raise errors[0]
            assert not uncertain;clean=True
    finally:
        if clean and owned.identity(root)==identity:
            shutil.rmtree(root);assert not root.exists()
            print("B88_PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
        else:print("HOLD owned fixture root retained",root,flush=True)

if __name__=="__main__":main()
