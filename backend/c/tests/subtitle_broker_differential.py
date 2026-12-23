#!/usr/bin/env python3
"""Actual Rust/C durable broker classifications; session-local isolated PG18 only."""
import calendar
import datetime
from decimal import Decimal
import json
import pathlib
import re
import subprocess
import tempfile
import time
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read

P="/subtitle/task_queue/broker"
WARNINGS=[
 "Ready 为满足阶段、代数、租约及尝试预算的待领取任务；实际领取仍受并发限制",
 "Active 依据有效租约，不等于独立 Worker 心跳验证；Awaiting 等待外部执行",
 "Rust PostgreSQL 队列没有 Celery Reserved / Unacked 计数"]
def seed():
    sql=[]
    def job(stage,state,attempts=0,max_attempts=5,lease="NULL",available="now()-interval '2 days'",
            created="2026-01-01T00:00:00.123456Z",flowstage=None,flowstate="running",
            generation=1,owner="rust",task_status="created",config=None):
        task,flow,jid=[str(uuid4()) for _ in range(3)]
        config=json.dumps(config or {})
        sql.append(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count)
          VALUES('{task}','local','own','{task_status}','{owner}',0,0);
          INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
          VALUES('{flow}','{task}',1,'{flowstate}','{flowstage or stage}','{config}'::jsonb);
          INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,attempts,max_attempts,lease_until,available_at,created_at)
          VALUES('{jid}','{flow}','{task}','{stage}',{generation},'fixture:{jid}','{state}',{attempts},{max_attempts},{lease},{available},'{created}');""")
        return jid
    oldest=job("download","pending",2)
    job("download","running",1,lease="now()-interval '2 days'",created="2026-01-02T00:00:00.001Z")
    job("download","running",3,created="2026-01-03T00:00:00Z")
    job("download","running",5,5,lease="now()+interval '2 days'")
    job("download","running",5,5,lease="now()-interval '2 days'")
    job("download","pending",5,5,available="now()+interval '2 days'")
    job("download","pending",1,available="now()+interval '2 days'")
    job("download","pending",2,available="NULL")
    job("render","awaiting",5,5,task_status="published")
    job("render","pending",1,created="2099-01-01T00:00:00Z")
    job("publish","running",5,5,lease="now()-interval '2 days'",task_status="rendered")
    job("publish","running",1,task_status="rendered")
    job("subtitle","pending",1,created="2026-03-01T00:00:00Z")
    job("dubbing","pending",1,created="2026-02-01T00:00:00Z",flowstage="render",config={"parallel_echo":True})
    job("dubbing","pending",2,created="2026-02-02T00:00:00Z",flowstage="render",config={"parallel_youdub":True})
    # Exclude stale/mismatched/non-native rows even when they look ready.
    job("download","pending",flowstage="subtitle")
    job("download","pending",flowstate="failed")
    job("download","pending",generation=2)
    job("download","pending",owner="python")
    job("download","pending",task_status="canceled")
    job("dubbing","pending",flowstage="render",config={"parallel_echo":"true","parallel_youdub":False})
    job("cleanup","succeeded")
    job("download","failed")
    job("download","unknown")
    job("download","canceled")
    sql.append(f"""INSERT INTO operation_inbox(id,operation_key,status,runtime_engine)
        VALUES('{uuid4()}','youtube-download:legacy-fixture','processing','python');""")
    fixture.sql("".join(sql))
    return oldest
def snapshot():
    return fixture.sql("""SELECT jsonb_build_object('jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j),
    'flows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM pipeline_runs w),
    'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
    'settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a))::text""")
def epoch(stamp):
    m=re.fullmatch(r"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)(?:\.(\d{3}|\d{6}|\d{9}))?Z",stamp)
    assert m,stamp
    base=datetime.datetime.fromisoformat(m[1])
    return Decimal(calendar.timegm(base.timetuple()))+Decimal("0."+(m[2] or "0"))
def expected_queue(ready,active,awaiting,delayed,unknown,exhausted,attempts):
    return {"ready":ready,"active":active,"awaiting_external":awaiting,"delayed":delayed,
            "unknown_receipt":unknown,"exhausted":exhausted,"ready_retry_attempts":attempts,
            "reserved":None,"unacked":0,"unacked_applicable":False,"sampled_ready":ready,"scan_truncated":False}
def compare(port,prefix,headers,expected,oldest):
    t0=time.time_ns()
    status,data=read.call(port,prefix+P,headers)
    t1=time.time_ns()
    assert status==200,(status,data)
    observed=epoch(data["observed_at"])
    assert Decimal(t0)/Decimal(10**9)-Decimal("0.05")<=observed<=Decimal(t1)/Decimal(10**9)+Decimal("0.05")
    assert data["worker_observed"] is False and data["scheduler"]=="rust-v2" and data["warnings"]==WARNINGS
    assert [q["name"] for q in data["queues"]]==sorted(expected)
    for q in data["queues"]:
        name=q["name"]; want=dict(expected[name],name=name)
        want["oldest_wait_seconds"]=max(0,int(observed-epoch(oldest[name]))) if want["ready"] else 0
        assert q==want,(q,want)
    # Timestamps differ inherently; validate each against wall clock and exact age,
    # then compare entire remaining static fields without tolerance.
    data.pop("observed_at")
    for q in data["queues"]:q.pop("oldest_wait_seconds")
    return data
def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-broker-read-diff-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            def paired(expected,oldest):
                before=snapshot()
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=compare(instances[ri][2],prefix,headers,expected,oldest)
                    b=compare(instances[ci][2],prefix,headers,expected,oldest)
                    assert a==b
                assert before==snapshot()
            paired({},{});print("PASS empty broker",flush=True)
            ready_job=seed()
            expected={"v2:download":expected_queue(3,1,0,1,1,2,6),
                      "v2:dubbing":expected_queue(2,0,0,0,0,0,3),
                      "v2:publish":expected_queue(0,0,0,0,2,0,0),
                      "v2:render":expected_queue(1,0,1,0,0,0,1),
                      "v2:subtitle":expected_queue(1,0,0,0,0,0,1)}
            oldest={"v2:download":"2026-01-01T00:00:00.123456Z","v2:dubbing":"2026-02-01T00:00:00Z",
                    "v2:render":"2099-01-01T00:00:00Z","v2:subtitle":"2026-03-01T00:00:00Z"}
            paired(expected,oldest);print("PASS all buckets, stale/owner/stage/generation exclusion and parallel flags",flush=True)
            fixture.sql(f"UPDATE vr2_jobs SET state='running',lease_until=now()+interval '2 days' WHERE id='{ready_job}'")
            expected["v2:download"]=expected_queue(2,2,0,1,1,2,4)
            oldest["v2:download"]="2026-01-02T00:00:00.001Z"
            paired(expected,oldest);print("PASS live lease mutation moves bucket and oldest",flush=True)
            before=snapshot()
            for i in (0,2): assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
            for i in (1,3):
                assert read.call(instances[i][2],P,{})[0]==401
                assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
            assert before==snapshot()
            print("PASS actual dual-entry broker read, exact static DTO, timestamp/age checked not normalized, auth/DB unchanged")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
