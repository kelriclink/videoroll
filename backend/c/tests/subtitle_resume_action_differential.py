#!/usr/bin/env python3
"""Actual bodyless subtitle_resume admission, paired Rust/C on disposable PG.

No Worker, provider, media decoder, aliases, external network or production DB.
The caller must supply the independently fenced binaries and isolated PG fixture.
"""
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
import subprocess
import tempfile
from uuid import UUID, uuid4

from knowledge_canonical_get_differential import Fixture, namespace_check, PATH, start, stop, request

FIXTURE_START=datetime.now(timezone.utc)
fixture=None
CONFIG={"legacy_auto_runtime_profile":True,"auto_publish":True,"auto_publish_platforms":["bilibili"],
        "source_recovery":{"fixture":True},"manual_download_only":True,"manual_download_enqueued":True,
        "after_render_publish":{"fixture":True},"after_render_input":{"fixture":True},"subtitle_resume_plan":{"fixture":True},
        "p1_first":True,"parallel_echo":True,"parallel_youdub":True,"post_publish_p2":"fixture","post_publish_auto_append":True,
        "subtitle":{"fixture":"keep"},"render":{"fixture":"keep"}}
DROP={"source_recovery","manual_download_only","manual_download_enqueued","p1_first","parallel_echo",
      "parallel_youdub","post_publish_p2","post_publish_auto_append"}

class OwnedPG(Fixture):
    def inspect(self):
        found=subprocess.run(self.docker("ps","-a","--no-trunc","--filter","name=^/"+self.name+"$",
                "--format","{{.ID}}"),env=self.env,check=True,capture_output=True,text=True,timeout=15).stdout.splitlines()
        if not found:return None
        assert len(found)==1 and re.fullmatch(r"[0-9a-f]{64}",found[0])
        info=json.loads(subprocess.run(self.docker("inspect","--type","container",found[0]),
            env=self.env,check=True,capture_output=True,text=True,timeout=15).stdout)[0]
        assert info["Id"]==found[0] and info["Name"]=="/"+self.name
        assert info["Config"]["Labels"]["vr.fixture"]==self.label
        assert info["HostConfig"]["NetworkMode"]=="none" and not info["HostConfig"]["PortBindings"]
        assert [m["Source"] for m in info["Mounts"] if m["Type"]=="bind" and
                m["Destination"]=="/var/run/postgresql"]==[str(self.sock)]
        assert self.sock.is_relative_to(self.root)
        return found[0]

    def close(self):
        owner=self.inspect()
        if owner is not None:
            assert self.container is None or owner==self.container
            subprocess.run(self.docker("rm","-f","-v",owner),env=self.env,check=True,
                           stdout=subprocess.DEVNULL,stderr=subprocess.PIPE,timeout=90)
        assert self.inspect() is None
        self.container=None

def lit(v):return "'"+str(v).replace("'","''")+"'"
def sql(q):return fixture.sql(q)

def seed(*,state="failed",owner="rust",assets=("video_raw",),flows=(),receipt=None,cutover=False):
    t=str(uuid4())
    sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,error_code,error_message)"
        f" VALUES('{t}','local','authorized',{lit(state)},{lit(owner)},'before','before')")
    for kind in assets:
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{t}',{lit(kind)},'v2/fixture/{t}/{kind}')")
    old=[]
    for gen,(flowstate,stage,jobstate,config) in enumerate(flows,1):
        w,j=str(uuid4()),str(uuid4());old.append((w,j if jobstate else None))
        sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
            f" VALUES('{w}','{t}',{gen},{lit(flowstate)},{lit(stage)},{lit(json.dumps(config))}::jsonb)")
        if jobstate:
            sql(f"INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,state,operation_key)"
                f" VALUES('{j}','{t}','{w}',{gen},{lit(stage)},{lit(jobstate)},'old:{j}')")
    if receipt:
        state,ext=receipt
        sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,meta_json,external_id)"
            f" VALUES(gen_random_uuid(),'{t}','bilibili',{lit(state)},'{{}}',{lit(ext) if ext else 'NULL'})")
    if cutover:
        sql(f"INSERT INTO operation_inbox(id,task_id,runtime_engine,status,operation_key)"
            f" VALUES(gen_random_uuid(),'{t}','rust-task-cutover','completed','adopt:{t}')")
    return t,old

def snapshot(t):
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT jsonb_build_array(status,error_code,error_message,runtime_owner) FROM tasks WHERE id='{t}'),
      'flows',(SELECT coalesce(jsonb_agg(jsonb_build_array(generation,state,current_stage,configuration) ORDER BY generation),'[]')
         FROM vr2_workflows WHERE task_id='{t}'),
      'jobs',(SELECT coalesce(jsonb_agg(jsonb_build_array(generation,stage,state,attempts,max_attempts,payload,
         operation_key='vr2:'||workflow_id::text||':'||stage||':'||generation::text) ORDER BY generation),'[]')
         FROM vr2_jobs WHERE task_id='{t}'),
      'events',(SELECT coalesce(jsonb_agg(jsonb_build_array(e.kind,e.details,e.job_id IS NULL) ORDER BY w.generation),'[]')
         FROM workflow_events e JOIN vr2_workflows w ON w.id=e.workflow_id WHERE w.task_id='{t}'),
      'assets',(SELECT coalesce(jsonb_agg(kind ORDER BY kind),'[]') FROM assets WHERE task_id='{t}'))"""))

def physical(t):
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
      'flows',(SELECT COALESCE(jsonb_agg(to_jsonb(w) ORDER BY generation),'[]') FROM pipeline_runs w WHERE task_id='{t}'),
      'jobs',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY generation,stage,id),'[]') FROM operation_inbox j WHERE task_id='{t}'),
      'events',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY w.generation,e.created_at,e.id),'[]') FROM workflow_events e JOIN pipeline_runs w ON w.id=e.workflow_id WHERE w.task_id='{t}'),
      'assets',(SELECT COALESCE(jsonb_agg(to_jsonb(a) ORDER BY kind,id),'[]') FROM assets a WHERE task_id='{t}'),
      'publish',(SELECT COALESCE(jsonb_agg(to_jsonb(p) ORDER BY id),'[]') FROM publish_jobs p WHERE task_id='{t}'),
      'legacy',(SELECT COALESCE(jsonb_agg(to_jsonb(j) ORDER BY id),'[]') FROM subtitle_jobs j WHERE task_id='{t}'),
      'pins',(SELECT COALESCE(jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_type,owner_id,role),'[]') FROM storage_object_refs r WHERE owner_id='{t}' OR owner_id IN(SELECT id FROM pipeline_runs WHERE task_id='{t}') OR storage_key IN(SELECT storage_key FROM assets WHERE task_id='{t}')),
      'objects',(SELECT COALESCE(jsonb_agg(to_jsonb(o) ORDER BY storage_key),'[]') FROM storage_objects o WHERE storage_key IN(SELECT storage_key FROM assets WHERE task_id='{t}')),
      'workdirs',(SELECT COALESCE(jsonb_agg(to_jsonb(w) ORDER BY path_key),'[]') FROM storage_workdirs w WHERE task_id='{t}'),
      'outbox',(SELECT COALESCE(jsonb_agg(to_jsonb(e) ORDER BY id),'[]') FROM outbox_events e))"""))

def norm(t,data):
    ids={t:"TASK"}
    for table in ("flows","jobs","events","assets","publish","legacy","pins","objects","workdirs"):
        for i,row in enumerate(data[table]):
            if isinstance(row.get("id"),str):ids[row["id"]]=f"{table}:{i}"
    for job in data["jobs"]:
        created=datetime.fromisoformat(job["created_at"])
        deadline=datetime.fromisoformat(job["bili_sync_reference_deadline"])
        assert deadline-created==timedelta(days=7),"migration31 reference deadline drift"
    def project(v,k=""):
        if isinstance(v,dict):return {a:project(b,a) for a,b in v.items()}
        if isinstance(v,list):return [project(x,k) for x in v]
        if isinstance(v,str):
            if k.endswith("_at") or k in ("lease_until","available_at","retain_until","bili_sync_reference_deadline"):
                if v in ("infinity","-infinity"):return v
                dt=datetime.fromisoformat(v);assert dt.tzinfo is not None
                if k=="bili_sync_reference_deadline":dt-=timedelta(days=7)
                if k=="retain_until" and dt>datetime.now(timezone.utc)+timedelta(days=1):
                    assert abs((dt-datetime.now(timezone.utc)).total_seconds()-172800)<300
                    return "retention-plus-two-days"
                assert FIXTURE_START-timedelta(seconds=5)<=dt<=datetime.now(timezone.utc)+timedelta(seconds=5),k
                return "DEADLINE_PLUS_7D" if k=="bili_sync_reference_deadline" else "TIMESTAMP"
            for a,b in ids.items():v=v.replace(a,b)
        return v
    return project(data)

CHANGES = {"auto_publish": False, "auto_publish_platforms": []}
REMOVED = DROP | {"after_render_publish", "after_render_input", "subtitle_resume_plan"}
PLAN_REMOVED = REMOVED | {"legacy_auto_runtime_profile", "subtitle", "render",
    "selective_retranslate", "auto_publish", "auto_publish_platforms", "auto_dub_p2",
    "dubbing", "publish", "auto_publish_dubbing_job_id"}

def call(port, task, auth=True):
    assert str(UUID(task))==task
    headers={"x-videoroll-v2-internal-token":fixture.token} if auth else {}
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=20)
    try:
        conn.request("POST",f"/api/v1/tasks/{task}/actions/subtitle_resume",body=b"ignored-non-json",headers=headers)
        response=conn.getresponse()
        assert response.getheader("Location") is None
        mime=response.getheader("Content-Type")
        raw=response.read(65537);assert len(raw)<=65536
        assert mime and mime.split(";",1)[0].lower()=="application/json"
        return response.status,json.loads(raw)
    finally:conn.close()

def put(root, task, key, kind, data, *, record=True):
    path = root / key
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    sha = hashlib.sha256(data).hexdigest()
    if record:
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
            f" VALUES(gen_random_uuid(),'{task}',{lit(kind)},{lit(key)},'{sha}',{len(data)})")
    return {"key": key, "sha256": sha}

def checkpoint(root, task, *, final=True, corrupt=False):
    raw = put(root, task, f"raw/{task}/fixture.mp4", "video_raw", b"synthetic raw bytes")
    src = b'[{"start":0.0,"end":1.0,"text":"fixture source"}]'
    dst = b'[{"start":0.0,"end":1.0,"text":"fixture translated"}]'
    source = put(root, task, f"sub/{task}/segments_{hashlib.sha256(src).hexdigest()[:16]}_0123456789ab.json",
                 "segments_json", src)
    final_asset = put(root, task, f"sub/{task}/subtitle_segments_{hashlib.sha256(dst).hexdigest()[:16]}_0123456789ab.json",
                      "segments_json", dst, record=False) if final else None
    job = str(uuid4())
    request = {"input": {"key": raw["key"]}, "artifacts": {"source_segments_key": source["key"]},
               "translate": {"enabled": True}}
    if final_asset:
        request["artifacts"]["final_subtitle_segments_key"] = final_asset["key"]
    sql(f"INSERT INTO subtitle_jobs(id,task_id,status,request_json)"
        f" VALUES('{job}','{task}','failed',{lit(json.dumps(request))}::jsonb)")
    if corrupt:
        (root / raw["key"]).write_bytes(b"changed synthetic raw bytes")
    return {"original_job": job, "video": raw, "source": source,
            "final_segments": final_asset, "original_translated": True}

def assert_admitted(task, before, result, config):
    assert result[0] == 200 and result[1]["status"] == "pending", result
    after = snapshot(task)
    gen = len(before["flows"]) + 1
    assert after["flows"] == before["flows"] + [[gen,"running","subtitle",config]], after
    assert after["jobs"] == before["jobs"] + [[gen,"subtitle","pending",0,5,{},True]], after
    assert after["events"] == before["events"] + [["workflow.restarted_from_stage",{"generation":gen,"stage":"subtitle"},True]]
    assert after["task"] == ["downloaded",None,None,"rust"]
    assert after["assets"] == before["assets"]
    assert sql(f"SELECT id FROM vr2_jobs WHERE task_id='{task}' AND generation={gen}") == result[1]["job_id"]
    return after

def reject(port, task, code, detail=None, auth=True):
    before = snapshot(task);full=physical(task)
    result = call(port, task, auth)
    assert result[0] == code, (task,result,code)
    if detail is not None:
        assert result[1] == {"detail":detail}, result
    assert snapshot(task) == before and physical(task)==full

def main():
    global fixture
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):
        p.add_argument("--"+lang,type=Path,required=True);p.add_argument("--"+lang+"-sha256",required=True)
    args=p.parse_args();assert __debug__
    bins=[args.rust.resolve(),args.c.resolve()]
    def hashes():
        for binary,digest in zip(bins,(args.rust_sha256,args.c_sha256)):
            assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",digest)
            with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==digest
    hashes()
    assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    root=Path(tempfile.mkdtemp(prefix="vr-b76-resume-",dir="/tmp"))
    owned=root.stat();clean=False
    env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
    instances=[];launch_uncertain=False;cases=0
    try:
        namespace_check(env,args.parent_netns)
        fixture=OwnedPG(root,env)
        try:
            fixture.init()
            for engine,binary in zip(("rust","c"),bins):
                launch_uncertain=True
                instances.append(start(binary,engine,False,fixture))
                launch_uncertain=False
            rp,cp=[i[2] for i in instances]
            paths=[i[3].parent for i in instances]
            for cfg in ({}, {**CONFIG,"dubbing":{"enabled":True},"publish":{"fixture":True},
                              "selective_retranslate":{"old":True},"retained":9}, ["old"], "legacy", False, None):
                results = []
                for port in (rp,cp):
                    t,_ = seed(flows=(("failed","render","failed",cfg),))
                    before = snapshot(t);full_before=physical(t)
                    expected = ({k:v for k,v in cfg.items() if k not in REMOVED}|CHANGES) if isinstance(cfg,dict) else cfg
                    result = call(port,t)
                    after = assert_admitted(t,before,result,expected);full_after=physical(t)
                    for key in ("assets","publish","legacy","pins","objects","workdirs","outbox"):
                        assert full_after[key]==full_before[key],key
                    if isinstance(cfg,dict):
                        assert call(port,t) == result
                        assert snapshot(t) == after and physical(t)==full_after
                    else:
                        reject(port,t,409,"conflict: same stage already running with different settings; cannot mutate an active generation")
                    results.append((after,norm(t,full_after)))
                assert results[0] == results[1]
                cases += 1
            for final in (False,True):
                pair=[]
                for port,storage in zip((rp,cp),paths):
                    cfg={**CONFIG,"dubbing":{"enabled":True},"publish":{"fixture":True},
                         "selective_retranslate":{"old":True},"auto_dub_p2":True,
                         "auto_publish_dubbing_job_id":"old","retained":9}
                    t,_=seed(assets=(),flows=(("failed","render","failed",cfg),))
                    plan=checkpoint(storage,t,final=final)
                    before=snapshot(t);full_before=physical(t)
                    expected={k:v for k,v in cfg.items() if k not in PLAN_REMOVED}|CHANGES|{
                        "auto_dub_p2":False,"standalone_subtitle_runtime_profile":False,"subtitle_resume_plan":plan}
                    result=call(port,t)
                    after=assert_admitted(t,before,result,expected);full_after=physical(t)
                    for key in ("assets","publish","legacy","pins","objects","workdirs","outbox"):
                        assert full_after[key]==full_before[key],key
                    pair.append(norm(t,full_after))
                    assert call(port,t)==result and snapshot(t)==after and physical(t)==full_after
                    (storage/plan["video"]["key"]).write_bytes(b"changed")
                    reject(port,t,409,"conflict: resume asset differs from original recorded digest or size")
                assert pair[0]==pair[1],"plan physical ledger mismatch"
                cases+=1
            # Historical checkpoint is evaluated before ownership/status/fences.
            for port,storage in zip((rp,cp),paths):
                t,_=seed(state="published",assets=(),receipt=("draft",None))
                checkpoint(storage,t,corrupt=True)
                reject(port,t,409,"conflict: resume asset differs from original recorded digest or size")
            cases+=1
            for opts,code,detail in (
                ({"owner":"python"},404,"resource not found: V2 task not found"),
                ({"owner":"python","flows":(("failed","download","failed",{}),)},404,"resource not found: V2-owned task not found"),
                ({"state":"published"},409,"conflict: task status PUBLISHED forbids stage restart"),
                ({"state":"publishing"},409,"conflict: task status PUBLISHING forbids stage restart"),
                ({"state":"canceled"},409,"conflict: task status CANCELED forbids stage restart"),
                ({"assets":()},409,"conflict: stage subtitle requires an existing V2 video_raw asset"),
                ({"flows":(("paused","subtitle","pending",CHANGES),)},409,"conflict: another workflow is active or paused; stop or resume it before restarting"),
                ({"flows":(("running","download","running",CHANGES),)},409,"conflict: another workflow is active or paused; stop or resume it before restarting"),
                ({"flows":(("unknown","subtitle","failed",CHANGES),)},409,"conflict: uncertain external workflow must be reconciled first"),
                ({"flows":(("running","subtitle","pending",{}),)},409,"conflict: same stage already running with different settings; cannot mutate an active generation"),
                ({"receipt":("draft",None)},409,"conflict: a queued, successful or uncertain publication blocks restart; verify external outcome first"),
                ({"receipt":("failed","id")},409,"conflict: a queued, successful or uncertain publication blocks restart; verify external outcome first"),
                ({"receipt":("failed",None),"cutover":True},409,"conflict: a queued, successful or uncertain publication blocks restart; verify external outcome first"),
                ({"flows":(("failed","publish","pending",{}),)},409,"conflict: a queued, successful or uncertain publication blocks restart; verify external outcome first"),
                ({"flows":(("running","subtitle",None,CHANGES),),"assets":()},502,"upstream temporarily unavailable"),
            ):
                for port in (rp,cp):
                    t,_=seed(**opts);reject(port,t,code,detail)
                cases+=1
            # Return any actual stage receipt; there is no raw asset requirement
            # for an identically configured active stage.
            for state in ("pending","awaiting","running","succeeded","failed","unknown","canceled"):
                for port in (rp,cp):
                    t,old=seed(assets=(),flows=(("running","subtitle",state,CHANGES),))
                    before=snapshot(t);full=physical(t)
                    assert call(port,t)==(200,{"job_id":old[0][1],"status":state})
                    assert snapshot(t)==before and physical(t)==full
                cases+=1
            for engine,port,storage in zip(("rust","c"),(rp,cp),paths):
                t,_=seed()
                reject(port,t,401,"not authorized",auth=False)
                assert call(port,str(uuid4()))==(404,{"detail":"resource not found: V2 task not found"})
                sql(f"UPDATE tasks SET created_at='infinity' WHERE id='{t}'")
                before=physical(t)
                if engine=="rust":
                    try:call(port,t)
                    except http.client.RemoteDisconnected:pass
                    else:raise AssertionError("expected original Chrono disconnect")
                    with (storage/"server.log").open("rb") as fd:
                        fd.seek(max(0,(storage/"server.log").stat().st_size-65536))
                        tail=fd.read(65536)
                    assert b"NaiveDateTime + TimeDelta" in tail and b"overflowed" in tail
                else:assert call(port,t)==(500,{"detail":"internal server error"})
                assert before==physical(t) and request(port,"/health")[0]==200
            cases+=1
            for routes in ([rp]*6,[cp]*6,[rp,cp,rp,cp,rp,cp]):
                t,_=seed();before=physical(t)
                with ThreadPoolExecutor(max_workers=6) as pool:
                    receipts=list(pool.map(lambda port:call(port,t),routes))
                assert all(x==receipts[0] and x[0]==200 for x in receipts)
                after=physical(t)
                assert len(after["jobs"])==len(after["flows"])==len(after["events"])==1
                for key in ("assets","publish","legacy","pins","objects","workdirs","outbox"):assert before[key]==after[key],key
                norm(t,after)
            cases+=3
            for port in (rp,cp):
                t,_=seed();before=snapshot(t);full=physical(t)
                sql(f"""CREATE FUNCTION fail_resume_event() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.kind='workflow.restarted_from_stage' AND EXISTS(SELECT 1 FROM vr2_workflows
                    WHERE id=NEW.workflow_id AND task_id='{t}') THEN RAISE EXCEPTION 'fixture failure'; END IF;
                    RETURN NEW; END $$; CREATE TRIGGER fail_resume_event BEFORE INSERT ON workflow_events
                    FOR EACH ROW EXECUTE FUNCTION fail_resume_event()""")
                try:
                    assert call(port,t)[0]==500
                    assert snapshot(t)==before and physical(t)==full
                finally:
                    sql("DROP TRIGGER fail_resume_event ON workflow_events; DROP FUNCTION fail_resume_event()")
                t,_=seed();before=snapshot(t);full=physical(t)
                sql(f"""CREATE FUNCTION suppress_resume_job() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.task_id='{t}' AND NEW.stage='subtitle' AND NEW.runtime_engine='rust-v2'
                    THEN RETURN NULL; END IF; RETURN NEW; END $$;
                    CREATE TRIGGER suppress_resume_job BEFORE INSERT ON operation_inbox
                    FOR EACH ROW EXECUTE FUNCTION suppress_resume_job()""")
                try:
                    assert call(port,t)==(502,{"detail":"upstream temporarily unavailable"})
                    after=snapshot(t)
                    assert after["jobs"]==before["jobs"]
                    assert after["flows"]==before["flows"]+[[1,"running","subtitle",CHANGES]]
                    assert after["task"]==["downloaded",None,None,"rust"]
                    assert len(after["events"])==len(before["events"])+1
                    after_full=physical(t);norm(t,after_full)
                    for key in ("jobs","assets","publish","legacy","pins","objects","workdirs","outbox"):assert full[key]==after_full[key],key
                finally:
                    sql("DROP TRIGGER suppress_resume_job ON operation_inbox; DROP FUNCTION suppress_resume_job()")
            cases+=2
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print(f"PASS {cases} resume case families; paired HTTP/ledger, concurrent replay, rollback, suppressed receipt, zero stage claims",flush=True)
        finally:
            failures=[]
            for instance in reversed(instances):
                try:stop(instance,fixture)
                except BaseException as exc:failures.append(exc)
            try:fixture.close()
            except BaseException as exc:failures.append(exc)
            try:hashes()
            except BaseException as exc:failures.append(exc)
            if failures:raise failures[0]
            assert not launch_uncertain
            clean=True
    finally:
        current=root.lstat()
        if clean and (current.st_dev,current.st_ino)==(owned.st_dev,owned.st_ino):
            shutil.rmtree(root);assert not root.exists()
            print("PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
        else:print("HOLD fixture root retained for cleanup review",root,flush=True)

if __name__=="__main__":main()
