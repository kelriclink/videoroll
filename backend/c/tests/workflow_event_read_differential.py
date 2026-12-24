#!/usr/bin/env python3
"""Rust V2 workflow event GET versus dormant C core fixture.
No C HTTP route, worker, model, credential or production data.
Run in a private loopback-only namespace with PG on a private Unix socket.
"""
import argparse
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import stop_trace, assert_trace
from youtube_cached_receipt_differential import start_traced

DRIVER=f.ROOT/"backend/c/.deps/cmake-debug/vr_workflow_event_read_fixture"

def js(value):
    return f.literal(json.dumps(value,ensure_ascii=False))+"::jsonb"

def snapshot():
    # Digest only synthetic durable state; avoid passing potentially large
    # payloads from the DB into the Python snapshot comparison.
    return f.sql("""SELECT jsonb_build_object(
        'events',(SELECT md5(coalesce(jsonb_agg(to_jsonb(e) ORDER BY id)::text,'[]')) FROM workflow_events e),
        'workflows',(SELECT md5(coalesce(jsonb_agg(to_jsonb(w) ORDER BY id)::text,'[]')) FROM vr2_workflows w),
        'jobs',(SELECT md5(coalesce(jsonb_agg(to_jsonb(j) ORDER BY id)::text,'[]')) FROM vr2_jobs j),
        'tasks',(SELECT md5(coalesce(jsonb_agg(to_jsonb(t) ORDER BY id)::text,'[]')) FROM tasks t))""")

def seed_flow(with_job=False):
    task,flow,job=map(str,(uuid4(),uuid4(),uuid4()))
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
       VALUES('{task}','local','own','created','rust');
       INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
       VALUES('{flow}','{task}',1,'running','download')""")
    if with_job:
        f.sql(f"""INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state)
           VALUES('{job}','{task}','{flow}',1,'download','fixture:{job}','pending')""")
    return flow,job if with_job else None

def seed_event(flow,kind,at,details=None,*,job=None,raw=None):
    eid=str(uuid4())
    f.sql(f"""INSERT INTO workflow_events(id,workflow_id,job_id,kind,details,created_at)
        VALUES('{eid}','{flow}',{f.literal(job) if job else 'NULL'},
          {f.literal(kind)},{raw if raw is not None else js(details)},{f.literal(at)})""")
    return eid

def shape(v):
    if isinstance(v,dict):return {k:shape(x) for k,x in v.items()}
    if isinstance(v,list):return [shape(x) for x in v]
    return type(v)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=None
    with tempfile.TemporaryDirectory(prefix="vr-workflow-events-") as tmp:
        root=Path(tmp)
        try:
            db=init(root)
            marker=secrets.token_hex(16)
            f.sql(f"CREATE TABLE workflow_event_read_fixture(marker text PRIMARY KEY); INSERT INTO workflow_event_read_fixture VALUES('{marker}')")
            flow,job=seed_flow(True);empty,_=seed_flow();other,_=seed_flow()
            early=seed_event(flow,"workflow.created","0001-01-01T00:00:00Z",{})
            opaque={"date":"2026-01-01T08:00:00.123450+08:00",
                    "unicode":"合成 Ω","nested":[None,True,False,{"a":1.25,"b":0.000001,
                    "u64":18446744073709551615,"i64":-9223372036854775808}]}
            mid=seed_event(flow,"job.claimed","2026-01-01T08:00:00.123450+08:00",opaque,job=job)
            boolean=seed_event(flow,"agent_run.fixture","2026-01-01T00:00:01.010Z",True)
            array=seed_event(flow,"job.fixture","2026-01-01T00:00:02.000001Z",[1,"x",None],job=job)
            string=seed_event(flow,"fixture.unknown_kind","2026-01-01T00:00:03Z","literal")
            null=seed_event(flow,"job.fixture","2026-01-01T00:00:04Z",None,job=job)
            scale=seed_event(flow,"job.fixture","2026-01-01T00:00:05Z",raw="'1.00'::jsonb")
            integer=seed_event(flow,"job.fixture","2026-01-01T00:00:06Z",raw="'-0'::jsonb")
            duplicate=seed_event(flow,"job.fixture","2026-01-01T00:00:07Z",raw="""'{"same":"old","same":"new"}'::jsonb""")
            last=seed_event(flow,"workflow.finished","9999-12-31T23:59:59.999999Z",{"ok":True})
            isolated=seed_event(other,"workflow.created","2025-01-01T00:00:00Z",{"only":"other"})
            page,_=seed_flow()
            f.sql(f"""INSERT INTO workflow_events(id,workflow_id,job_id,kind,details,created_at)
              SELECT gen_random_uuid(),'{page}',NULL,'fixture.sequence',
                 CASE WHEN n=501 THEN '1e309'::jsonb ELSE jsonb_build_object('seq',n) END,
                 '2026-02-01T00:00:00Z'::timestamptz+n*interval '1 second'
              FROM generate_series(1,501) n""")
            before=snapshot()
            rust=start_traced(f.RUST,root,db,"rust")
            calls=0
            def native(target):
                nonlocal calls
                calls+=1
                trace=root/f"cli-{calls}.trace"
                env={"PATH":os.environ["PATH"],"HOME":str(root),
                     "VR_WORKFLOW_EVENT_FIXTURE_ROOT":str(root),
                     "VR_WORKFLOW_EVENT_FIXTURE_DATABASE_URL":db,
                     "VR_WORKFLOW_EVENT_FIXTURE_MARKER":marker}
                proc=subprocess.run(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(trace),str(DRIVER),target],
                                    env=env,capture_output=True,text=True,timeout=20,check=True)
                assert_trace(trace)
                response=json.loads(proc.stdout)
                return response["status"],response["body"]
            def original(target):
                return f.request(rust[2],f"/api/v2/workflows/{target}/events")
            def pair(target):
                x=original(target);y=native(target)
                assert x==y and x[0]==200 and shape(x[1])==shape(y[1]),(target,x[0],y[0])
                assert snapshot()==before
                return y[1]
            rows=pair(flow)
            assert [r["id"] for r in rows]==[early,mid,boolean,array,string,null,scale,integer,duplicate,last]
            assert all(set(r)=={"id","job_id","kind","details","created_at"} for r in rows)
            assert rows[0]["created_at"]=="0001-01-01T00:00:00Z" and rows[-1]["created_at"]=="9999-12-31T23:59:59.999999Z"
            assert rows[1]["job_id"]==job and rows[1]["details"]==opaque and rows[1]["created_at"]=="2026-01-01T00:00:00.123450Z"
            assert rows[2]["job_id"] is None and rows[2]["details"] is True and rows[2]["created_at"]=="2026-01-01T00:00:01.010Z"
            assert rows[3]["created_at"]=="2026-01-01T00:00:02.000001Z"
            assert rows[5]["details"] is None and type(rows[6]["details"]) is float and type(rows[7]["details"]) is int
            assert rows[8]["details"]=={"same":"new"}
            assert pair(empty)==[] and pair(str(uuid4()))==[]
            assert [r["id"] for r in pair(other)]==[isolated]
            rows=pair(page)
            assert len(rows)==500 and [r["details"]["seq"] for r in rows]==list(range(1,501))
            # Bounded/invalid selected rows must hold the entire page, not
            # silently drop a row or affect a different workflow.
            held_date,_=seed_flow();held_number,_=seed_flow();held_size,_=seed_flow()
            invalid_date,_=seed_flow();invalid_number,_=seed_flow();held_total,_=seed_flow()
            held_depth,_=seed_flow()
            seed_event(held_date,"fixture","10000-01-01T00:00:00Z",{})
            seed_event(held_number,"fixture","2026-01-01T00:00:00Z",raw="'0.12345678901234567'::jsonb")
            seed_event(held_size,"fixture","2026-01-01T00:00:00Z",raw="jsonb_build_object('blob',repeat('x',262150))")
            seed_event(invalid_date,"fixture","infinity",{})
            seed_event(invalid_number,"fixture","2026-01-01T00:00:00Z",raw="'1e309'::jsonb")
            seed_event(held_depth,"fixture","2026-01-01T00:00:00Z",raw=f.literal("["*128+"0"+"]"*128)+"::jsonb")
            f.sql(f"""INSERT INTO workflow_events(id,workflow_id,job_id,kind,details,created_at)
                SELECT gen_random_uuid(),'{held_total}',NULL,'fixture.size',
                  jsonb_build_object('blob',repeat('x',250000)),
                  '2026-01-01'::timestamptz+n*interval '1 second' FROM generate_series(1,17) n""")
            before=snapshot()
            for target in (held_date,held_number,held_size):
                assert original(target)[0]==200
                assert native(target)==(503,None),target
                assert snapshot()==before
            # Nonfinite Chrono, invalid JSON numeric and too-deep serde
            # are deliberately not decoded through the running Rust API.
            for target in (invalid_date,invalid_number):
                assert native(target)==(500,None),target
            for target in (held_depth,held_total):
                assert native(target)==(503,None),target
            assert native("not-a-uuid")== (400,None)
            assert snapshot()==before
            assert pair(flow)[0]["id"]==early
            assert len(pair(page))==500
            print("PASS",calls,"fixture-only C invocations vs actual Rust V2 GET: oldest 500, missing/empty, typed dates, exact event/details/JSON types, selected holds and immutable snapshots",flush=True)
        finally:
            try:
                if rust:stop_trace(rust);assert_trace(rust[3])
            finally:
                if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)

if __name__=="__main__":
    main()
