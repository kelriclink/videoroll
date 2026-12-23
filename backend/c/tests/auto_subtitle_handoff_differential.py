#!/usr/bin/env python3
"""V1 auto subtitle handoff: actual Rust/C API admission, no media execution."""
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

def call(port,t,auth=True):
    headers={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/actions/auto_subtitle_handoff",
                data=b"ignored-non-json",headers=headers,method="POST")
    try:r=urlopen(req,timeout=30)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        try:body=json.loads(raw)
        except ValueError:body=raw.decode(errors="replace")
        return r.status,body

CONFIG={"legacy_auto_runtime_profile":True,"auto_publish":True,"auto_publish_platforms":["bilibili"],
        "source_recovery":{"fixture":True},"manual_download_only":True,"manual_download_enqueued":True,
        "after_render_publish":{"fixture":True},"after_render_input":{"fixture":True},"subtitle_resume_plan":{"fixture":True},
        "p1_first":True,"parallel_echo":True,"parallel_youdub":True,"post_publish_p2":"fixture","post_publish_auto_append":True,
        "subtitle":{"fixture":"keep"},"render":{"fixture":"keep"}}
DROP={"source_recovery","manual_download_only","manual_download_enqueued","p1_first","parallel_echo",
      "parallel_youdub","post_publish_p2","post_publish_auto_append"}

def seed(*,state="failed",owner="rust",assets=("video_raw",),flows=(),receipt=None,cutover=False):
    t=str(uuid4())
    sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,error_code,error_message)"
        f" VALUES('{t}','local','authorized',{lit(state)},{lit(owner)},'before','before')")
    for kind in assets:
        # DB asset evidence only, no actual media path created or accessed.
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

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-subtitle-handoff-") as tmp:
        root=Path(tmp);rroot=root/"r";croot=root/"c";rroot.mkdir();croot.mkdir()
        rust=f.start(f.RUST,rroot,db);c=None
        try:
            c=f.start(f.C,croot,db);rp=rust[2];cp=c[2]
            # Exact inherited configuration removal by stage, including
            # legacy scalar/list/JSON null not coerced into objects.
            for stage,config in (("subtitle",None),("subtitle",CONFIG),("render",CONFIG),
                                 ("subtitle",["legacy"]),("render","legacy"),("subtitle",False)):
                states=[]
                for port in (rp,cp):
                    assets=("video_raw","subtitle_srt") if stage=="render" else ("video_raw",)
                    flows=(("failed","download","failed",config),) if config is not None else ()
                    t,old=seed(assets=assets,flows=flows);before=snapshot(t);gen=len(old)+1
                    result=call(port,t);code,body=result
                    assert code==200 and body["status"]=="queued" and body["job_kind"]==stage and body["detail"]=="native V2 stage handoff scheduled",(stage,config,port,result)
                    after=snapshot(t);states.append(after)
                    if config is None:newcfg={}
                    elif isinstance(config,dict):
                        drop=DROP|({"after_render_publish","after_render_input","subtitle_resume_plan"} if stage=="subtitle" else set())
                        newcfg={k:v for k,v in config.items() if k not in drop}
                    else:newcfg=config
                    assert after["flows"]==before["flows"]+[[gen,"running",stage,newcfg]],(after,newcfg)
                    assert after["jobs"]==before["jobs"]+[[gen,stage,"pending",0,5,{},True]]
                    assert after["task"]==["downloaded" if stage=="subtitle" else "subtitle_ready",None,None,"rust"]
                    assert after["events"]==[["workflow.restarted_from_stage",{"generation":gen,"stage":stage},True]]
                    assert after["assets"]==before["assets"]
                    again=call(port,t)
                    assert again==(200,{**body,"detail":"reused active V2 stage job"}),again
                    assert snapshot(t)==after
                assert states[0]==states[1]
            print("PASS subtitle/render stage selection and exact config inheritance/reset/ledger, no media access",flush=True)
            for opts,expected in (
                ({"state":"published","assets":()},(200,{"status":"complete","job_id":None,"job_kind":None,"detail":"task already published"})),
                ({"assets":("video_final",)},(200,{"status":"complete","job_id":None,"job_kind":None,"detail":"final video already exists"})),
                ({"state":"canceled","assets":("video_final",)},(409,{"detail":"conflict: task is stopped; resume it before continuing"})),
                ({"owner":"python"},(404,{"detail":"resource not found: V2 task not found"})),
                ({"owner":"python","flows":(("failed","download","failed",{}),)},(404,{"detail":"resource not found: V2-owned task not found"})),
                ({"state":"publishing"},(409,{"detail":"conflict: task status PUBLISHING forbids stage restart"})),
                ({"assets":()},(409,{"detail":"conflict: stage subtitle requires an existing V2 video_raw asset"})),
                ({"assets":("subtitle_srt",)},(409,{"detail":"conflict: stage render requires an existing V2 video_raw asset"})),
                ({"flows":(("paused","subtitle","pending",{}),)},(409,{"detail":"conflict: another workflow is active or paused; stop or resume it before restarting"})),
                ({"flows":(("running","download","running",{}),)},(409,{"detail":"conflict: another workflow is active or paused; stop or resume it before restarting"})),
                ({"flows":(("unknown","download","failed",{}),)},(409,{"detail":"conflict: uncertain external workflow must be reconciled first"})),
                ({"flows":(("running","subtitle",None,{}),)},(502,{"detail":"upstream temporarily unavailable"}))):
                for port in (rp,cp):
                    t,_=seed(**opts);before=snapshot(t)
                    got=call(port,t)
                    assert got==expected,(opts,port,got,expected)
                    assert snapshot(t)==before
            for opts in ({"receipt":("draft",None)},{"receipt":("failed","id")},
                         {"receipt":("failed",None),"cutover":True},
                         {"flows":(("failed","publish","pending",{}),)},
                         {"flows":(("succeeded","publish","succeeded",{}),)}):
                for port in (rp,cp):
                    t,_=seed(**opts);before=snapshot(t)
                    assert call(port,t)==(409,{"detail":"conflict: a queued, successful or uncertain publication blocks restart; verify external outcome first"})
                    assert snapshot(t)==before
            # Active fast path precedes restart guard, even if no raw and
            # owner is historical; no new work is admitted.
            for stage,state in (("subtitle","pending"),("subtitle","awaiting"),("render","running")):
                for port in (rp,cp):
                    t,old=seed(owner="python",assets=(),flows=(("running",stage,state,{}),),receipt=("unknown",None))
                    before=snapshot(t)
                    assert call(port,t)==(200,{"status":"queued" if state=="pending" else "running","job_kind":stage,
                                               "job_id":old[0][1],"detail":"reused active V2 stage job"})
                    assert snapshot(t)==before
            for port in (rp,cp):
                t,old=seed(assets=(),flows=(("running","subtitle","failed",{}),))
                before=snapshot(t)
                assert call(port,t)==(200,{"status":"failed","job_kind":"subtitle","job_id":old[0][1],"detail":"native V2 stage handoff scheduled"})
                assert snapshot(t)==before
            t,_=seed();before=snapshot(t)
            for port in (rp,cp):assert call(port,t,auth=False)==(401,{"detail":"not authorized"})
            assert snapshot(t)==before
            assert call(rp,"bad-id")==call(cp,"bad-id")
            print("PASS no-op completion/active reuse, ownership/publication/asset/status fences and same-stage result",flush=True)
            t,_=seed()
            with ThreadPoolExecutor(max_workers=6) as pool:responses=list(pool.map(lambda port:call(port,t),[rp,cp,rp,cp,rp,cp]))
            assert all(x[0]==200 for x in responses) and len({x[1]["job_id"] for x in responses})==1
            assert len(snapshot(t)["flows"])==1 and len(snapshot(t)["jobs"])==1
            for port in (rp,cp):
                t,_=seed();before=snapshot(t)
                sql(f"""CREATE FUNCTION fail_handoff() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.kind='workflow.restarted_from_stage' AND EXISTS(SELECT 1 FROM vr2_workflows
                    WHERE id=NEW.workflow_id AND task_id='{t}') THEN RAISE EXCEPTION 'fixture failure'; END IF;
                    RETURN NEW; END $$; CREATE TRIGGER fail_handoff BEFORE INSERT ON workflow_events
                    FOR EACH ROW EXECUTE FUNCTION fail_handoff()""")
                assert call(port,t)[0]==500
                assert snapshot(t)==before
                sql("DROP TRIGGER fail_handoff ON workflow_events; DROP FUNCTION fail_handoff()")
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print("PASS concurrent actual Rust/C one job, event fault complete rollback, zero stage claims",flush=True)
        finally:
            if c:f.stop(c)
            f.stop(rust)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
