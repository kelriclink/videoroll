#!/usr/bin/env python3
"""Test-only two SAU targets inside original native mixed admission."""
import argparse,json,hashlib,pathlib,os,subprocess,tempfile,time,shutil
from urllib.parse import quote
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
from datetime import datetime,timedelta
from urllib.request import Request,urlopen
from urllib.error import HTTPError
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,js
from manual_publish_admission_differential import start_trace,stop_trace
from publish_all_guard_differential import req,fp

A="11111111-1111-4111-8111-000000000071"
B="11111111-1111-4111-8111-000000000072"
META={"title":"Fixture licensed video","desc":"Fixture description","tags":["fixture"]}
RULES={"ai_rules":"fixed synthetic rule","blocked_words":[],"enabled":True}
REVIEW={"enabled":True,"ok":True,"review_mode":"ai","reviewed":True}
FP=hashlib.sha256(json.dumps({"meta":META,"revision":3,"rules":RULES,"subtitle":""},ensure_ascii=False,sort_keys=True,separators=(",",":")).encode()).hexdigest()
VIDEO=b"synthetic-sau-mixed-p1\n"
SHA=hashlib.sha256(VIDEO).hexdigest()
DRIVER=f.C.parent/"vr_sau_mixed_admission_driver"
PROBE=f.C.parent/"vr_sau_mixed_fixture_probe"

def body(task):
    return {"platforms":["xiaohongshu","kuaishou"],"account_ids":{"xiaohongshu":A,"kuaishou":B},"video_key":f"v2/render/{task}/fixture.mp4","meta":META}

def seed(root,status="rendered",license="own",owner="rust",video=True,live=True,review=True):
    t=str(uuid4());key=f"v2/render/{t}/fixture.mp4";p=root/key
    p.parent.mkdir(parents=True,exist_ok=True)
    if video:p.write_bytes(VIDEO)
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,publish_review_fingerprint,publish_review_approved,publish_review_result,publish_review_checked_at)
       VALUES('{t}','local','{license}','{status}','{owner}','{FP if review else "f"*64}',true,{js(REVIEW)},now());
       INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES('{uuid4()}','{t}','video_final','{key}','{SHA}',{len(VIDEO)});
       INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{SHA}',{len(VIDEO)},'{ "live" if live else "deleting"}',now()+interval '2 days');""")
    if live:f.sql(f"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','task','{t}','video_final')")
    return t

def state(t):
    return json.loads(f.sql(f"""SELECT jsonb_build_object(
    'task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
    'batches',(SELECT COALESCE(jsonb_agg(to_jsonb(b) ORDER BY id),'[]') FROM publish_batches b WHERE task_id='{t}'),
    'jobs',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY platform),'[]') FROM publish_jobs j WHERE task_id='{t}'),
    'events',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY aggregate_id),'[]') FROM outbox_events e WHERE aggregate_id IN (SELECT id::text FROM publish_jobs WHERE task_id='{t}')),
    'ops',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY operation_key),'[]') FROM operation_inbox o WHERE task_id='{t}' OR operation_key IN(SELECT operation_key FROM publish_jobs WHERE task_id='{t}')),
    'flows',(SELECT count(*) FROM vr2_workflows WHERE task_id='{t}'),
    'assets',(SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]') FROM assets a WHERE task_id='{t}'),
    'storage',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY storage_key),'[]') FROM storage_objects o WHERE storage_key LIKE 'v2/render/{t}/%'),
    'refs',(SELECT COALESCE(jsonb_agg(to_jsonb(r) ORDER BY owner_type,owner_id,role),'[]') FROM storage_object_refs r WHERE storage_key LIKE 'v2/render/{t}/%'))"""))

def validate(s):
    t=s["task"];b=s["batches"][0]
    assert len(s["batches"])==1 and len(s["jobs"])==len(s["events"])==len(s["ops"])==2 and s["flows"]==0,s
    assert t["status"]=="publishing" and t["active_publish_batch_id"]==b["id"]
    assert t["publish_review_fingerprint"]==FP and t["publish_review_result"]==REVIEW and t["publish_review_approved"]
    assert b["state"]=="active" and b["request_json"]=={"runtime":"rust-mixed-v1","fingerprint":fp(body(t["id"])),"platforms":["xiaohongshu","kuaishou"],"auto_parent":None}
    for job in s["jobs"]:
        p=job["platform"];account=A if p=="xiaohongshu" else B
        assert job["account_id"]==account and job["state"]=="submitting" and job["batch_id"]==b["id"]
        assert job["meta_json"]=={"platform":p,"account_id":account,"account_name":"fixture-"+p,"video":{"type":"storage","key":body(t["id"])["video_key"]},"cover":None,"meta":META,"platform_options":{}}
        event=next(e for e in s["events"] if e["operation_key"]==job["operation_key"])
        op=next(o for o in s["ops"] if o["operation_key"]==job["operation_key"])
        assert event["status"]=="native_pending" and event["args_json"]=={"args":[job["id"]],"queue":"social_publish"}
        assert op["runtime_engine"]=="rust-sau-publish" and op["status"]=="pending" and op["request_json"]=={"job_id":job["id"]}
        assert all(row.get("lease_owner") is None and row.get("lease_until") is None for row in (job,event,op))
        assert event["attempt_count"]==op["attempt_count"]==0
        assert abs((datetime.fromisoformat(op["bili_sync_reference_deadline"])-datetime.fromisoformat(op["created_at"])-timedelta(days=7)).total_seconds())<1
    assert len(s["refs"])==1 and s["refs"][0]["owner_type"]=="task"

def normalize(s):
    t=s["task"]["id"];mapping={t:"TASK",s["batches"][0]["id"]:"BATCH",fp(body(t)):"REQUEST_FP"}
    for j in s["jobs"]:
        platform=j["platform"];mapping[j["id"]]=platform+"-JOB"
        for e in s["events"]:
            if e["aggregate_id"]==j["id"]:mapping[e["id"]]=platform+"-EVENT"
        for o in s["ops"]:
            if o["operation_key"]==j["operation_key"]:mapping[o["id"]]=platform+"-OP"
    mapping[s["assets"][0]["id"]]="ASSET"
    def norm(x,key=""):
        if isinstance(x,str):
            if key.endswith("_at") or key.endswith("_until") or key=="bili_sync_reference_deadline":return "<timestamp>"
            for a,b in mapping.items():x=x.replace(a,b)
            return x
        if isinstance(x,dict):return {k:norm(v,k) for k,v in x.items()}
        if isinstance(x,list):return [norm(v,key) for v in x]
        return x
    out=norm(s)
    for k in ("jobs","events","ops"):out[k].sort(key=lambda v:v["id"])
    return out

def trace_check(path,probe,root):
    lines=path.read_text(errors="replace").splitlines()
    execs=[l for l in lines if "execve(" in l or "execveat(" in l]
    assert execs and str(f.RUST) in execs[0]
    assert all(f'execve("{probe}"' in l for l in execs[1:]),execs
    conns=[l for l in lines if "connect(" in l]
    assert conns and all(("AF_UNIX" in l and f'sun_path="{root}/pg/.s.PGSQL.5432"' in l) or ("AF_UNIX" in l and 'sun_path="/var/run/nscd/socket"' in l and "= -1 ENOENT" in l) for l in conns),conns

def main():
    pa=argparse.ArgumentParser();pa.add_argument("--fixture-netns",action="store_true",required=True);pa.add_argument("--baseline",action="store_true");a=pa.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    orig=f.env_for;rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-sau-mixed-") as tmp:
        root=pathlib.Path(tmp);probe=root/"fixture-ffprobe"
        shutil.copyfile(PROBE,probe);probe.chmod(0o700)
        probe_env={"VR_SAU_FIXTURE_ROOT":str(root)}
        args=[str(probe),"-v","error","-show_entries","format=duration,format_name,bit_rate:stream=codec_type,codec_name,width,height,pix_fmt,bits_per_raw_sample,avg_frame_rate,r_frame_rate,bit_rate","-of","json"]
        probe_task=str(uuid4());p=root/"v2"/"render"/probe_task/"fixture.mp4";p.parent.mkdir(parents=True)
        def check_probe(path,ok):
            result=subprocess.run([*args,str(path)],env=probe_env,capture_output=True,timeout=5)
            assert (result.returncode==0)==ok,(path,result.returncode)
        p.write_bytes(VIDEO);check_probe(p,True)
        for extra in (b"suffix",b"\n",b"\x00",b"suffix\n"):
            p.write_bytes(VIDEO+extra);check_probe(p,False)
        p.write_bytes(VIDEO)
        wrong=p.with_name("wrong.mp4");wrong.write_bytes(VIDEO);check_probe(wrong,False)
        uppercase=p.parent.with_name(probe_task.upper())/"fixture.mp4";uppercase.parent.mkdir();uppercase.write_bytes(VIDEO);check_probe(uppercase,False)
        check_probe(p.parent/".."/probe_task/"fixture.mp4",False)
        link=p.parent/"fixture.mp4";link.unlink();link.symlink_to(wrong);check_probe(link,False)
        with tempfile.TemporaryDirectory(prefix="vr-sau-mixed-") as alt:
            wrongroot=pathlib.Path(alt)/"v2"/"render"/probe_task/"fixture.mp4";wrongroot.parent.mkdir(parents=True);wrongroot.write_bytes(VIDEO);check_probe(wrongroot,False)
        print("PASS exact synthetic probe bytes/EOF including NUL, path/UUID/root/symlink guards",flush=True)
        f.env_for=lambda rt,db:dict(orig(rt,db),VIDEOROLL_V2_FFPROBE=str(probe),VR_SAU_FIXTURE_ROOT=str(root),VIDEOROLL_V2_ENABLE_SAU_PUBLISH="true",VIDEOROLL_V2_SOCIAL_PUBLISHER_URL="http://127.0.0.1:9",VIDEOROLL_V2_SAU_STORAGE_ROOT=str(rt),INTERNAL_API_SECRET="synthetic-fixture-secret-only",VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true",VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH="true",VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH="true")
        try:
            db=init(root)
            marker=uuid4().hex;f.sql(f"CREATE TABLE sau_mixed_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_mixed_fixture_marker VALUES('{marker}')")
            for p,id in (("xiaohongshu",A),("kuaishou",B)):
                f.sql(f"INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state) VALUES('{id}','{p}','fixture-{p}','',true,'valid')")
            f.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES('publish.platforms',{js({'xiaohongshu':True,'kuaishou':True})},1),('publish.review.settings',{js(RULES)},1)")
            rust=start_trace(root,db);c=f.start(f.C,root,db)
            def rust_call(t):return req(rust[2],t,body(t))[:2]
            def c_call(t):return req(c[2],t,body(t))[:2]
            t=seed(root);before=state(t)
            x=rust_call(t);print("ORIGINAL",x,flush=True);assert x[0]==200,x
            after=state(t);validate(after);assert after["assets"]==before["assets"] and after["refs"]==before["refs"] and after["storage"]==before["storage"]
            assert c_call(t)==x and state(t)==after
            print("PASS original positive two-SAU native mixed fixture / C existing receipt replay; no credentials/model/worker",flush=True)
            t_http=seed(root);http_before=state(t_http)
            http=c_call(t_http);assert http[0]==200,http
            http_after=state(t_http);validate(http_after)
            ca,ra=normalize(http_after),normalize(after)
            assert ca==ra,[k for k in ca if ca[k]!=ra[k]]
            assert all(http_after[k]==http_before[k] for k in ("assets","refs","storage"))
            assert rust_call(t_http)==c_call(t_http)==http and state(t_http)==http_after
            print("PASS C HTTP first admission, exact normalized persisted state and Rust receipt replay",flush=True)
            if not a.baseline:
                env=dict(f.env_for(root,db),VR_SAU_FIXTURE_DATABASE_URL=db,VR_SAU_FIXTURE_ROOT=str(root),VR_SAU_FIXTURE_MARKER=marker)
                # Refuse PG environment steering and alternative/symlink socket
                # before libpq even attempts a connection.
                guard_task=seed(root)
                def guard_denies(extra,label):
                    trace=root/("guard-"+label+".trace")
                    p=subprocess.run(["strace","-f","-qq","-e","trace=connect","-o",str(trace),str(DRIVER),guard_task],env=dict(env,**extra),capture_output=True,timeout=8)
                    assert p.returncode==2,(label,p.returncode)
                    assert "connect(" not in trace.read_text(),label
                guard_denies({"PGHOSTADDR":"127.0.0.1"},"host")
                guard_denies({"PGPORT":"5433"},"port")
                guard_denies({"PGSERVICE":"fixture"},"service")
                with tempfile.TemporaryDirectory(prefix="vr-sau-mixed-") as alternate:
                    alt=pathlib.Path(alternate)
                    alturl=db.split("?host=")[0]+"?host="+quote(str(alt/"pg"),safe="")
                    (alt/"pg").symlink_to(root/"pg",target_is_directory=True)
                    guard_denies({"VR_SAU_FIXTURE_ROOT":alternate,"VR_SAU_FIXTURE_DATABASE_URL":alturl},"pg-link")
                    (alt/"pg").unlink();(alt/"pg").mkdir()
                    guard_denies({"VR_SAU_FIXTURE_ROOT":alternate,"VR_SAU_FIXTURE_DATABASE_URL":alturl},"socket-absent")
                    (alt/"pg"/".s.PGSQL.5432").symlink_to(root/"pg"/".s.PGSQL.5432")
                    guard_denies({"VR_SAU_FIXTURE_ROOT":alternate,"VR_SAU_FIXTURE_DATABASE_URL":alturl},"socket-link")
                print("PASS ambient PG and symlink/missing socket rejected before connect",flush=True)
                def driver_call(task,trace=False):
                    argv=[str(DRIVER),task]
                    if trace:argv=["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(root/"c.trace"),*argv]
                    p=subprocess.run(argv,env=env,capture_output=True,text=True,check=True,timeout=15)
                    v=json.loads(p.stdout)
                    if v["status"]==500:print("C fixture diagnostic:",p.stderr,flush=True)
                    return v["status"],v["body"]
                tc=seed(root);prior=state(tc)
                y=driver_call(tc,trace=True);assert y[0]==200,y
                sc=state(tc);validate(sc)
                aa,bb=normalize(sc),normalize(after)
                assert aa==bb,[k for k in aa if aa[k]!=bb[k]]
                assert sc["assets"]==prior["assets"] and sc["refs"]==prior["refs"] and sc["storage"]==prior["storage"]
                assert driver_call(tc)==rust_call(tc)==c_call(tc)==y and sc==state(tc)
                # Actual C driver subprocess performs no worker/ffprobe/model process.
                lines=(root/"c.trace").read_text(errors="replace").splitlines()
                execs=[l for l in lines if "execve(" in l or "execveat(" in l]
                assert len(execs)==1 and str(DRIVER) in execs[0],execs
                conns=[l for l in lines if "connect(" in l]
                assert conns and all(("AF_UNIX" in l and f'sun_path="{root}/pg/.s.PGSQL.5432"' in l) or ("AF_UNIX" in l and 'sun_path="/var/run/nscd/socket"' in l and "= -1 ENOENT" in l) for l in conns),conns
                print("PASS exact normalized C-first vs original task/batch/jobs/inboxes/outboxes/asset/ref/lease state",flush=True)
                tc=seed(root)
                with ThreadPoolExecutor(max_workers=6) as pool:
                    rows=list(pool.map(lambda i:(rust_call if i%2 else driver_call)(tc),range(6)))
                assert all(row==rows[0] and row[0]==200 for row in rows),rows
                sc=state(tc);validate(sc)
                assert driver_call(tc)==rust_call(tc)==rows[0] and state(tc)==sc
                print("PASS 6 mixed concurrent same receipt",flush=True)
                def refused(t,expected=409):
                    before=state(t);x=rust_call(t);y=driver_call(t);assert x==y and x[0]==expected,(x,y)
                    assert state(t)==before
                refused(seed(root,license="unknown"));refused(seed(root,status="canceled"))
                refused(seed(root,live=False),404)
                tc=seed(root);f.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state) VALUES('{uuid4()}','{tc}','kuaishou','failed')");refused(tc)
                tc=seed(root);f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{uuid4()}','{tc}',1,'running','render')");refused(tc)
                # Second target invalid after first inserts; transaction must roll back both.
                tc=seed(root);f.sql(f"UPDATE accounts SET check_state='unchecked' WHERE id='{B}'")
                try:refused(tc)
                finally:f.sql(f"UPDATE accounts SET check_state='valid' WHERE id='{B}'")
                tc=seed(root);login=str(uuid4())
                f.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) VALUES('{login}','fixture-login:{login}','rust-sau-login','pending',{js({'platform':'kuaishou','account_name':'fixture-kuaishou'})})")
                try:refused(tc)
                finally:f.sql(f"DELETE FROM operation_inbox WHERE id='{login}'")
                for deferred in (False,True):
                    tc=seed(root);f.sql("""CREATE FUNCTION sau_fixture_fault() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN
                    IF EXISTS(SELECT 1 FROM publish_jobs WHERE id::text=NEW.aggregate_id AND platform='kuaishou') THEN RAISE EXCEPTION 'fixture second target rollback'; END IF;
                    RETURN NEW; END$$""")
                    clause="CONSTRAINT TRIGGER sau_fixture_fault AFTER INSERT ON outbox_events DEFERRABLE INITIALLY DEFERRED" if deferred else "TRIGGER sau_fixture_fault BEFORE INSERT ON outbox_events"
                    f.sql("CREATE "+clause+" FOR EACH ROW EXECUTE FUNCTION sau_fixture_fault()")
                    try:refused(tc,500)
                    finally:f.sql("DROP TRIGGER sau_fixture_fault ON outbox_events;DROP FUNCTION sau_fixture_fault()")
                    assert driver_call(tc)[0]==200;validate(state(tc))
                # Never invoke Rust on missing review: original would attempt
                # model configuration. Synthetic C fixture denies untouched.
                tc=seed(root,review=False);before=state(tc)
                assert driver_call(tc)[0]==501 and before==state(tc)
                tc=seed(root,video=False);before=state(tc)
                assert driver_call(tc)[0]==501 and before==state(tc)
                print("PASS ownership/license/occupancy/active workflow/account/login/refusal + immediate/deferred rollback/recovery + fixture proof holds",flush=True)

        finally:
            if c:f.stop(c)
            if rust:stop_trace(rust);trace_check(rust[3],probe,root)
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
