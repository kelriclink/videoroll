#!/usr/bin/env python3
"""Run only in a private loopback-only network namespace.
Actual Rust API vs test-only C synthetic P1 admission, no worker/model/platform."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import pathlib
import re
import secrets
import signal
import socket
import subprocess
import tempfile
import time
from urllib.parse import quote
from uuid import uuid4
import source_recovery_differential as f
from manual_publish_guard_differential import call

ACCOUNT="11111111-1111-4111-8111-000000000099"
COOKIE="SESSDATA=fixture-only; bili_jct=1234567890123456"
ENCODED="dbplain:v1:"+COOKIE
ROTATED="1970-01-01T00:00:00.000001Z"
META={"copyright":1,"cover":"","desc":"Synthetic metadata","desc_format_id":9999,"dynamic":"","mission_id":None,"no_reprint":1,"source":"","subtitle":{"lan":"","open":0},"tags":["fixture"],"title":"Fixture licensed video","topic_id":None,"typeid":171,"web_os":3}
RULES={"ai_rules":"fixture rule","blocked_words":[],"enabled":True}
REVIEW={"enabled":True,"ok":True,"review_mode":"ai","reviewed":True}
SRT=b"1\n00:00:00,000 --> 00:00:01,000\nFixture subtitle\n"
VIDEO=b"synthetic-p1-content"
def compact(value):return json.dumps(value,sort_keys=True,separators=(",",":"),ensure_ascii=False)
def sha(raw):return hashlib.sha256(raw).hexdigest()
FP=sha(compact({"meta":META,"revision":3,"rules":RULES,"subtitle":"Fixture subtitle"}).encode())
COOKIE_FP=sha(COOKIE.encode()+b"\0"+(1).to_bytes(8,"big"))
DRIVER=f.ROOT/"backend/c/.deps/cmake-debug/vr_manual_publish_admission_driver"
def sqljson(value):return f.literal(compact(value))+"::jsonb"
def init(root):
    # No TCP port mapping; PG container cannot reach external network either.
    sock=root/"pg";sock.mkdir(mode=0o777);os.chmod(sock,0o777)
    f.sh("docker","run","-d","--pull=never","--network","none","--name",f.CONTAINER,
        "-v",str(sock)+":/var/run/postgresql","-e","POSTGRES_PASSWORD="+f.PASSWORD,"pgvector/pgvector:pg18")
    f.created=True
    for _ in range(120):
        if subprocess.run(["docker","exec",f.CONTAINER,"pg_isready","-h","127.0.0.1","-U","postgres"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode==0 and (sock/".s.PGSQL.5432").exists():break
        time.sleep(.25)
    else:raise RuntimeError("private PG socket unavailable")
    for file in [f.ROOT/"backend/c/tests/bootstrap_legacy_for_integration.sql",*sorted((f.ROOT/"migrations/sql").glob("*.sql"))]:
        with file.open("rb") as src:
            res=subprocess.run(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-q","-v","ON_ERROR_STOP=1"],stdin=src,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
            if res.returncode:raise RuntimeError(("fixture migration",file.name))
    mark=secrets.token_hex(16)
    f.sql("CREATE TABLE manual_publish_admission_fixture(marker text PRIMARY KEY); INSERT INTO manual_publish_admission_fixture VALUES("+f.literal(mark)+");"
        "INSERT INTO app_settings(key,value_json,version) VALUES('publish.review.settings',"+sqljson(RULES)+",1),('publish.platforms','{\"bilibili\":true}',1);"
        f"INSERT INTO accounts(id,platform,name,is_active,secrets_encrypted,rotated_at) VALUES('{ACCOUNT}','bilibili','fixture-only',true,"+f.literal(ENCODED)+","+f.literal(ROTATED)+")")
    return f"postgresql://postgres:{f.PASSWORD}@localhost/postgres?host="+quote(str(sock),safe=""),mark
def seed(root,status="rendered",license="authorized",asset=True):
    task=str(uuid4());video=f"v2/render/{task}/fixture.mp4";subtitle=f"v2/sub/{task}/fixture.srt"
    for key,data in ((video,VIDEO),(subtitle,SRT)):
        p=root/key;p.parent.mkdir(parents=True,exist_ok=True);p.write_bytes(data)
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,publish_meta_json,publish_review_fingerprint,publish_review_approved,publish_review_result,publish_review_checked_at,error_code,error_message)"
        f"VALUES('{task}','local','{license}','{status}','rust',{sqljson(META)},{f.literal(FP)},true,{sqljson(REVIEW)},now(),'old','old failure');"
        f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{task}','subtitle_srt',{f.literal(subtitle)})")
    if asset:f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{task}','video_final',{f.literal(video)})")
    return task
def state(task):
    t=f.literal(task)
    return json.loads(f.sql(f"""SELECT jsonb_build_object(
    'task',(SELECT to_jsonb(t) FROM tasks t WHERE id={t}),
    'batches',(SELECT COALESCE(jsonb_agg(to_jsonb(b) ORDER BY id),'[]') FROM publish_batches b WHERE task_id={t}),
    'flows',(SELECT COALESCE(jsonb_agg(to_jsonb(w) ORDER BY id),'[]') FROM vr2_workflows w WHERE task_id={t}),
    'jobs',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY id),'[]') FROM vr2_jobs j WHERE task_id={t}),
    'inbox',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY runtime_engine,id),'[]') FROM operation_inbox o WHERE task_id={t} OR operation_key IN (SELECT operation_key FROM publish_jobs WHERE task_id={t})),
    'publish',(SELECT COALESCE(jsonb_agg(to_jsonb(p) ORDER BY id),'[]') FROM publish_jobs p WHERE task_id={t}),
    'assets',(SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY kind,id),'[]') FROM assets a WHERE task_id={t}),
    'events',(SELECT count(*) FROM workflow_events e JOIN vr2_workflows w ON w.id=e.workflow_id WHERE w.task_id={t}))"""))
def normalize(s):
    names={s["task"]["id"]:"TASK"}
    for key in ("batches","flows","jobs","publish","assets"):
        for i,row in enumerate(s[key]):names[row["id"]]=key+str(i)
    for i,row in enumerate(s["inbox"]):
        if row["id"] not in names:names[row["id"]]="fence"+str(i)
    def norm(v):
        if isinstance(v,dict):
            return {k:norm(x) for k,x in v.items() if not k.endswith("_at") and not k.endswith("_until") and k!="bili_sync_reference_deadline"}
        if isinstance(v,list):return [norm(x) for x in v]
        if isinstance(v,str):
            for a,b in names.items():v=v.replace(a,b)
        return v
    return norm(s)
def validate(s):
    assert len(s["batches"])==len(s["flows"])==len(s["jobs"])==len(s["publish"])==1
    assert len(s["inbox"])==2 and s["events"]==0
    t,b,w,j,p=s["task"],s["batches"][0],s["flows"][0],s["jobs"][0],s["publish"][0]
    assert t["status"]=="publishing" and t["active_publish_batch_id"]==b["id"] and t["error_code"] is None and t["error_message"] is None
    assert t["publish_review_fingerprint"]==FP and t["publish_review_result"]==REVIEW
    assert p["state"]=="submitting" and p["account_id"]==p["bili_account_id"]==ACCOUNT and p["batch_id"]==b["id"]
    assert w["configuration"]["bilibili_direct_v1"]["cookie_fingerprint"]==COOKIE_FP
    assert w["configuration"]["bilibili_direct_v1"]["parts"]==[{"key":f'v2/render/{t["id"]}/fixture.mp4',"kind":"video_final","title":""}]
    assert j["state"]=="pending" and j["stage"]=="publish" and j["max_attempts"]==1 and j["workflow_id"]==w["id"]
    fence=next(o for o in s["inbox"] if o["runtime_engine"]=="python")
    assert fence["status"]=="processing" and fence["lease_owner"]=="rust-v2" and fence["operation_key"]==p["operation_key"]
    from datetime import datetime
    for row in (p,fence):
        assert abs((datetime.fromisoformat(row["lease_until"])-datetime.fromisoformat(row["created_at"])).total_seconds()-172800)<1
    for row in s["inbox"]:
        assert abs((datetime.fromisoformat(row["bili_sync_reference_deadline"])-datetime.fromisoformat(row["created_at"])).total_seconds()-604800)<1
def start_trace(root,db):
    with socket.socket() as s:s.bind(("127.0.0.1",0));port=s.getsockname()[1]
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="true")
    trace=root/"rust.trace";log=(root/"rust.log").open("wb")
    p=subprocess.Popen(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(trace),str(f.RUST),"api"],env=env,stdout=log,stderr=log,start_new_session=True)
    for _ in range(120):
        if p.poll() is not None:break
        try:
            if f.request(port,"/health")[0]==200:return p,log,port,trace
        except OSError:pass
        time.sleep(.1)
    stop_trace((p,log,port,trace));raise RuntimeError("traced Rust startup unavailable")
def stop_trace(instance):
    p,log,_,_=instance
    try:os.killpg(p.pid,signal.SIGTERM)
    except ProcessLookupError:pass
    try:p.wait(timeout=8)
    except subprocess.TimeoutExpired:os.killpg(p.pid,signal.SIGKILL);p.wait()
    log.close()
def assert_trace(path):
    lines=path.read_text(errors="replace").splitlines()
    execs=[line for line in lines if "execve(" in line or "execveat(" in line]
    assert len(execs)==1,"unexpected process execution"
    conns=[line for line in lines if "connect(" in line]
    # libc NSS may attempt this absent pathname during startup. It is
    # allowed only when the syscall demonstrably failed with ENOENT.
    unexpected=[line for line in conns if not ("AF_UNIX" in line and ".s.PGSQL.5432" in line)
                and not ("AF_UNIX" in line and 'sun_path="/var/run/nscd/socket"' in line and "= -1 ENOENT" in line)]
    if unexpected:print("TRACE NON-PG",*unexpected,sep="\n",flush=True)
    assert conns and not unexpected,"unexpected non-database connection"
def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.parse_args()
    # Caller must enter private netns; verify it has no interface but lo and
    # no route. Never run this positive admission against host networking.
    assert pathlib.Path("/sys/class/net/lo").exists()
    lines=f.sh("ip","-o","link","show").splitlines()
    assert len(lines)==1 and " lo:" in lines[0] and not f.sh("ip","route","show")
    instance=None
    with tempfile.TemporaryDirectory(prefix="vr-pub-admit-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db,marker=init(root);instance=start_trace(root,db)
            def rust(task):return call(instance[2],task,{"meta":META,"account_id":ACCOUNT,"video_key":f"v2/render/{task}/fixture.mp4"})[:2]
            def c(task,trace=False):
                argv=[str(DRIVER),task]
                if trace:argv=["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(root/"c.trace"),*argv]
                p=subprocess.run(argv,env={"VR_PUBLISH_FIXTURE_ROOT":str(root),"VR_PUBLISH_FIXTURE_DATABASE_URL":db,"VR_PUBLISH_FIXTURE_MARKER":marker},capture_output=True,text=True,timeout=15)
                assert p.returncode==0,("fixture driver exit",p.returncode)
                out=json.loads(p.stdout);return out["status"],out["body"]
            t_r,t_c=seed(root),seed(root)
            a,b=rust(t_r),c(t_c,True)
            assert a[0]==b[0]==200,(a,b)
            sr,sc=state(t_r),state(t_c);validate(sr);validate(sc)
            if normalize(sr)!=normalize(sc):
                import difflib
                print("SYNTHETIC ROW DIFF",*difflib.unified_diff(json.dumps(normalize(sr),sort_keys=True,indent=2).splitlines(),json.dumps(normalize(sc),sort_keys=True,indent=2).splitlines()),sep="\n",flush=True)
                raise AssertionError("positive row parity")
            assert_trace(root/"c.trace")
            print("PASS positive exact single native P1 durable row/receipt/fence parity",flush=True)
            # Same original receipt via either language, including a synthetic
            # historical terminal state. No platform is notified.
            for t in (t_r,t_c):
                prev=state(t);assert rust(t)==c(t) and state(t)==prev
                f.sql(f"UPDATE publish_jobs SET state='published',aid='123',bvid='BVfixture',response_json='{{\"synthetic\":true}}' WHERE task_id='{t}'; UPDATE tasks SET status='published' WHERE id='{t}'")
                prev=state(t);a,b=rust(t),c(t)
                assert a==b and a[1]["state"]=="published" and a[1]["response"]=={"synthetic":True} and state(t)==prev
            task=seed(root)
            with ThreadPoolExecutor(16) as pool:results=list(pool.map(lambda i:(rust if i%2 else c)(task),range(16)))
            assert all(a==results[0] and a[0]==200 for a in results);validate(state(task))
            print("PASS mixed 16-way single receipt/ownership fence",flush=True)
            for case,status,license,owned in (("license","rendered","unknown",True),("terminal","canceled","own",True),("asset","rendered","own",False)):
                t=seed(root,status,license,owned);before=state(t)
                a,b=rust(t),c(t);assert a==b and a[0]==409,(case,a,b)
                assert state(t)==before
            for kind in ("busy","unsafe","mixed","prior-batch","unbatched","prior-receipt"):
                t=seed(root)
                if kind in ("busy","unsafe"):
                    w=str(uuid4());f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',1,'running','render')")
                    if kind=="unsafe":f.sql(f"INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,available_at) VALUES('{uuid4()}','{w}','{t}','publish',1,'fixture:{uuid4()}','pending',now())")
                elif kind in ("mixed","prior-batch","prior-receipt"):
                    batch=str(uuid4())
                    expected=[{"key":"bilibili:"+ACCOUNT,"platform":"bilibili","account_id":ACCOUNT}]
                    req={"runtime":"rust-mixed-v1"} if kind=="mixed" else {}
                    f.sql(f"INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,outcomes_json) VALUES('{batch}','{t}','active',{sqljson(expected)},{sqljson(req)},'{{}}')")
                    if kind=="prior-receipt":
                        f.sql(f"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,bili_account_id,state,meta_json) VALUES('{uuid4()}','{t}','{batch}','bilibili','{ACCOUNT}','{ACCOUNT}','failed','{{}}')")
                else:
                    f.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,meta_json) VALUES('{uuid4()}','{t}','bilibili','failed','{{}}')")
                before=state(t);a,b=rust(t),c(t)
                assert a==b and a[0]==409,(kind,a,b)
                assert state(t)==before
            print("PASS original license/terminal/asset/history/busy/batch refusals",flush=True)
            for kind in ("immediate","deferred"):
                f.sql("CREATE FUNCTION fixture_publish_failure() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'fixture failure'; END $$")
                trigger="CREATE TRIGGER fixture_publish_failure BEFORE INSERT ON publish_jobs" if kind=="immediate" else "CREATE CONSTRAINT TRIGGER fixture_publish_failure AFTER INSERT ON publish_jobs DEFERRABLE INITIALLY DEFERRED"
                f.sql(trigger+" FOR EACH ROW EXECUTE FUNCTION fixture_publish_failure()")
                try:
                    for invoke in (rust,c):
                        t=seed(root);before=state(t);a=invoke(t)
                        assert a==(500,{"detail":"internal server error"}),(kind,a)
                        assert state(t)==before
                finally:f.sql("DROP TRIGGER fixture_publish_failure ON publish_jobs; DROP FUNCTION fixture_publish_failure()")
            # Tampered review/credential never enters C transaction. Never
            # call original Rust on invalid proof: it may try a model/decode.
            t=seed(root);f.sql(f"UPDATE tasks SET publish_review_fingerprint='{'f'*64}' WHERE id='{t}'")
            before=state(t);assert c(t)[0]==501 and state(t)==before
            t=seed(root);f.sql(f"UPDATE accounts SET secrets_encrypted='different-fixture' WHERE id='{ACCOUNT}'")
            before=state(t);assert c(t)[0]==501 and state(t)==before
            f.sql(f"UPDATE accounts SET secrets_encrypted={f.literal(ENCODED)} WHERE id='{ACCOUNT}'")
            t=seed(root);f.sql(f"UPDATE accounts SET rotated_at=rotated_at+interval '1 microsecond' WHERE id='{ACCOUNT}'")
            before=state(t);assert c(t)[0]==501 and state(t)==before
            f.sql(f"UPDATE accounts SET rotated_at={f.literal(ROTATED)} WHERE id='{ACCOUNT}'")
            t=seed(root);f.sql("UPDATE tasks SET publish_meta_json=publish_meta_json||"+sqljson({"title":"tampered"})+" WHERE id="+f.literal(t))
            before=state(t);assert c(t)[0]==501 and state(t)==before
            t=seed(root);(root/f"v2/sub/{t}/fixture.srt").write_bytes(SRT+b"changed")
            before=state(t);assert c(t)[0]==501 and state(t)==before
            t=seed(root);f.sql("UPDATE app_settings SET value_json="+sqljson({**RULES,"ai_rules":"changed"})+" WHERE key='publish.review.settings'")
            before=state(t);assert c(t)[0]==501 and state(t)==before
            f.sql("UPDATE app_settings SET value_json="+sqljson(RULES)+" WHERE key='publish.review.settings'")
            t=seed(root);(root/f"v2/render/{t}/fixture.mp4").write_bytes(VIDEO+b"changed")
            before=state(t);assert c(t)[0]==501 and state(t)==before
            t=seed(root);f.sql("UPDATE tasks SET publish_review_result=publish_review_result||"+sqljson({"review_mode":"config_missing"})+" WHERE id="+f.literal(t))
            before=state(t);assert c(t)[0]==501 and state(t)==before
            t=seed(root);assert c(t)[0]==200;validate(state(t))
            print("PASS immediate/deferred rollback, exact proof tampering refused, recovery",flush=True)
            stop_trace(instance);trace=instance[3];instance=None;assert_trace(trace)
            print("PASS private loopback-only netns, no child process or successful non-PG connection (only absent NSS socket) in actual Rust/C traces",flush=True)
        finally:
            if instance:stop_trace(instance)
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
