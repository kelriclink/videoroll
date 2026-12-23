#!/usr/bin/env python3
"""Native dubbing control, ordinary DB-only pause/cancel; risky cancel partial."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4
import source_recovery_differential as f
from download_ordinary_claim_differential import sql,lit,seed

LIVE="'2099-01-01T00:00:00Z'"
EXPIRED="'2000-01-01T00:00:00Z'"

def call(port,t,j,action="pause",raw_query=None,auth=True):
    headers={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    query=raw_query if raw_query is not None else "?action="+action
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/dubbing_jobs/{j}/control"+query,
                data=b"ignored",headers=headers,method="POST")
    try:r=urlopen(req,timeout=30)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        try:body=json.loads(raw)
        except ValueError:body=raw.decode(errors="replace")
        return r.status,body

def fixture(*,job_state="awaiting",workflow_state="running",stage="dubbing",workflow_stage="dubbing",
            task_state="rendered",owner="rust",remote=True,batch=False,risky=False,mirror="running"):
    t,w,j=seed(source="local",state=job_state,until=LIVE,attempts=2,max_attempts=5,stage=stage,
        workflow_stage=workflow_stage,workflow_state=workflow_state,task_state=task_state,owner=owner)
    sql(f"UPDATE tasks SET stopped_status='created',error_code='old-code',error_message='old-error' WHERE id='{t}'")
    sql(f"UPDATE operation_inbox SET lease_owner='old-owner',heartbeat_at=now(),last_error='old-error' WHERE id='{j}'")
    # matching legacy UI projection, active sibling subtitle job
    sub=str(uuid4())
    sql(f"INSERT INTO vr2_jobs(id,task_id,workflow_id,stage,state,generation,operation_key,lease_token,lease_until)"
        f" VALUES('{sub}','{t}','{w}','subtitle',{lit(mirror)},1,'sub:{sub}',gen_random_uuid(),{LIVE})")
    sql(f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at)"
        f" VALUES('{sub}','{t}',{lit(mirror)},'sub:{sub}','old',{LIVE},now())")
    if remote:
        if stage=="dubbing":
            e=str(uuid4())
            sql(f"INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,state,mode,lease_until,fence_token)"
                f" VALUES('{e}','{j}','{t}','{w}','uploading','dub_burn_in',{LIVE},'fixture-fence')")
            sql(f"UPDATE vr2_jobs SET external_ticket='{e}' WHERE id='{j}'")
        if stage!="render":
            # Remote sibling with expired lease but *wrong* ticket: do not
            # change it in either control direction.
            rr,ee=str(uuid4()),str(uuid4())
            sql(f"INSERT INTO vr2_jobs(id,task_id,workflow_id,stage,state,generation,operation_key,external_ticket)"
                f" VALUES('{rr}','{t}','{w}','render','awaiting',1,'render:{rr}','wrong-ticket')")
            sql(f"INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,state,lease_until,fence_token)"
                f" VALUES('{ee}','{rr}','{t}','{w}','running',{EXPIRED},'fixture-other')")
    if batch or risky:
        p=str(uuid4())
        sql(f"INSERT INTO vr2_jobs(id,task_id,workflow_id,stage,state,generation,operation_key,external_ticket,lease_token,lease_until)"
            f" VALUES('{p}','{t}','{w}','publish',{'\'awaiting\'' if batch else '\'running\''},1,'publish:{p}',"
            f"{lit('native-batch:fixture') if batch else 'NULL'},gen_random_uuid(),{LIVE})")
    return t,w,j

def snapshot(item):
    t,w,j=item
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT jsonb_build_array(status,stopped_status,error_code,error_message,runtime_owner) FROM tasks WHERE id='{t}'),
      'flow',(SELECT jsonb_build_array(state,current_stage,generation,configuration) FROM vr2_workflows WHERE id='{w}'),
      'jobs',(SELECT coalesce(jsonb_object_agg(j.stage,jsonb_build_array(j.state,j.attempts,j.lease_token IS NOT NULL,j.lease_until,
       i.lease_owner,i.heartbeat_at IS NOT NULL,j.last_error,j.finished_at IS NOT NULL,
       j.external_ticket IS NOT NULL)), '{{}}') FROM vr2_jobs j JOIN operation_inbox i ON i.id=j.id WHERE j.workflow_id='{w}'),
      'mirror',(SELECT jsonb_build_array(status,lease_owner,lease_until,heartbeat_at IS NOT NULL,error_message)
         FROM subtitle_jobs WHERE task_id='{t}'),
      'executions',(SELECT coalesce(jsonb_object_agg(j.stage,jsonb_build_array(e.state,e.lease_until,e.fence_token,e.error_message,
         e.finished_at IS NOT NULL,e.progress)), '{{}}') FROM render_executions e JOIN vr2_jobs j ON j.id=e.job_id WHERE e.workflow_id='{w}'),
      'events',(SELECT coalesce(jsonb_agg(jsonb_build_array(kind,details,job_id IS NULL) ORDER BY created_at),'[]')
        FROM workflow_events WHERE workflow_id='{w}'))"""))

def check_transition(before,after,action,*,owner="rust",job_state="awaiting",task_state="rendered",mirror="running"):
    pause=action=="pause"
    want=dict(before);want["flow"]=before["flow"].copy();want["flow"][0]="paused" if pause else "canceled"
    want["jobs"]={k:v.copy() for k,v in before["jobs"].items()}
    if not pause:
        want["task"]=before["task"].copy()
        if task_state!="published":want["task"][0]="canceled";want["task"][1]=None
        for v in want["jobs"].values():
            if v[0] in ("pending","running","awaiting"):
                v[0]="canceled";v[2]=False;v[3]=None
    want["mirror"]=before["mirror"].copy()
    if mirror=="running" or (not pause and mirror=="queued"):
        want["mirror"][0]="queued" if pause else "failed"
        want["mirror"][1]=None;want["mirror"][2]=None
        if not pause:want["mirror"][4]="workflow canceled"
    want["executions"]={k:v.copy() for k,v in before["executions"].items()}
    if "dubbing" in want["executions"] and job_state=="awaiting" and owner=="rust":
        e=want["executions"]["dubbing"]
        e[0]="paused" if pause else "canceled";e[3]="workflow paused" if pause else "workflow canceled";e[4]=not pause
    want["events"]=[["workflow.paused" if pause else "workflow.canceled",{},True]]
    assert after==want,(action,after,want)

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-dub-control-") as tmp:
        root=Path(tmp);a=root/"r";b=root/"c";a.mkdir();b.mkdir()
        rust=f.start(f.RUST,a,db);c=None
        try:
            c=f.start(f.C,b,db);rp,cp=rust[2],c[2]
            for action in ("pause","cancel"):
                for opts in ({},{"job_state":"pending"},{"job_state":"running","mirror":"queued"},
                             {"task_state":"published"},{"owner":"python"},{"remote":False}):
                    states=[]
                    for port in (rp,cp):
                        x=fixture(**opts);before=snapshot(x)
                        result=call(port,x[0],x[2],action)
                        assert result==(200,{"job_id":x[2],"status":"paused" if action=="pause" else "canceled"}),(action,opts,result)
                        after=snapshot(x);states.append(after)
                        check_transition(before,after,action,**{k:v for k,v in opts.items() if k!="remote"})
                        assert call(port,x[0],x[2],action)==(409,{"detail":"conflict: YouDub stage is not currently controllable"})
                        assert snapshot(x)==after
                    assert states[0]==states[1]
            print("PASS exact workflow-only pause/cancel, native lease/fence/mirror/task/event, repeat refusal",flush=True)
            for opts,expected in (
                ({"workflow_state":"paused"},(409,{"detail":"conflict: YouDub stage is not currently controllable"})),
                ({"workflow_state":"failed"},(409,{"detail":"conflict: YouDub stage is not currently controllable"})),
                ({"workflow_stage":"render"},(409,{"detail":"conflict: YouDub stage is not currently controllable"})),
                ({"job_state":"failed"},(409,{"detail":"conflict: YouDub stage is not currently controllable"})),
                ({"stage":"download","remote":False},(404,{"detail":"resource not found: V2 dubbing job missing"})),
                ({"batch":True},(409,{"detail":"conflict: native batch publication already admitted; verify individual target receipts"}))):
                for port in (rp,cp):
                    x=fixture(**opts);before=snapshot(x)
                    for action in ("pause","cancel"):assert call(port,x[0],x[2],action)==expected,(opts,port,action)
                    assert snapshot(x)==before
            # Pause with risky sibling external publish still preserves that
            # receipt exactly; only cancel's special mark_uncertain is absent.
            for port in (rp,cp):
                x=fixture(risky=True);before=snapshot(x)
                assert call(port,x[0],x[2],"pause")[0]==200
                check_transition(before,snapshot(x),"pause")
            x=fixture(risky=True);before=snapshot(x)
            assert call(cp,x[0],x[2],"cancel")==(
                409,{"detail":"conflict: external publication outcome requires reconciliation before dubbing cancellation"})
            assert snapshot(x)==before
            assert sql("SELECT count(*) FROM publish_jobs")=="0"
            x=fixture();before=snapshot(x)
            for port in (rp,cp):
                assert call(port,x[0],x[2],auth=False)==(401,{"detail":"not authorized"})
                assert call(port,x[0],str(uuid4()))==(404,{"detail":"resource not found: V2 dubbing job missing"})
                assert call(port,x[0],x[2],"bad")==(400,{"detail":"invalid input: YouDub control action must be pause or cancel"})
            for query in ("","?action=pause&action=cancel"):
                assert call(rp,x[0],x[2],raw_query=query)==call(cp,x[0],x[2],raw_query=query)
            for t,j in (("bad-id",x[2]),(x[0],"bad-id")):
                rr,cc=call(rp,t,j),call(cp,t,j);assert rr==cc and rr[0]==400,(rr,cc)
            assert snapshot(x)==before
            print("PASS original refusal precedence and native-batch fence, C-only risky cancellation rollback, auth/query/path",flush=True)
            # Original two concurrent cancels serialize on Task. Exactly
            # one transition succeeds; the loser rechecks state or preflight.
            x=fixture()
            with ThreadPoolExecutor(max_workers=4) as pool:results=list(pool.map(lambda p:call(p,x[0],x[2],"cancel"),[rp,cp,rp,cp]))
            assert sorted(z[0] for z in results)==[200,409,409,409],results
            assert snapshot(x)["events"]==[["workflow.canceled",{},True]]
            for port in (rp,cp):
                x=fixture();before=snapshot(x)
                sql(f"""CREATE FUNCTION fail_dub_control() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.kind='workflow.canceled' AND NEW.workflow_id='{x[1]}'
                    THEN RAISE EXCEPTION 'fixture failure'; END IF; RETURN NEW; END $$;
                    CREATE TRIGGER fail_dub_control BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fail_dub_control()""")
                assert call(port,x[0],x[2],"cancel")[0]==500
                assert snapshot(x)==before
                sql("DROP TRIGGER fail_dub_control ON workflow_events; DROP FUNCTION fail_dub_control()")
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            assert sql("SELECT count(*) FROM assets")=="0"
            print("PASS mixed Rust/C concurrent cancellation once and trigger atomic rollback; no model/Worker/media/publish",flush=True)
        finally:
            if c:f.stop(c)
            f.stop(rust)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
