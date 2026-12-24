#!/usr/bin/env python3
"""Rust V2 WorkflowInfo task list/detail versus dormant C core only.
No C HTTP route, worker, model, credentials or production data.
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

DRIVER=f.ROOT/"backend/c/.deps/cmake-debug/vr_v2_workflow_read_fixture"
FIELDS={"id","task_id","generation","state","current_stage","configuration","last_error","created_at","updated_at"}

def js(v):
    return f.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"

def snapshot():
    return f.sql("""SELECT jsonb_build_object(
      'runs',(SELECT md5(coalesce(jsonb_agg(to_jsonb(w) ORDER BY id)::text,'[]')) FROM pipeline_runs w),
      'tasks',(SELECT md5(coalesce(jsonb_agg(to_jsonb(t) ORDER BY id)::text,'[]')) FROM tasks t))""")

def task():
    ident=str(uuid4())
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{ident}','local','own','created','rust')")
    return ident

def seed(t,generation,state="running",stage="download",*,configuration=None,raw=None,error=None,
         created="2026-01-01T00:00:00Z",updated="2026-01-01T00:00:00Z",engine="rust-v2"):
    ident=str(uuid4())
    text=lambda x:f.literal(x) if x is not None else "NULL"
    g=str(generation) if generation is not None else "NULL"
    detail=raw if raw is not None else js(configuration)
    f.sql(f"""INSERT INTO pipeline_runs(id,task_id,engine,workflow_name,generation,state,current_stage,
        request_json,error_message,created_at,updated_at,external_run_id)
        VALUES('{ident}','{t}',{text(engine)},'fixture.synthetic.name',{g},{text(state)},{text(stage)},
        {detail},{text(error)},{text(created)},{text(updated)},'fixture-hidden-external-id')""")
    return ident

def shape(v):
    if isinstance(v,dict):return {key:shape(value) for key,value in v.items()}
    if isinstance(v,list):return [shape(x) for x in v]
    return type(v)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=None
    with tempfile.TemporaryDirectory(prefix="vr-v2-workflows-") as tmp:
        root=Path(tmp)
        try:
            db=init(root);marker=secrets.token_hex(16)
            f.sql(f"CREATE TABLE v2_workflow_read_fixture_guard(marker text PRIMARY KEY); INSERT INTO v2_workflow_read_fixture_guard VALUES('{marker}')")
            primary=task();empty=task();other=task()
            opaque={"parallel_echo":True,"nested":[None,False,{"number":1.25,"small":0.000001,
                    "min":-9223372036854775808,"max":18446744073709551615}],
                    "date":"2026-01-01T08:00:00.123450+08:00","label":"合成 Ω"}
            g1=seed(primary,1,"succeeded","download",configuration=opaque,
                    created="2026-01-01T10:00:00.123450+08:00",updated="2026-01-01T10:00:00.010+08:00")
            g2=seed(primary,2,"failed","subtitle",configuration=["fixture",1,None],error="synthetic failure",
                    created="2025-12-31T00:00:00.000001Z",updated="2026-01-01T00:00:00Z")
            g3=seed(primary,3,"paused","render",configuration=None,
                    created="0001-01-01T00:00:00Z",updated="9999-12-31T23:59:59.999999Z")
            g4=seed(primary,4,"unknown","publish",raw="'1.00'::jsonb",error="")
            g5=seed(primary,5,"canceled","cleanup",configuration=False)
            g6=seed(primary,6,"running","dubbing",configuration="synthetic")
            # The view's generation field is an integer, not constrained
            # by the Rust read adapter to an enum or a positive generation.
            gmax=seed(primary,2147483647,"fixture-state","fixture-stage",configuration={"g":2147483647})
            # Original Python/Hatchet workflows remain invisible even if
            # generation and task or direct UUID would otherwise match.
            legacy=seed(primary,2147483647,"running","download",configuration={"legacy":"hidden"},engine="hatchet")
            legacy_only=seed(empty,1,"running","download",configuration={"legacy":"hidden"},engine="hatchet")
            isolated=seed(other,1,"running","download",configuration={})
            before=snapshot();rust=start_traced(f.RUST,root,db,"rust")
            calls=0
            def native(mode,ident):
                nonlocal calls
                calls+=1
                trace=root/f"cli-{calls}.trace"
                env={"PATH":os.environ["PATH"],"HOME":str(root),
                     "VR_V2_WORKFLOW_FIXTURE_ROOT":str(root),
                     "VR_V2_WORKFLOW_FIXTURE_DATABASE_URL":db,
                     "VR_V2_WORKFLOW_FIXTURE_MARKER":marker}
                proc=subprocess.run(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(trace),str(DRIVER),mode,ident],
                                    env=env,text=True,capture_output=True,timeout=20,check=True)
                assert_trace(trace)
                response=json.loads(proc.stdout)
                return response["status"],response["body"]
            def original(mode,ident):
                path=f"/api/v2/tasks/{ident}/workflows" if mode=="list" else f"/api/v2/workflows/{ident}"
                return f.request(rust[2],path)
            def pair(mode,ident):
                x=original(mode,ident);y=native(mode,ident)
                assert x==y and x[0]==200 and shape(x[1])==shape(y[1]),(mode,ident,x[0],y[0])
                assert snapshot()==before
                return y[1]
            rows=pair("list",primary)
            assert [r["id"] for r in rows]==[gmax,g6,g5,g4,g3,g2,g1]
            assert all(set(row)==FIELDS and row["task_id"]==primary for row in rows)
            for row in rows:assert pair("detail",row["id"])==row
            by_id={row["id"]:row for row in rows}
            assert by_id[g1]["configuration"]==opaque and by_id[g1]["last_error"] is None
            assert by_id[g1]["created_at"]=="2026-01-01T02:00:00.123450Z" and by_id[g1]["updated_at"]=="2026-01-01T02:00:00.010Z"
            assert by_id[g2]["created_at"]=="2025-12-31T00:00:00.000001Z" and by_id[g2]["last_error"]=="synthetic failure"
            assert by_id[g3]["configuration"] is None and by_id[g3]["created_at"]=="0001-01-01T00:00:00Z"
            assert by_id[g3]["updated_at"]=="9999-12-31T23:59:59.999999Z"
            assert type(by_id[g4]["configuration"]) is float and by_id[g4]["last_error"]==""
            assert pair("list",empty)==[] and pair("list",str(uuid4()))==[]
            assert [r["id"] for r in pair("list",other)]==[isolated]
            for ident in (legacy,legacy_only,str(uuid4())):
                assert original("detail",ident)==(404,{"detail":f"resource not found: workflow {ident}"})
                # Core returns 404 status only; it does not implement HTTP error envelopes.
                assert native("detail",ident)==(404,None)
            assert snapshot()==before
            # The source list has no row limit. 500 is qualified exactly;
            # after adding 501 it must hold the full response, never truncate.
            many=task()
            f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
                 SELECT gen_random_uuid(),'{many}',n,'running','download',jsonb_build_object('g',n)
                 FROM generate_series(1,500) n""")
            before=snapshot()
            assert [r["generation"] for r in pair("list",many)]==list(range(500,0,-1))
            extra=seed(many,501,configuration={"g":501})
            before=snapshot()
            assert len(original("list",many)[1])==501 and native("list",many)==(503,None)
            assert pair("detail",extra)["generation"]==501
            held_date=task();held_number=task();held_size=task();held_depth=task()
            invalid_date=task();invalid_number=task();invalid_required=task();held_total=task()
            hd=seed(held_date,1,created="10000-01-01T00:00:00Z")
            hn=seed(held_number,1,raw="'0.12345678901234567'::jsonb")
            hs=seed(held_size,1,raw="jsonb_build_object('blob',repeat('x',262150))")
            hdepth=seed(held_depth,1,raw=f.literal("["*128+"0"+"]"*128)+"::jsonb")
            bad_date=seed(invalid_date,1,updated="infinity")
            bad_number=seed(invalid_number,1,raw="'1e309'::jsonb")
            bad_required=seed(invalid_required,None,stage=None,configuration={})
            f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
                 SELECT gen_random_uuid(),'{held_total}',n,'running','download',jsonb_build_object('blob',repeat('x',250000))
                 FROM generate_series(1,17) n""")
            before=snapshot()
            for t,ident in ((held_date,hd),(held_number,hn),(held_size,hs)):
                assert original("list",t)[0]==200 and original("detail",ident)[0]==200
                assert native("list",t)==(503,None) and native("detail",ident)==(503,None)
            for t,ident in ((invalid_date,bad_date),(invalid_number,bad_number),(invalid_required,bad_required)):
                assert native("list",t)==(500,None) and native("detail",ident)==(500,None)
            assert native("list",held_depth)==(503,None) and native("detail",hdepth)==(503,None)
            assert native("list",held_total)==(503,None)
            assert native("detail","not-a-uuid")== (400,None)
            assert snapshot()==before
            assert pair("list",primary)==[by_id[i] for i in (gmax,g6,g5,g4,g3,g2,g1)]
            print("PASS",calls,"fixture-only WorkflowInfo list/detail calls vs actual Rust V2 GET: generation order, view isolation, typed config/dates, missing/empty, 500/501, whole holds, immutable states",flush=True)
        finally:
            try:
                if rust:stop_trace(rust);assert_trace(rust[3])
            finally:
                if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)

if __name__=="__main__":
    main()
