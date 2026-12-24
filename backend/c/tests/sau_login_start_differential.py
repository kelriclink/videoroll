#!/usr/bin/env python3
"""Typed standalone login admission; no browser, checker or real credentials."""
import argparse,json,os,pathlib,subprocess,tempfile,time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4,UUID
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from http.client import RemoteDisconnected
import sau_direct_intake_fixture as d
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,js
URL="/social-login/vnc.html?autoconnect=1&resize=scale&path=/social-login/websockify"
FAIL=(500,{"detail":"internal server error"})
DISABLED=(409,{"detail":"conflict: native SAU browser login not explicitly enabled"})
GLOBAL=(409,{"detail":"conflict: another browser login session is already active"})
BUSY=(409,{"detail":"conflict: account is busy; wait for the current check or publish job"})
QUEUED=(409,{"detail":"conflict: account has a queued check"})
PLATFORM=(400,{"detail":"invalid input: unsupported social platform"})
NAME=(400,{"detail":"invalid input: invalid account name"})
def request(port,p,n,auth=d.TOKEN):
    from urllib.parse import quote
    headers={"Content-Type":"application/json"}
    if auth:headers["x-videoroll-internal-token"]=auth
    try:r=urlopen(Request(f"http://127.0.0.1:{port}/login-sessions/{quote(p,safe='')}",method="POST",headers=headers,data=json.dumps({"account_name":n}).encode()),timeout=12)
    except HTTPError as e:r=e
    with r:return r.status,json.load(r)
def driver(root,db,marker,p,n,enabled=True,url=None,override=None):
    env={"PATH":os.environ["PATH"],"VR_SAU_INTAKE_FIXTURE_ROOT":str(root),
         "VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db,"VR_SAU_INTAKE_FIXTURE_MARKER":marker}
    env.update(override or {})
    trace=root/("driver-"+uuid4().hex+".trace")
    proc=subprocess.run(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(trace),str(d.DRIVER),str(enabled).lower(),p,n,url if url is not None else "-"],env=env,capture_output=True,text=True,timeout=15)
    if override:
        # Rejection may happen before any PG connection; if there was one,
        # verify it was exclusively to this fixture socket.
        if "connect(" in trace.read_text():d.trace(trace,root,d.DRIVER)
        else:
            execs=[line for line in trace.read_text().splitlines() if "execve(" in line or "execveat(" in line]
            assert len(execs)==1 and str(d.DRIVER) in execs[0]
        return proc.returncode
    d.trace(trace,root,d.DRIVER)
    assert proc.returncode==0,(proc.returncode,proc.stderr)
    x=json.loads(proc.stdout);return x["status"],x["body"]
def account(p,n,check="valid",active=True,rotated="2026-01-01 03:04:05.123456+00"):
    id=str(uuid4());ts="NULL" if rotated is None else f.literal(rotated)
    f.sql(f"INSERT INTO accounts(id,platform,name,is_active,check_state,rotated_at,secrets_encrypted,last_check_message) VALUES('{id}','{p}',{f.literal(n)},{str(active).lower()},'{check}',{ts},'FAKE-SYNTHETIC-PRIVATE','fixture')")
    return id
def publish(id,p,state):
    t,j=str(uuid4()),str(uuid4())
    f.sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status) VALUES('{t}','youtube','https://example.invalid/{t}','authorized','created'); INSERT INTO publish_jobs(id,task_id,account_id,platform,state) VALUES('{j}','{t}','{id}','{p}','{state}')")
def snapshot():
    return json.loads(f.sql("""SELECT jsonb_build_object('accounts',(SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]') FROM accounts a),
      'ops',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY id),'[]') FROM operation_inbox o),
      'jobs',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY id),'[]') FROM publish_jobs j),
      'tasks',(SELECT COALESCE(jsonb_agg(to_jsonb(t) ORDER BY id),'[]') FROM tasks t))::text"""))
def check_success(before,after,out,p,n,snap,url=URL):
    status,body=out;assert status==200,out
    assert set(body)=={"id","platform","account_name","state","message","browser_url","created_at","finished_at"}
    id=body["id"];assert UUID(id).version==4
    assert body=={"id":id,"platform":p,"account_name":n,"state":"starting","message":None,"browser_url":url,"created_at":body["created_at"],"finished_at":None}
    inserted=[x for x in after["ops"] if x["id"]==id];assert len(inserted)==1
    row=inserted[0]
    assert row["operation_key"]=="sau-login:"+id and row["runtime_engine"]=="rust-sau-login" and row["status"]=="pending"
    assert row["request_json"]=={"platform":p,"account_name":n,"browser_url":url,"snapshot":snap}
    assert row["result_json"]=={"state":"starting","message":None}
    from datetime import datetime,timedelta
    assert datetime.fromisoformat(row["created_at"])==datetime.fromisoformat(body["created_at"])
    assert "FAKE-SYNTHETIC-PRIVATE" not in str(body)
    after=dict(after);after["ops"]=[x for x in after["ops"] if x["id"]!=id];assert after==before
    # Compare full durable row, allowing actual generated UUID and DB defaults tied to now.
    row=dict(row);row["id"]="ID";row["operation_key"]="KEY"
    for k in ("updated_at","available_at","bili_sync_next_attempt_at"):
        assert datetime.fromisoformat(row[k])==datetime.fromisoformat(row["created_at"])
    assert datetime.fromisoformat(row["bili_sync_reference_deadline"])-datetime.fromisoformat(row["created_at"])==timedelta(days=7)
    for k in ("created_at","updated_at","available_at","bili_sync_next_attempt_at","bili_sync_reference_deadline"):row[k]="NOW"
    f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
    assert snapshot()==before
    return row
def busy_timestamp(calls):
    for i,(check,state,out) in enumerate((("queued",None,QUEUED),("checking",None,BUSY),("valid","submitting",BUSY))):
        n=f"badstampbusy{i}";aid=account("douyin",n,check,rotated="infinity")
        if state:publish(aid,"douyin",state)
        before=snapshot()
        for call in calls:assert call("douyin",n)==out and snapshot()==before
    print("PASS busy refusal precedes invalid rotated_at decoding",flush=True)
def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",required=True,action="store_true");parser.add_argument("--busy-timestamp-only",action="store_true");args=parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    d.RUST=pathlib.Path(os.environ["VIDEOROLL_RUST_TEST_BINARY"]).resolve()
    d.DRIVER=pathlib.Path(os.environ["VIDEOROLL_SAU_LOGIN_START_FIXTURE"]).resolve()
    rust=None
    with tempfile.TemporaryDirectory(prefix="vr-sau-intake-") as tmp:
        root=pathlib.Path(tmp)
        def stop():
            nonlocal rust
            if rust:d.stop(rust);d.trace(rust[3],root,d.RUST);rust=None
        try:
            db=init(root);marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            def call_c(p,n,enabled=True,url=None):return driver(root,db,marker,p,n,enabled,url)
            if args.busy_timestamp_only:
                rust=d.launch(root,db,marker,login_start=True);port=rust[2]
                busy_timestamp((lambda p,n:request(port,p,n),call_c));return
            rust=d.launch(root,db,marker);port=rust[2]
            before=snapshot()
            assert request(port,"bilibili","../") == call_c("bilibili","../",False)==DISABLED
            assert snapshot()==before
            stop()
            rust=d.launch(root,db,marker,login_start=True);port=rust[2]
            def call_r(p,n):return request(port,p,n)
            calls=(call_r,call_c)
            assert request(port,"douyin","x",None)[0]==401 and request(port,"douyin","x","wrong")[0]==403
            for p,n,out in (("bilibili","bad",PLATFORM),("douyin","../",NAME),("douyin","",NAME),("douyin","é",NAME),("douyin","a"*65,NAME),("douyin","-name",NAME)):
                before=snapshot();assert call_r(p,n)==call_c(p,n)==out and snapshot()==before
            for raw,p,raw_n,n in ((" DOUYIN ","douyin","\u3000Alpha_1.2-3\u00a0","Alpha_1.2-3"),("xiaohongshu","xiaohongshu","a"*64,"a"*64),("kuaishou","kuaishou","x","x")):
                before=snapshot();result=[]
                for call in calls:
                    response=call(raw,raw_n);result.append(check_success(before,snapshot(),response,p,n,None))
                assert result[0]==result[1]
            for i,(check,active,rotated,state,out) in enumerate((
                ("valid",True,"2026-01-01 03:04:05.123456+00","queued",None),
                ("unchecked",False,None,"unknown",None),
                ("queued",True,None,None,QUEUED),
                ("checking",True,None,None,BUSY),
                ("valid",True,None,"submitting",BUSY),
                ("valid",True,"0001-01-01 00:00:00+00",None,None),
                ("valid",True,"9999-12-31 23:59:59.123+00",None,None))):
                p,n="douyin",f"existing{i}";aid=account(p,n,check,active,rotated)
                if state:publish(aid,p,state)
                before=snapshot();result=[]
                from datetime import datetime,timezone
                stamp=None
                if rotated is not None:stamp=datetime.fromisoformat(rotated).astimezone(timezone.utc).isoformat(timespec="microseconds" if ".123456" in rotated else "milliseconds" if ".123" in rotated else "seconds").replace("+00:00","Z")
                for call in calls:
                    response=call(p,n)
                    if out:assert response==out and snapshot()==before
                    else:result.append(check_success(before,snapshot(),response,p,n,{"id":aid,"rotated_at":stamp,"is_active":active,"check_state":check}))
                if result:assert result[0]==result[1]
            # Global active reservation is independent of request JSON contents.
            for status in ("pending","processing"):
                op=str(uuid4())
                f.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) VALUES('{op}','fixture:{op}','rust-sau-login','{status}','{{\"ignored\":1e309}}'::jsonb)")
                before=snapshot();assert call_r("kuaishou","unrelated")==call_c("kuaishou","unrelated")==GLOBAL and snapshot()==before
                f.sql(f"DELETE FROM operation_inbox WHERE id='{op}'")
            busy_timestamp(calls)
            print("PASS admission gate/validation/auth, no/existing snapshots, all-busy priority, UUID and full rows",flush=True)
            before=snapshot()
            with ThreadPoolExecutor(max_workers=6) as pool:
                outs=list(pool.map(lambda i:calls[i%2]("douyin",f"concurrent{i}"),range(6)))
            assert sum(x[0]==200 for x in outs)==1 and sum(x==GLOBAL for x in outs)==5,outs
            i=next(i for i,x in enumerate(outs) if x[0]==200)
            check_success(before,snapshot(),outs[i],"douyin",f"concurrent{i}",None)
            # name advisory lock + account row lock protects concurrent check
            # state change before snapshot and admission.
            for i,call in enumerate(calls):
                p,n="douyin",f"race{i}";aid=account(p,n);before=snapshot()
                proc=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
                try:
                    proc.stdin.write(f"BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('videoroll:sau-account:{p}:{n}',0)); UPDATE accounts SET check_state='queued' WHERE id='{aid}'; SELECT 'LOCKED';\n");proc.stdin.flush()
                    assert proc.stdout.readline().strip()=="" and proc.stdout.readline().strip()=="LOCKED"
                    with ThreadPoolExecutor(max_workers=1) as pool:
                        fut=pool.submit(call,p,n);time.sleep(.3);assert not fut.done()
                        proc.stdin.write("COMMIT;\n\\q\n");proc.stdin.flush();assert proc.wait(timeout=3)==0
                        assert fut.result(timeout=8)==QUEUED
                finally:
                    if proc.poll() is None:proc.kill();proc.wait()
                for row in before["accounts"]:
                    if row["id"]==aid:row["check_state"]="queued"
                assert snapshot()==before
            print("PASS six-way global admission and named-account race",flush=True)
            for i,value in enumerate(("infinity","-infinity","294000-01-01 00:00:00+00","10000-01-01 00:00:00+00")):
                n=f"invalidstamp{i}";account("douyin",n,rotated=value);before=snapshot()
                cres=call_c("douyin",n)
                assert cres[0]==(503 if i==3 else 500) and snapshot()==before
                if i<3:
                    try:res=call_r("douyin",n)
                    except RemoteDisconnected:
                        res=None;assert "panicked" in (root/"rust.log").read_text(errors="replace")
                    assert res in (FAIL,None) and snapshot()==before
                    with urlopen(f"http://127.0.0.1:{port}/health",timeout=3) as health:assert health.status==200
            # Final persisted receipt must decode before commit, including
            # unknown full JSONB fields written by synthetic triggers.
            for mode,statement in (("immediate","RAISE EXCEPTION 'fixture';"),("deferred","RAISE EXCEPTION 'fixture';"),
                                   ("numeric","NEW.result_json=jsonb_build_object('ignored','1e309'::jsonb); RETURN NEW;"),
                                   ("deep","NEW.request_json=jsonb_build_object('ignored',(repeat('[',128)||'0'||repeat(']',128))::jsonb); RETURN NEW;")):
                f.sql(f"CREATE FUNCTION fixture_start_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN {statement} END;$$")
                timing="CONSTRAINT TRIGGER fixture_start_fail AFTER INSERT" if mode=="deferred" else "TRIGGER fixture_start_fail BEFORE INSERT"
                clause=" DEFERRABLE INITIALLY DEFERRED" if mode=="deferred" else ""
                f.sql(f"CREATE {timing} ON operation_inbox{clause} FOR EACH ROW EXECUTE FUNCTION fixture_start_fail()")
                try:
                    before=snapshot()
                    for call in calls:assert call("kuaishou","fault")==FAIL and snapshot()==before,mode
                finally:f.sql("DROP TRIGGER fixture_start_fail ON operation_inbox; DROP FUNCTION fixture_start_fail()")
            for override in ({"PGHOSTADDR":"127.0.0.1"},{"VR_SAU_INTAKE_FIXTURE_MARKER":"0"*32},{"VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db+"&port=5432"}):
                assert driver(root,db,marker,"douyin","guard",override=override)==2
            print("PASS invalid snapshot timestamp rollback/hold, full post-insert decode, immediate/deferred rollback, private guards",flush=True)
            stop()
            url="/social-login/custom?fixture=中文";rust=d.launch(root,db,marker,login_start=True,browser_url=url);port=rust[2]
            before=snapshot()
            res=request(port,"douyin","custom");rr=check_success(before,snapshot(),res,"douyin","custom",None,url)
            res=call_c("douyin","custom",url=url);cr=check_success(before,snapshot(),res,"douyin","custom",None,url)
            assert rr==cr
            assert call_c("douyin","custom",url="https://example.invalid")[0]==503 and snapshot()==before
            print("PASS explicit safe custom URL and fail-closed invalid config",flush=True)
        finally:
            stop()
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
