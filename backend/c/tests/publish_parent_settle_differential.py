#!/usr/bin/env python3
"""Private actual Rust settle_auto_parent versus nonlinked C transaction helper.
No real publication, account, content, provider, model, HTTP or production DB.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile
from datetime import datetime, timezone
from uuid import UUID
from knowledge_canonical_get_differential import Fixture, namespace_check, PATH

TASK="10000000-0000-4000-8000-000000000001"
FLOW="10000000-0000-4000-8000-000000000002"
JOB="10000000-0000-4000-8000-000000000003"
BATCH="10000000-0000-4000-8000-000000000004"
OTHER="10000000-0000-4000-8000-000000000005"
STAMP="2026-01-01T00:00:00Z"
TICKET="native-batch:"+BATCH
ERROR="native batch contains failed or unverified target receipts"
PARENT={"workflow_id":FLOW,"job_id":JOB,"generation":1}
TABLES=("tasks","pipeline_runs","operation_inbox","workflow_events","publish_batches","publish_jobs","outbox_events")

def lit(v):
    return "NULL" if v is None else "'"+str(v).replace("'","''")+"'"
def js(v):
    return lit(json.dumps(v,separators=(",",":")))+"::jsonb"
def snapshot(f):
    sql="SELECT jsonb_build_object("+",".join("'"+t+"',COALESCE((SELECT jsonb_agg(to_jsonb(r) ORDER BY id) FROM "+t+" r),'[]'::jsonb)" for t in TABLES)+")"
    return json.loads(f.sql(sql))
def seed(f,request,*,flow_state="running",job_state="awaiting",stage="publish",ticket=TICKET,job_generation=1):
    f.sql(f"""
    DELETE FROM workflow_events WHERE workflow_id='{FLOW}';
    DELETE FROM operation_inbox WHERE id='{JOB}';
    DELETE FROM pipeline_runs WHERE id='{FLOW}';
    DELETE FROM publish_batches WHERE id='{BATCH}';
    DELETE FROM tasks WHERE id='{TASK}';
    INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,created_at,updated_at)
        VALUES('{TASK}','local','own','publishing','rust','{STAMP}','{STAMP}');
    INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration,last_error,created_at,updated_at)
        VALUES('{FLOW}','{TASK}',1,{lit(flow_state)},'publish','{{"fixture":true}}','old-flow','{STAMP}','{STAMP}');
    INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload,result,
        external_ticket,last_error,attempts,max_attempts,available_at,created_at,updated_at)
        VALUES('{JOB}','{FLOW}','{TASK}',{lit(stage)},{job_generation},'fixture:{JOB}',{lit(job_state)},
        '{{"fixture":true}}','{{"old":true}}',{lit(ticket)},'old-job',1,3,'{STAMP}','{STAMP}','{STAMP}');
    INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,created_at,updated_at)
        VALUES('{BATCH}','{TASK}','active','[]',{js(request)},'{STAMP}','{STAMP}');
    """)
def check_trace(path,argv,f):
    lines=[line for file in path.parent.glob(path.name+".*") for line in file.read_text(errors="strict").splitlines()]
    execs=[line for line in lines if "execve(" in line or "execveat(" in line]
    assert len(execs)==1 and ("execve("+json.dumps(argv[0])+", "+json.dumps(argv)+",") in execs[0] and execs[0].endswith("= 0")
    pg=0
    for line in lines:
        if "connect(" not in line:continue
        if "AF_UNIX" in line and f'sun_path="{f.sock}/.s.PGSQL.5432"' in line:pg+=1
        elif "AF_UNIX" in line and 'sun_path="/var/run/nscd/socket"' in line and "= -1 ENOENT" in line:pass
        else:raise AssertionError("unexpected fixture connection")
    assert pg>0
def run(binary,rust,f,marker,parent,request,target):
    argv=[str(binary)]
    if rust:argv+=["--exact","bilibili_batch_reconcile_v1::parent_settle_fixture::actual_parent_settle","--ignored","--nocapture"]
    env=dict(f.env,VR_B65_ROOT=str(f.root),VR_B65_MARKER=marker,VR_B65_PASSWORD=f.password,
             VR_B65_PARENT_NETNS=parent,VR_B65_TASK=TASK,VR_B65_BATCH=BATCH,
             VR_B65_REQUEST=json.dumps(request,separators=(",",":")),VR_B65_TARGET=target)
    trace=f.root/("parent-trace-"+secrets.token_hex(8))
    p=subprocess.run(["strace","-ff","-qq","-s","1024","-e","trace=execve,execveat,connect",
                      "-o",str(trace),*argv],env=env,capture_output=True,text=True,timeout=30)
    check_trace(trace,argv,f)
    assert p.returncode==0,"private driver failed"
    lines=[line.split("B65_PARENT ",1)[1].strip() for line in p.stdout.splitlines() if "B65_PARENT " in line]
    assert len(lines)==1, "private driver receipt missing"
    return lines[0]
def check_stamp(v):
    dt=datetime.fromisoformat(v)
    assert dt.tzinfo and abs((datetime.now(timezone.utc)-dt).total_seconds())<120
    return dt
def verify(old,new,target,changed):
    if not changed:
        assert old==new,"unexpected private mutation"
        return None
    for k in TABLES:
        if k not in ("pipeline_runs","operation_inbox","workflow_events"):
            assert old[k]==new[k],k
    expect_error=None if target=="succeeded" else ERROR
    next_state="succeeded" if target=="succeeded" else "unknown"
    result={"batch_id":BATCH,"confirmed":target=="succeeded","batch_state":target}
    assert len(old["pipeline_runs"])==len(new["pipeline_runs"])==1
    assert len(old["operation_inbox"])==len(new["operation_inbox"])==1
    flow=dict(old["pipeline_runs"][0]);job=dict(old["operation_inbox"][0])
    new_flow=new["pipeline_runs"][0];new_job=new["operation_inbox"][0]
    dt=check_stamp(new_flow["updated_at"])
    assert dt==check_stamp(new_job["updated_at"])==check_stamp(new_job["finished_at"])
    assert new_flow["updated_at"]!=flow["updated_at"] and new_job["updated_at"]!=job["updated_at"]
    flow.update(state=next_state,error_message=expect_error,updated_at=new_flow["updated_at"])
    job.update(status=next_state,result_json=result,last_error=expect_error,
               finished_at=new_job["finished_at"],updated_at=new_job["updated_at"])
    assert flow==new_flow and job==new_job
    assert old["workflow_events"]==[] and len(new["workflow_events"])==1
    event=dict(new["workflow_events"][0]);UUID(event.pop("id"))
    assert dt==check_stamp(event.pop("created_at"))
    assert event=={"workflow_id":FLOW,"job_id":JOB,"kind":"workflow.succeeded" if target=="succeeded" else "job.unknown","details":result}
    return event
def main():
    if not __debug__:raise RuntimeError("fixture requires Python assertions")
    p=argparse.ArgumentParser()
    p.add_argument("--fixture-netns",action="store_true",required=True)
    p.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):
        p.add_argument("--"+lang,type=Path,required=True);p.add_argument("--"+lang+"-sha256",required=True)
    a=p.parse_args();bins=[a.rust.resolve(),a.c.resolve()]
    def check_hashes():
        for b,d in zip(bins,(a.rust_sha256,a.c_sha256)):
            assert b.is_file() and os.access(b,os.X_OK)
            with b.open("rb") as stream:assert hashlib.file_digest(stream,"sha256").hexdigest()==d
    check_hashes()
    with tempfile.TemporaryDirectory(prefix="vr-b65-parent-",dir="/tmp") as tmp:
        root=Path(tmp);env={"PATH":PATH,"HOME":str(root)}
        namespace_check(env,a.parent_netns)
        f=Fixture(root,env);marker=secrets.token_hex(16)
        try:
            f.init()
            f.sql(f"CREATE TABLE vr_b65_parent_fixture(marker text PRIMARY KEY);INSERT INTO vr_b65_parent_fixture VALUES('{marker}')")
            cases=[]
            def case(name,request=None,target="succeeded",expect="OK",changed=False,forced=False,**opts):
                cases.append((name,{"auto_parent":PARENT} if request is None else request,target,expect,changed,forced,opts))
            for flow in ("running","unknown","paused","succeeded"):
                for job in ("awaiting","unknown","pending","succeeded"):
                    for target in ("active","succeeded","failed","partial_failed"):
                        changed=target!="active" and flow in ("running","unknown") and job in ("awaiting","unknown") and (target=="succeeded" or job=="awaiting")
                        case(f"{flow}-{job}-{target}",target=target,changed=changed,flow_state=flow,job_state=job)
            case("missing",request={})
            case("null",request={"auto_parent":None})
            case("root scalar",request="fixture")
            for raw in ("fixture",[],False,{},{"workflow_id":"bad"},{"workflow_id":FLOW,"job_id":"bad"}):
                case("invalid parent",request={"auto_parent":raw},target="active",expect="CONFLICT:invalid automatic batch parent identity")
            for raw in (None,True,"1",1.0,2147483648,-2147483649):
                case("invalid generation",request={"auto_parent":{**PARENT,"generation":raw}},target="active",expect="CONFLICT:invalid automatic batch generation")
            for patch in ({"workflow_id":OTHER},{"job_id":OTHER},{"generation":2},{"generation":-2147483648}):
                case("parent mismatch",request={"auto_parent":{**PARENT,**patch}})
            case("ticket mismatch",ticket="native-batch:"+OTHER)
            case("null ticket",ticket=None)
            case("stage mismatch",stage="render")
            case("job generation mismatch",job_generation=2)
            case("forced event SQL rollback",forced=True,expect="DB_ERROR")
            pairs=0
            for name,request,target,expect,changed,forced,opts in cases:
                outcomes=[]
                for i,binary in enumerate(bins):
                    seed(f,request,**opts)
                    if forced:f.sql("ALTER TABLE workflow_events ADD CONSTRAINT vr_b65_force_event_failure CHECK(kind<>'workflow.succeeded')")
                    try:
                        old=snapshot(f)
                        actual=run(binary,i==0,f,marker,a.parent_netns,request,target)
                        assert actual==expect,(name,actual,expect)
                        after=snapshot(f)
                        outcomes.append(verify(old,after,target,changed))
                        # Replay the exact same terminal success/failure or no-op; no new event.
                        if changed:
                            assert run(binary,i==0,f,marker,a.parent_netns,request,target)=="OK"
                            assert snapshot(f)==after
                    finally:
                        if forced:f.sql("ALTER TABLE workflow_events DROP CONSTRAINT vr_b65_force_event_failure")
                assert outcomes[0]==outcomes[1],name
                pairs+=1
            for i,binary in enumerate(bins):
                request={"auto_parent":PARENT}
                seed(f,request)
                old=snapshot(f)
                with ThreadPoolExecutor(max_workers=2) as pool:
                    results=list(pool.map(lambda _:run(binary,i==0,f,marker,a.parent_netns,request,"succeeded"),range(2)))
                assert results==["OK","OK"]
                verify(old,snapshot(f),"succeeded",True)
            print(f"B65_PARENT_SETTLE exact_pairs={pairs} concurrent_pairs=1; synthetic transaction only",flush=True)
        finally:
            try:f.close()
            finally:check_hashes()
        print("PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
if __name__=="__main__":main()
