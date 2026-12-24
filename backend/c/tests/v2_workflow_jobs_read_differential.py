#!/usr/bin/env python3
"""Original Rust V2 jobs GET versus dormant, private C read fixture.
No C route, actual production records, worker, provider or credentials.
Requires private loopback-only namespace; PG private Unix socket only.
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
from subtitle_dictionary_differential import wire_equal
from youtube_cached_receipt_differential import start_traced

DRIVER=f.ROOT/"backend/c/.deps/cmake-debug/vr_v2_workflow_jobs_read_fixture"
FIELDS={"id","stage","state","attempts","max_attempts","operation_key","external_ticket",
        "lease_until","available_at","last_error","result","created_at","updated_at"}
HIDDEN="synthetic-private-payload-marker"
def js(value):
    return f.literal(json.dumps(value,ensure_ascii=False))+"::jsonb"

def snapshot():
    return f.sql("""SELECT jsonb_build_object(
        'events',(SELECT md5(coalesce(jsonb_agg(to_jsonb(e) ORDER BY id)::text,'[]')) FROM workflow_events e),
        'workflows',(SELECT md5(coalesce(jsonb_agg(to_jsonb(w) ORDER BY id)::text,'[]')) FROM vr2_workflows w),
        'jobs',(SELECT md5(coalesce(jsonb_agg(to_jsonb(j) ORDER BY id)::text,'[]')) FROM vr2_jobs j),
        'tasks',(SELECT md5(coalesce(jsonb_agg(to_jsonb(t) ORDER BY id)::text,'[]')) FROM tasks t),
        'settings',(SELECT md5(coalesce(jsonb_agg(to_jsonb(s) ORDER BY key)::text,'[]')) FROM app_settings s))""")

def flow():
    task,workflow=map(str,(uuid4(),uuid4()))
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','own','created','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{workflow}','{task}',1,'running','download',{js({"hidden":HIDDEN})})""")
    return task,workflow

STAMP="2026-01-01T00:00:00Z"
def job(parent,stage="download",state="pending",generation=1,*,created=STAMP,updated=STAMP,
        available=STAMP,lease=None,ticket=None,last_error=None,result=None,raw=None,attempts=0,max_attempts=5):
    task,workflow=parent
    ident,lease_token=map(str,(uuid4(),uuid4()))
    def v(s):return f.literal(s) if s is not None else "NULL"
    data=raw if raw is not None else js(result) if result is not None else "NULL"
    f.sql(f"""INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload,result,
          attempts,max_attempts,lease_token,lease_until,available_at,external_ticket,last_error,started_at,finished_at,
          created_at,updated_at)
        VALUES('{ident}','{workflow}','{task}',{v(stage)},{generation},'fixture:{ident}',{v(state)},
          {js({"hidden":HIDDEN})},{data},{attempts},{max_attempts},'{lease_token}',{v(lease)},{v(available)},
          {v(ticket)},{v(last_error)},'{STAMP}','{STAMP}',{v(created)},{v(updated)})""")
    return ident

def many(parent,start,end,result="jsonb_build_object('seq',n)"):
    task,workflow=parent
    f.sql(f"""INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload,result,created_at)
      SELECT gen_random_uuid(),'{workflow}','{task}','download',n,'fixture:{workflow}:'||n,'pending','{{}}'::jsonb,
      {result},'2026-01-01'::timestamptz+n*interval '1 second' FROM generate_series({start},{end}) n""")

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    links=f.sh("ip","-o","link","show").splitlines()
    assert len(links)==1 and "lo:" in links[0] and not f.sh("ip","route","show")
    rust=None
    with tempfile.TemporaryDirectory(prefix="vr-workflow-jobs-") as tmp:
        root=Path(tmp)
        try:
            db=init(root);marker=secrets.token_hex(16)
            f.sql(f"CREATE TABLE v2_workflow_jobs_read_fixture(marker text PRIMARY KEY); INSERT INTO v2_workflow_jobs_read_fixture VALUES('{marker}')")
            parent,empty,other=flow(),flow(),flow()
            opaque={"date":"2026-01-01T08:00:00.123450+08:00","unicode":"合成 Ω",
                    "nested":[None,True,False,{"a":1.25,"b":0.000001,
                       "u64":18446744073709551615,"i64":-9223372036854775808}]}
            early=job(parent,created="0001-01-01T00:00:00Z",available=STAMP)
            running=job(parent,"subtitle","running",created="2026-01-01T08:00:00.123450+08:00",
                        updated="2026-01-01T00:00:01.010Z",available="2026-01-01T00:00:00.000001Z",
                        lease="2025-12-31T19:00:01.120-05:00",attempts=2,max_attempts=7,result=opaque)
            waiting=job(parent,"render","awaiting",created="2026-01-01T00:00:01Z",ticket="fixture-ticket",
                        result=True,attempts=1)
            done=job(parent,"dubbing","succeeded",created="2026-01-01T00:00:01Z",result=[1,"x",None])
            failed=job(parent,"publish","failed",created="2026-01-01T00:00:02Z",last_error="fixture failure",attempts=5,result="literal")
            unknown=job(parent,"cleanup","unknown",created="2026-01-01T00:00:03Z",raw="'null'::jsonb")
            canceled=job(parent,"download","canceled",generation=2,created="2026-01-01T00:00:04Z",raw="'1.00'::jsonb")
            integer=job(parent,"download","succeeded",generation=3,created="2026-01-01T00:00:05Z",raw="'-0'::jsonb")
            duplicate=job(parent,"download","succeeded",generation=4,created="9999-12-31T23:59:59.999999Z",
                          raw="""'{"same":"old","same":"new"}'::jsonb""")
            isolated=job(other,result={"only":"other"})
            page=flow();many(page,1,500)
            rust=start_traced(f.RUST,root,db,"rust")
            calls=0
            def native(target,*,guard=marker):
                nonlocal calls
                calls+=1
                trace=root/f"cli-{calls}.trace"
                env={"PATH":os.environ["PATH"],"HOME":str(root),
                     "VR_WORKFLOW_JOBS_FIXTURE_ROOT":str(root),
                     "VR_WORKFLOW_JOBS_FIXTURE_DATABASE_URL":db,
                     "VR_WORKFLOW_JOBS_FIXTURE_MARKER":guard}
                proc=subprocess.run(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(trace),str(DRIVER),target],
                                    env=env,capture_output=True,text=True,timeout=20)
                assert_trace(trace)
                if guard!=marker:
                    assert proc.returncode==2 and not proc.stdout
                    return None
                assert proc.returncode==0,proc.returncode
                response=json.loads(proc.stdout)
                return response["status"],response["body"]
            def original(target):
                return f.request(rust[2],f"/api/v2/workflows/{target}/jobs")
            def pair(target):
                before=snapshot()
                x,y=original(target),native(target)
                assert x[0]==y[0]==200 and wire_equal(x[1],y[1]),(target,x[0],y[0])
                assert all(set(r)==FIELDS and HIDDEN not in repr(r) for r in y[1])
                assert snapshot()==before
                return y[1]
            rows=pair(parent[1]);byid={r["id"]:r for r in rows}
            assert [r["id"] for r in rows]==[early,running,*sorted([waiting,done]),failed,unknown,canceled,integer,duplicate]
            assert byid[early]["created_at"]=="0001-01-01T00:00:00Z" and byid[early]["result"] is None
            assert byid[running]["result"]==opaque and byid[running]["lease_until"]=="2026-01-01T00:00:01.120Z"
            assert byid[running]["available_at"]=="2026-01-01T00:00:00.000001Z"
            assert byid[running]["created_at"]=="2026-01-01T00:00:00.123450Z"
            assert byid[running]["updated_at"]=="2026-01-01T00:00:01.010Z"
            assert byid[running]["attempts"]==2 and byid[running]["max_attempts"]==7
            assert byid[waiting]["external_ticket"]=="fixture-ticket" and byid[waiting]["result"] is True
            assert byid[failed]["last_error"]=="fixture failure" and byid[unknown]["result"] is None
            assert type(byid[canceled]["result"]) is float and type(byid[integer]["result"]) is int
            assert byid[duplicate]["result"]=={"same":"new"} and byid[duplicate]["created_at"]=="9999-12-31T23:59:59.999999Z"
            assert pair(empty[1])==[] and pair(str(uuid4()))==[]
            assert [r["id"] for r in pair(other[1])]==[isolated]
            assert [r["result"]["seq"] for r in pair(page[1])]==list(range(1,501))
            many(page,501,501)
            before=snapshot()
            assert len(original(page[1])[1])==501 and native(page[1])==(503,None)
            assert snapshot()==before
            # Whole-response held cases never drop one row or leak data.
            held=[]
            for field in ("created","updated","available","lease"):
                target=flow();job(target,**{field:"10000-01-01T00:00:00Z"});held.append(target)
            for raw in ("'0.12345678901234567'::jsonb","'18446744073709551616'::jsonb",
                        "jsonb_build_object('blob',repeat('x',1048580))"):
                target=flow();job(target,raw=raw);held.append(target)
            total=flow();many(total,1,5,"jsonb_build_object('blob',repeat('x',900000))")
            depth=flow();job(depth,raw=f.literal("["*128+"0"+"]"*128)+"::jsonb")
            invalid=[]
            for field in ("created","updated","available","lease"):
                target=flow();job(target,**{field:"infinity"});invalid.append(target)
            invalid_num=flow();job(invalid_num,raw="'1e309'::jsonb")
            before=snapshot()
            for target in held:
                assert original(target[1])[0]==200
                assert native(target[1])==(503,None)
            for target in (total,depth):
                assert native(target[1])==(503,None)
            # Never decode known invalid Chrono/numeric rows through Rust.
            for target in (*invalid,invalid_num):
                assert native(target[1])==(500,None)
            assert native("not-a-uuid")== (400,None)
            assert native(parent[1],guard=secrets.token_hex(16)) is None
            assert snapshot()==before
            assert pair(parent[1])[0]["id"]==early
            print("PASS",calls,"private C CLI calls vs Rust V2 jobs GET: 13 fields, typed dates, all states, exact ties/opaque results, missing/empty, whole row-count/size holds and invalid-date/number holds, immutable snapshots",flush=True)
        finally:
            try:
                if rust:stop_trace(rust);assert_trace(rust[3])
            finally:
                if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
