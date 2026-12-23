#!/usr/bin/env python3
"""Original/C existing-task auto-start admission; actual isolated API only."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4
import source_recovery_differential as f
from download_ordinary_claim_differential import sql,lit

def call(port,task,body=None,auth=True):
    # Original handler has only Path/State, so no JSON body is required.
    headers={}
    if auth:headers["x-videoroll-v2-internal-token"]=f.TOKEN
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{task}/actions/auto_youtube_start",
                data=body,method="POST",headers=headers)
    try:r=urlopen(req,timeout=30)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        try:value=json.loads(raw)
        except ValueError:value=raw.decode(errors="replace")
        return r.status,value

def seed(*,state="created",source="youtube",owner="rust",url=True,stopped=False,flows=(),blocker=None):
    t=str(uuid4());url_sql=lit("not-revalidated-source") if url else "NULL"
    sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,"
        f" runtime_origin,origin_kind,created_by,source_proof_url,error_code,error_message,stopped_status)"
        f" VALUES('{t}',{lit(source)},{url_sql},'authorized',{lit(state)},{lit(owner)},'youtube_manual','source_scan',"
        f" 'before','https://example.invalid/proof','old-code','old-error',{'NULL' if not stopped else lit('created')})")
    old=[]
    for gen,flowstate in enumerate(flows,1):
        w=str(uuid4());old.append(w)
        sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
            f" VALUES('{w}','{t}',{gen},{lit(flowstate)},'subtitle','{{\"old\":true}}')")
    if blocker=="subtitle":sql(f"INSERT INTO subtitle_jobs(id,task_id,status,request_json) VALUES(gen_random_uuid(),'{t}','running','{{}}')")
    elif blocker=="operation":sql(f"INSERT INTO operation_inbox(id,task_id,status,runtime_engine,operation_key,request_json) VALUES(gen_random_uuid(),'{t}','processing','python','fixture:{t}','{{}}')")
    elif blocker=="pending-unused-download":sql(f"INSERT INTO operation_inbox(id,task_id,status,runtime_engine,operation_key,request_json,attempt_count) VALUES(gen_random_uuid(),'{t}','pending','python','youtube-download:{t}','{{\"task_id\":\"{t}\"}}',0)")
    elif blocker in ("draft","published","unknown","failed-receipt","failed-cutover","failed-no-receipt"):
        status=blocker if not blocker.startswith("failed") else "failed"
        receipt=lit("fixture-external") if blocker=="failed-receipt" else "NULL"
        sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,external_id,meta_json) VALUES(gen_random_uuid(),'{t}','bilibili',{lit(status)},{receipt},'{{}}')")
        if blocker=="failed-cutover":sql(f"INSERT INTO operation_inbox(id,task_id,status,runtime_engine,operation_key) VALUES(gen_random_uuid(),'{t}','completed','rust-task-cutover','fixture:{t}')")
    elif blocker=="batch":sql(f"INSERT INTO publish_batches(id,task_id,state,expected_targets) VALUES(gen_random_uuid(),'{t}','active','[{{\"platform\":\"bilibili\"}}]')")
    elif blocker=="outbox":sql(f"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status) VALUES(gen_random_uuid(),'fixture','task','{t}','fixture','{{}}','fixture:{t}','pending')")
    return t,old

def snapshot(t):
    return json.loads(sql(f"""SELECT jsonb_build_object(
        'task',(SELECT jsonb_build_array(status,source_type,source_url,source_proof_url,error_code,error_message,
          runtime_origin,origin_kind,created_by='before',coalesce(origin_run_id~'^[a-f0-9]{{32}}$',false),
          coalesce(created_by='youtube_task_restart;auto_publish=;run_id='||origin_run_id,false),stopped_status)
          FROM tasks WHERE id='{t}'),
        'flows',(SELECT coalesce(jsonb_agg(jsonb_build_array(generation,state,current_stage,configuration) ORDER BY generation),'[]')
          FROM vr2_workflows WHERE task_id='{t}'),
        'jobs',(SELECT coalesce(jsonb_agg(jsonb_build_array(generation,stage,status,attempt_count,max_attempts,
          request_json,operation_key='vr2:'||workflow_id::text||':download:'||generation::text) ORDER BY generation),'[]')
          FROM operation_inbox WHERE task_id='{t}' AND runtime_engine='rust-v2'),
        'events',(SELECT coalesce(jsonb_agg(jsonb_build_array(e.kind,e.details,e.job_id IS NULL) ORDER BY w.generation),'[]')
          FROM workflow_events e JOIN vr2_workflows w ON w.id=e.workflow_id WHERE w.task_id='{t}'))"""))

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-auto-start-") as tmp:
        root=Path(tmp);rroot=root/"r";croot=root/"c";rroot.mkdir();croot.mkdir()
        rust=f.start(f.RUST,rroot,db);c=None
        try:
            c=f.start(f.C,croot,db);rp=rust[2];cp=c[2]
            # New flow only when no current active/unknown, failed task resets
            # error, historical terminal gen retained, original proof unchanged.
            for opts in ({},{"state":"failed","flows":("failed","succeeded")},
                         {"state":"downloaded"},{"blocker":"pending-unused-download"},
                         {"blocker":"failed-no-receipt"}):
                states=[]
                for port in (rp,cp):
                    t,old=seed(**opts)
                    before=snapshot(t)
                    code,body=call(port,t)
                    assert code==200 and body["task_id"]==t and body["pipeline_job_id"] not in old,(opts,port,code,body)
                    assert set(body)=={"task_id","pipeline_job_id"}
                    after=snapshot(t);states.append(after);gen=len(old)+1
                    assert after["flows"]==before["flows"]+[[gen,"running","download",{"legacy_auto_runtime_profile":True}]]
                    assert after["jobs"]==[[gen,"download","pending",0,4,{},True]]
                    assert after["events"]==[["workflow.started",{"generation":gen},True]]
                    assert after["task"][2:4]==before["task"][2:4]
                    assert after["task"][6:11]==["youtube_auto","youtube_task_restart",False,True,True]
                    assert after["task"][0:1]+after["task"][4:6]==(
                        ["created",None,None] if opts.get("state")=="failed" else before["task"][0:1]+before["task"][4:6])
                    assert call(port,t,body=b"not JSON")== (200,body)
                    assert snapshot(t)==after
                assert states[0]==states[1],opts
            print("PASS new generation, exact provenance/error reset, proof preserved, repeated body ignored",flush=True)
            for opts in ({"flows":("running",)},{"flows":("paused",),"stopped":True},
                         {"flows":("running",),"blocker":"subtitle"}):
                for port in (rp,cp):
                    t,old=seed(**opts);before=snapshot(t)
                    assert call(port,t)==(200,{"task_id":t,"pipeline_job_id":old[-1]})
                    assert snapshot(t)==before
            # Refusal precedence must match, including preexisting flow and
            # publish fence before idempotent active/paused lookup.
            errors=[({"source":"local"},409,"only owned YouTube tasks can be auto-started"),
                    ({"owner":"python"},404,"V2 task not found"),
                    ({"owner":"python","flows":("failed",)},404,"V2-managed task not found"),
                    ({"state":"canceled"},409,"task status CANCELED forbids a new workflow"),
                    ({"state":"publishing"},409,"task status PUBLISHING forbids a new workflow"),
                    ({"state":"published"},409,"task status PUBLISHED forbids a new workflow"),
                    ({"flows":("unknown",)},409,"previous pipeline contains an uncertain publish; reconcile it before restarting"),
                    ({"url":False},409,"automatic restart needs an unstopped YouTube source"),
                    ({"stopped":True},409,"automatic restart needs an unstopped YouTube source")]
            for blocker in ("subtitle","operation","batch","outbox"):
                errors.append(({"blocker":blocker},409,"historical or active work must be settled before automatic restart"))
            for blocker in ("draft","published","unknown","failed-receipt","failed-cutover"):
                errors.append(({"blocker":blocker,"flows":("running",)},409,
                               "historical publication exists; use explicit reconciled publication controls"))
            for opts,status,message in errors:
                prefix="resource not found: " if status==404 else "conflict: "
                for port in (rp,cp):
                    t,old=seed(**opts);before=snapshot(t)
                    assert call(port,t)==(status,{"detail":prefix+message}),(opts,port,call(port,t))
                    assert snapshot(t)==before,(opts,port)
            missing=str(uuid4())
            assert call(rp,missing)==call(cp,missing)==(404,{"detail":"resource not found: V2 task not found"})
            assert call(rp,"bad-id")==call(cp,"bad-id")
            for port in (rp,cp):
                t,_=seed();before=snapshot(t)
                assert call(port,t,auth=False)==(401,{"detail":"not authorized"})
                assert snapshot(t)==before
            print("PASS existing running/paused idempotence, historical ownership and irreversible publication fences, malformed/auth",flush=True)
            t,_=seed()
            with ThreadPoolExecutor(max_workers=6) as pool:
                responses=list(pool.map(lambda port:call(port,t),[rp,cp,rp,cp,rp,cp]))
            assert len({x[1]["pipeline_job_id"] for x in responses})==1 and all(x[0]==200 for x in responses)
            assert len(snapshot(t)["flows"])==1 and len(snapshot(t)["jobs"])==1
            # Whole transaction rollback on event failure; existing proof and
            # status/origin cannot be partially rewritten.
            for port in (rp,cp):
                t,_=seed(state="failed",flows=("failed",));before=snapshot(t)
                sql(f"""CREATE FUNCTION fail_auto_start() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.kind='workflow.started' AND EXISTS(SELECT 1 FROM vr2_workflows
                    WHERE id=NEW.workflow_id AND task_id='{t}') THEN RAISE EXCEPTION 'fixture event failure'; END IF;
                    RETURN NEW; END $$; CREATE TRIGGER fail_auto_start BEFORE INSERT ON workflow_events
                    FOR EACH ROW EXECUTE FUNCTION fail_auto_start()""")
                assert call(port,t)[0]==500
                assert snapshot(t)==before
                sql("DROP TRIGGER fail_auto_start ON workflow_events; DROP FUNCTION fail_auto_start()")
            assert sql("SELECT count(*) FROM assets")=="0"
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print("PASS concurrent Rust/C task lock, complete rollback and no Worker/media claim",flush=True)
        finally:
            if c:f.stop(c)
            f.stop(rust)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
