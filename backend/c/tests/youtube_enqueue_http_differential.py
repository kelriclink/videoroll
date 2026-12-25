#!/usr/bin/env python3
"""Real admission HTTP only. No worker, downloader, provider or external connect."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import hashlib
import http.client
import json
import os
import re
import subprocess
from pathlib import Path
import tempfile
from uuid import uuid4
from knowledge_canonical_get_differential import Fixture, namespace_check, PATH, start, stop, request

STAMP="2026-01-02T00:00:00Z"
OVERRIDES={"manual_download_only":True,"manual_download_enqueued":True,"legacy_auto_runtime_profile":False,
           "auto_publish":False,"auto_publish_platforms":[],"auto_dub_p2":False}
def lit(x):return "'"+str(x).replace("'","''")+"'"
def js(x):return lit(json.dumps(x))+"::jsonb"
def call(port,t,token,body=b"ignored",auth=True):
    c=http.client.HTTPConnection("127.0.0.1",port,timeout=20)
    headers={"x-videoroll-v2-internal-token":token} if auth else {}
    try:
        c.request("POST",f"/api/v1/tasks/{t}/actions/youtube_download_enqueue",body=body,headers=headers)
        r=c.getresponse();mime=r.getheader("Content-Type");data=r.read(65537);assert len(data)<=65536
        return r.status,mime,json.loads(data) if mime and mime.startswith("application/json") else data.decode("utf8")
    finally:c.close()
def seed(f,root,*,source="youtube",owner="rust",status="created",flow=None,stage="download",cfg=None,
         job=None,legacy=None,pub=False,media=None,task_time=STAMP,flow_time=STAMP):
    task,work,receipt,asset=[str(uuid4()) for _ in range(4)]
    f.sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,created_at,updated_at,error_code,error_message) VALUES('{task}',{lit(source)},'https://youtu.be/0123456789A','authorized',{lit(status)},{lit(owner)},{lit(task_time)},{lit(task_time)},'old-code','old-error')")
    if flow:
        f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration,created_at,updated_at) VALUES('{work}','{task}',1,{lit(flow)},{lit(stage)},{js(cfg)},{lit(flow_time)},{lit(flow_time)})")
    if job:
        assert flow
        f.sql(f"INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,generation,max_attempts,runtime_engine,created_at,updated_at) VALUES('{receipt}','fixture:{receipt}',{lit(job)},'{{}}','{work}','{task}','download',1,4,'rust-v2','{STAMP}','{STAMP}')")
    if legacy:
        f.sql(f"INSERT INTO operation_inbox(id,operation_key,status) VALUES('{uuid4()}','youtube-download:{task}',{lit(legacy)})")
    if pub:
        f.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state) VALUES('{uuid4()}','{task}','bilibili','draft')")
    if media:
        key=f"v2/raw/{task}/source.mp4"
        if media=="invalid":key="../invalid"
        f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES('{asset}','{task}','video_raw',{lit(key)},'{STAMP}')")
        if media not in ("missing","invalid"):
            p=root/key;p.parent.mkdir(parents=True)
            if media=="file":p.write_bytes(b"fixture")
            elif media=="empty":p.touch()
            elif media=="dir":p.mkdir()
            elif media=="symlink":p.symlink_to(root/"missing")
            elif media=="fifo":os.mkfifo(p)
            else:raise AssertionError(media)
    return task

def snapshot_sql(f,statement):
    assert f.container and f.inspect()==f.container
    result=subprocess.run(f.docker("exec",f.container,"psql","-U","postgres","-Atq",
                                  "-v","ON_ERROR_STOP=1","-v","VERBOSITY=verbose","-c",statement),
                          env=f.env,text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE,timeout=90)
    if result.returncode:
        line=next((x for x in result.stderr.splitlines() if x.startswith("ERROR:")),"")
        match=re.match(r"ERROR:\s+([0-9A-Z]{5}):",line)
        state=match.group(1) if match else "unknown"
        category={"42P01":"undefined_relation","42703":"undefined_column","42702":"ambiguous_column",
                  "42883":"undefined_function","42601":"syntax","42804":"datatype","22P02":"invalid_input",
                  "42803":"grouping"}.get(state,"other")
        # Fixed labels only: never print PostgreSQL stderr, SQL, or credentials.
        labels=("tasks","pipeline_runs","operation_inbox","workflow_events","assets","publish_jobs",
                "storage_object_refs","storage_objects","storage_workdirs","outbox_events","generation",
                "stage","id","task_id","workflow_id","storage_key","owner_type","owner_id","role","path_key")
        present=",".join(x for x in labels if re.search(r"\b"+x+r"\b",line))
        raise RuntimeError(f"B70 snapshot SQLSTATE={state} category={category} labels={present}") from None
    return result.stdout.strip()

def snap(f,t):
    return json.loads(snapshot_sql(f,f"""SELECT jsonb_build_object(
      'task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
      'flows',(SELECT COALESCE(jsonb_agg(to_jsonb(w) ORDER BY generation),'[]') FROM pipeline_runs w WHERE task_id='{t}'),
      'jobs',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY generation,stage,id),'[]') FROM operation_inbox j WHERE task_id='{t}' OR operation_key='youtube-download:{t}'),
      'events',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY w.generation,e.created_at,e.id),'[]') FROM workflow_events e JOIN pipeline_runs w ON w.id=e.workflow_id WHERE w.task_id='{t}'),
      'assets',(SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY id),'[]') FROM assets a WHERE task_id='{t}'),
      'publish',(SELECT COALESCE(jsonb_agg(to_jsonb(p) ORDER BY id),'[]') FROM publish_jobs p WHERE task_id='{t}'),
      'pins',(SELECT COALESCE(jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_type,owner_id,role),'[]') FROM storage_object_refs r WHERE owner_id IN(SELECT id FROM pipeline_runs WHERE task_id='{t}') OR storage_key IN(SELECT storage_key FROM assets WHERE task_id='{t}')),
      'objects',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY storage_key),'[]') FROM storage_objects o WHERE storage_key IN(SELECT storage_key FROM assets WHERE task_id='{t}')),
      'workdirs',(SELECT COALESCE(jsonb_agg(to_jsonb(w) ORDER BY path_key),'[]') FROM storage_workdirs w WHERE task_id='{t}'),
      'outbox',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY id),'[]') FROM outbox_events e))"""))
def norm(t,s):
    ids={t:"TASK"}
    for name in ("flows","jobs","events","assets","publish"):
        for i,row in enumerate(s[name]):ids[row["id"]]=f"{name}:{i}"
    for name in ("pins","objects","workdirs"):
        for i,row in enumerate(s[name]):
            if isinstance(row.get("id"),str):ids[row["id"]]=f"{name}:{i}"
    # The physical operation ledger also has a non-null default deadline
    # reserved for Bilibili subtitle syncs, including unrelated download jobs.
    for row in s["jobs"]:
        deadline=datetime.fromisoformat(row["bili_sync_reference_deadline"])
        created=datetime.fromisoformat(row["created_at"])
        assert deadline.tzinfo is not None and created.tzinfo is not None
        if not row["created_at"].startswith("2026-01-02"):
            assert (deadline-created).total_seconds()==604800, "synthetic default seven-day deadline"
    def project(v,k=""):
        if isinstance(v,dict):return {a:project(b,a) for a,b in v.items()}
        if isinstance(v,list):return [project(x,k) for x in v]
        if isinstance(v,str):
            if k.endswith("_at") or k in ("lease_until","available_at","retain_until","bili_sync_reference_deadline"):
                if v in ("infinity","-infinity"):return v
                dt=datetime.fromisoformat(v);assert dt.tzinfo is not None
                if v.startswith("2026-01-02"):return v
                delta=(dt-datetime.now(timezone.utc)).total_seconds()
                if k=="bili_sync_reference_deadline":
                    assert abs(delta-604800)<300, "synthetic seven-day deadline bounds"
                    return "reference-plus-seven-days"
                if k=="retain_until" and abs(delta-172800)<300:return "retention-plus-two-days"
                assert abs(delta)<300,("unexpected synthetic timestamp",k)
                return "transaction-time"
            for a,b in ids.items():v=v.replace(a,b)
        return v
    return project(s)
def diff_paths(a,b):
    # Fixed structural labels and value classes only; never print fixture rows.
    keys=set("task flows jobs events assets publish pins objects workdirs outbox id task_id generation current_stage engine workflow_name external_run_id state request_json error_message started_at finished_at created_at updated_at operation_key status result_json lease_owner lease_until heartbeat_at attempt_count retry_after recovery_count restart_token last_error completed_at runtime_engine workflow_id stage max_attempts lease_token available_at external_ticket job_id kind details source_type source_url source_license source_proof_url stopped_status priority origin_kind origin_run_id restart_generation created_by error_code retry_count active_publish_batch_id runtime_owner runtime_origin publish_meta_json publish_meta_revision publish_meta_sha256 publish_meta_updated_at publish_review_fingerprint publish_review_approved publish_review_result publish_review_checked_at download_stage_job_id download_stage_bytes download_stage_total_bytes download_stage_speed download_stage_eta_seconds download_stage_percent download_stage_updated_at manual_download_only manual_download_enqueued legacy_auto_runtime_profile auto_publish auto_publish_platforms auto_dub_p2 storage_key owner_id owner_type role path_key retain_until due_at dubbing_source_video_key dubbing_source_srt_key dubbing_output_video_key dubbing_model_job_id dubbing_model_status dubbing_run_created_at p2_dubbing_job_id p2_aid p2_output_video_key p2_title p2_state p2_attempt p2_uploaded_filename p2_uploaded_cid p2_last_error p2_operator_evidence p2_claimed_at p2_finished_at p2_created_at sau_platform sau_account_id sau_video_key sau_cover_key sau_platform_options sau_fingerprint sau_job_id sau_external_id sau_external_url sau_dispatched_at sau_accepted_at bili_sync_source_key bili_sync_source_checksum bili_sync_aid bili_sync_bvid bili_sync_parts bili_sync_state bili_sync_submitted bili_sync_attempts bili_sync_next_attempt_at bili_sync_lease_token bili_sync_lease_until bili_sync_inflight_cid bili_sync_last_error bili_sync_reference_deadline bili_sync_created_at bili_sync_inflight_lan bili_sync_inflight_checksum".split())
    values=("transaction-time","retention-plus-two-days","reference-plus-seven-days","infinity","-infinity","pending","running","created",
            "download","rust-v2","videoroll.rust.pipeline","workflow.restarted_from_stage","TASK",
            "vr2:flows:0:download:1")
    def cls(x):
        if x is None:return "null"
        if type(x) is bool:return "true" if x else "false"
        if type(x) is int:return "zero" if x==0 else "nonzero-integer"
        if isinstance(x,str) and x in values:return x
        if isinstance(x,str) and re.fullmatch(r"(flows|jobs|events|assets|publish):[0-9]+",x):return "normalized-id"
        return type(x).__name__
    found=[]
    def visit(x,y,path):
        if len(found)>=12:return
        if type(x) is type(y) and isinstance(x,dict):
            for k in sorted(x.keys()|y.keys()):
                child=path+"."+(k if k in keys else "<field>")
                if k not in x or k not in y:found.append((child,"missing" if k not in x else cls(x[k]),"missing" if k not in y else cls(y[k])))
                elif x[k]!=y[k] or type(x[k]) is not type(y[k]):visit(x[k],y[k],child)
                if len(found)>=12:return
        elif type(x) is type(y) and isinstance(x,(tuple,list)):
            if len(x)!=len(y):found.append((path,"size-mismatch","size-mismatch"))
            for i,(v,w) in enumerate(zip(x,y)):
                if i>=128 or len(found)>=12:return
                if v!=w or type(v) is not type(w):visit(v,w,path+f"[{i}]")
        elif x!=y or type(x) is not type(y):found.append((path,cls(x),cls(y)))
    visit(a,b,"root")
    return found[:12]

def response_norm(t,r):
    return r[0],r[1],json.loads(json.dumps(r[2]).replace(t,"TASK"))

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):
        p.add_argument("--"+lang,type=Path,required=True);p.add_argument("--"+lang+"-sha256",required=True)
    a=p.parse_args();bins=[a.rust.resolve(),a.c.resolve()]
    def hashes():
        for b,d in zip(bins,(a.rust_sha256,a.c_sha256)):
            with b.open("rb") as file:assert hashlib.file_digest(file,"sha256").hexdigest()==d
    hashes();assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    with tempfile.TemporaryDirectory(prefix="vr-b70-enqueue-",dir="/tmp") as tmp:
        root=Path(tmp);env={"PATH":PATH,"HOME":str(root)};namespace_check(env,a.parent_netns)
        f=Fixture(root,env);instances=[]
        try:
            f.init()
            for engine,b in zip(("rust","c"),bins):instances.append(start(b,engine,False,f))
            ports=[i[2] for i in instances];roots=[i[3].parent for i in instances];count=0
            def pair(label,opts,expected,change=False):
                nonlocal count
                results=[]
                for port,storage in zip(ports,roots):
                    t=seed(f,storage,**opts);before=snap(f,t);r=call(port,t,f.token);after=snap(f,t)
                    assert r[0]==expected,(label,r)
                    if not change:assert before==after,(label,"unexpected write")
                    else:
                        assert len(after["flows"])==len(before["flows"])+1
                        assert after["task"]["status"]=="created" and after["task"]["error_code"] is None and after["task"]["error_message"] is None
                        for key in ("assets","publish","outbox","pins","objects","workdirs"):assert after[key]==before[key],(label,key)
                        assert len(after["events"])==len(before["events"])+1
                    results.append((response_norm(t,r),norm(t,after)))
                assert results[0]==results[1],(label,diff_paths(results[0],results[1]));count+=1
            for label,opts in [("fresh",{}),("terminal object",dict(flow="failed",cfg={"source_recovery":{},"manual_download_only":False,"p1_first":True,"custom":{"a":1},"after_render_publish":{"saved":True}})),*( ("terminal nonobject "+str(i),dict(flow="failed",cfg=x)) for i,x in enumerate([None,[],[1],"text",False]) )]:pair(label,opts,200,True)
            for state in ("published","publishing","canceled","failed"):pair("terminal task "+state,dict(status=state),409)
            pair("local",dict(source="local"),409);pair("python invisible",dict(owner="python"),409);pair("python visible",dict(owner="python",flow="failed",cfg={}),404)
            for state in ("pending","queued","processing","unknown"):pair("legacy "+state,dict(legacy=state),409)
            for state in ("pending","running","awaiting","unknown","failed"):
                pair("latest "+state,dict(flow="running" if state in ("pending","running","awaiting") else state,job=state,cfg={}),200 if state in ("pending","running","awaiting") else 409)
            for media in ("file","empty","missing","dir","fifo","invalid","symlink"):
                pair("receipt "+media,dict(flow="succeeded",job="succeeded",cfg={},media=media),200 if media=="file" else 400 if media in ("invalid","symlink") else 409)
            for state in ("unknown","paused","running"):
                pair("publication precedence "+state,dict(flow=state,cfg={},pub=True),409)
            pair("matching without job",dict(flow="running",cfg=OVERRIDES),502)
            pair("different settings",dict(flow="running",cfg={}),409)
            pair("nonempty auto publish platforms",dict(flow="running",cfg={**OVERRIDES,"auto_publish_platforms":["bilibili"]}),409)
            pair("other active stage",dict(flow="running",stage="subtitle",cfg={}),409)
            pair("paused",dict(flow="paused",cfg={}),409);pair("unknown",dict(flow="unknown",cfg={}),409)
            assert count==39
            print(f"B70 exact initial HTTP+ledger pairs={count}",flush=True)
            # SQLx 0.8.6 binary chrono decode adds the signed i64 microseconds
            # to its epoch, and Chrono NaiveDateTime::add panics on overflow.
            # Match the safety invariant, not the invalid database row's panic.
            hold="task chrono infinity"
            for engine,port,storage in zip(("rust","c"),ports,roots):
                t=seed(f,storage,task_time="infinity");before=snap(f,t)
                if engine=="rust":
                    try:call(port,t,f.token)
                    except http.client.RemoteDisconnected:pass
                    else:raise AssertionError((hold,"expected Rust disconnect"))
                    log=storage/"server.log"
                    with log.open("rb") as fd:
                        fd.seek(max(0,log.stat().st_size-65536))
                        tail=fd.read(65536)
                    assert b"NaiveDateTime + TimeDelta" in tail and b"overflowed" in tail,(hold,"expected Rust chrono panic category")
                else:
                    assert call(port,t,f.token)==(500,"application/json",{"detail":"internal server error"}),(hold,"C safe 500")
                assert before==snap(f,t),(hold,engine,"unexpected write")
                assert request(port,"/health")[0]==200,(hold,engine,"API health")
            print("B70 safety hold: invalid DB timestamp Rust chrono disconnect; C500; both unchanged and healthy",flush=True)
            for t in ("bad",str(uuid4())):
                answers=[call(port,t,f.token) for port in ports];assert answers[0]==answers[1],answers
                count+=1
            t=seed(f,roots[0]);before=snap(f,t)
            assert call(ports[0],t,f.token,auth=False)==call(ports[1],t,f.token,auth=False)
            assert snap(f,t)==before
            # Same endpoint and mixed-engine concurrent first admissions; only one generation/job/event.
            for routes in ([ports[0]]*6,[ports[1]]*6,[ports[i%2] for i in range(6)]):
                t=seed(f,roots[0]);before=snap(f,t)
                with ThreadPoolExecutor(max_workers=6) as pool:answers=list(pool.map(lambda port:call(port,t,f.token),routes))
                assert all(r[0]==200 and r[2]=={"task_id":t,"status":"queued"} for r in answers)
                after=snap(f,t);assert len(after["flows"])==len(after["jobs"])==len(after["events"])==1
                assert after["flows"][0]["request_json"]==OVERRIDES and after["jobs"][0]["max_attempts"]==4
                for key in ("assets","publish","outbox","pins","objects","workdirs"):assert after[key]==before[key],key
            # A trigger suppressing the job proves original postcommit 502 semantics.
            f.sql("CREATE FUNCTION b70_skip() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF NEW.runtime_engine='rust-v2' AND NEW.stage='download' THEN RETURN NULL; END IF; RETURN NEW; END$$; CREATE TRIGGER b70_skip BEFORE INSERT ON operation_inbox FOR EACH ROW EXECUTE FUNCTION b70_skip()")
            try:pair("postcommit missing job",{},502,True)
            finally:f.sql("DROP TRIGGER b70_skip ON operation_inbox; DROP FUNCTION b70_skip()")
            for defer in (False,True):
                f.sql("CREATE FUNCTION b70_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF NEW.kind='workflow.restarted_from_stage' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END$$")
                clause="CONSTRAINT TRIGGER b70_fail AFTER INSERT ON workflow_events DEFERRABLE INITIALLY DEFERRED" if defer else "TRIGGER b70_fail BEFORE INSERT ON workflow_events"
                f.sql("CREATE "+clause+" FOR EACH ROW EXECUTE FUNCTION b70_fail()")
                try:pair("rollback "+str(defer),{},500)
                finally:f.sql("DROP TRIGGER b70_fail ON workflow_events; DROP FUNCTION b70_fail()")
            # The pre-existing receipt/recovery cases use the same actual admission path; no worker invocation.
            os.environ["VIDEOROLL_RUST_TEST_BINARY"]=str(bins[0]);os.environ["VIDEOROLL_C_TEST_BINARY"]=str(bins[1])
            import source_recovery_differential as recover
            recover.sql=f.sql
            sha=hashlib.sha256(b"fixture bytes").hexdigest();size=len(b"fixture bytes")
            recovery=[dict(checksum=False),dict(flow_state="paused"),dict(history=True),dict(receipt=False),dict(mismatch=True),dict(size_mismatch=True),dict(task_state="published"),dict(legacy=True),dict(license_name="unknown"),dict(object_state="deleting"),dict(deleting_workdir=True),dict(empty=True),dict(invalid_key=True),dict(object_state="live")]
            for opts in recovery:
                results=[]
                for port,storage in zip(ports,roots):
                    case=recover.seed(storage,sha,size,"enqueue-only",**opts);before=recover.snapshot(case);full_before=snap(f,case["task"])
                    answer=call(port,case["task"],f.token);after=recover.snapshot(case);full_after=snap(f,case["task"])
                    if opts==dict(object_state="live"):
                        assert answer[0]==200 and after["pins"]==1 and len(after["flows"])==2 and len(after["jobs"])==2
                        assert call(port,case["task"],f.token)==answer
                        assert recover.snapshot(case)==after and snap(f,case["task"])==full_after
                        for key in ("assets","publish","outbox","objects","workdirs"):assert full_before[key]==full_after[key],key
                        assert len(full_after["pins"])==len(full_before["pins"])+1
                    else:assert answer[0]==409 and after==before and full_after==full_before
                    results.append((response_norm(case["task"],answer),after,norm(case["task"],full_after)))
                assert results[0]==results[1],opts
            print(f"PASS B70 exact enqueue HTTP {count} pairs, 3 concurrent first admissions, {len(recovery)} recovery pairs, 1 invalid-DB chrono safety hold; no Worker",flush=True)
        finally:
            try:
                failures=[]
                for inst in reversed(instances):
                    try:stop(inst,f)
                    except BaseException as exc:failures.append(exc)
                if failures:raise failures[0]
            finally:
                try:f.close()
                finally:hashes()
        print("PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
if __name__=="__main__":main()
