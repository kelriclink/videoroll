"""Actual isolated PG18 task queue; compare native/legacy, timing and no writes."""
import copy
import time
from concurrent.futures import ThreadPoolExecutor
import subtitle_queue_async as async_test
async_test.write.gate="false"
import pathlib
import subprocess
import tempfile
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_broker_differential as broker

P="/subtitle/task_queue"

def seed():
    broker.seed()
    # Native pending with NULL available_at has original typed SQL decode error.
    fixture.sql("UPDATE vr2_jobs SET available_at=now()-interval '2 days' WHERE available_at IS NULL")
    tasks=[str(uuid4()) for _ in range(7)]
    jobs=[str(uuid4()) for _ in range(7)]
    fixture.sql("".join(
        f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority) VALUES('{t}','local','own','created','python',{i+100});"
        for i,t in enumerate(tasks)))
    fixture.sql(f"""
      INSERT INTO render_jobs(id,task_id,status,progress) VALUES('{jobs[0]}','{tasks[0]}','queued',12);
      INSERT INTO subtitle_jobs(id,task_id,status,progress,lease_owner,lease_until) VALUES('{jobs[1]}','{tasks[1]}','running',42,'fake-worker',now()+interval '2 days');
      INSERT INTO pipeline_runs(id,task_id,engine,workflow_name,state,request_json) VALUES('{jobs[2]}','{tasks[2]}','hatchet','VideoPipelineV1','launch_failed','{{}}');
      INSERT INTO operation_inbox(id,operation_key,status,request_json) VALUES('{jobs[3]}','youtube-download:{tasks[3]}','pending','{{}}');
      INSERT INTO subtitle_jobs(id,task_id,status,progress) VALUES('{jobs[4]}','{tasks[4]}','queued',7);
      INSERT INTO render_jobs(id,task_id,status,progress,lease_owner,lease_until) VALUES('{jobs[5]}','{tasks[5]}','running',23,'fake-worker',now()-interval '2 days');
      INSERT INTO operation_inbox(id,operation_key,status,lease_until,request_json) VALUES('{jobs[6]}','youtube-download:{tasks[6]}','processing',now()+interval '2 days','{{}}');
      UPDATE tasks SET priority=x.n FROM (SELECT id,row_number() OVER(ORDER BY id) AS n FROM tasks WHERE runtime_owner='rust')x WHERE tasks.id=x.id;
      UPDATE vr2_jobs SET result='{{"render_progress":{{"progress":87.9}}}}' WHERE stage='render';
      UPDATE vr2_jobs SET result='{{"dubbing_progress":{{"progress":55}},"render_progress":{{"progress":2}},"estimated_render_seconds":8,"local_render_ready":true}}' WHERE stage='dubbing';
      UPDATE vr2_jobs SET last_error='previous attempt' WHERE stage='download';
      INSERT INTO workflow_events(id,workflow_id,job_id,kind,details,created_at)
       SELECT gen_random_uuid(),workflow_id,id,'job.claimed','{{}}',created_at+interval '10 seconds' FROM vr2_jobs WHERE stage='download' AND state='running';
      INSERT INTO workflow_events(id,workflow_id,job_id,kind,details,created_at)
       SELECT gen_random_uuid(),workflow_id,id,'job.failed_attempt','{{"state":"pending"}}',created_at+interval '42 seconds' FROM vr2_jobs WHERE stage='download' AND state='running';
      INSERT INTO workflow_events(id,workflow_id,job_id,kind,details,created_at)
       SELECT gen_random_uuid(),workflow_id,id,'job.claimed','{{}}',created_at+interval '55 seconds' FROM vr2_jobs WHERE stage='download' AND state='running';
    """)
    return tasks

def compare(a,b):
    a=copy.deepcopy(a);b=copy.deepcopy(b)
    assert a.keys()==b.keys(),(a.keys(),b.keys())
    for section in ("tasks","dubbing_tasks"):
        assert len(a[section])==len(b[section]),(section,a[section],b[section])
        for x,y in zip(a[section],b[section]):
            assert x["task_id"]==y["task_id"],(section,x,y)
            assert abs(x.pop("stage_elapsed_seconds")-y.pop("stage_elapsed_seconds"))<=2,(x,y)
            if "timing" in x:
                assert "timing" in y
                for field in x["timing"]:
                    if field.endswith("_seconds") and x["timing"][field] is not None:
                        assert abs(x["timing"][field]-y["timing"][field])<=2,(field,x,y)
                        y["timing"][field]=x["timing"][field]
            assert x==y,(section,x,y)
    assert a["settings"]==b["settings"],(a["settings"],b["settings"])
    assert a["running_count"]==b["running_count"] and a["queued_count"]==b["queued_count"]

def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-task-queue-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances += [fixture.start(binary,root,db),read.service(binary,root,db)]
            def pair(path,auth=True):
                for i,j,prefix,h in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=read.call(instances[i][2],prefix+path,h if auth else {})
                    b=read.call(instances[j][2],prefix+path,h if auth else {})
                    assert a[0]==b[0],(path,a,b)
                    if a[0]==200:compare(a[1],b[1])
                    else:assert a==b,(path,a,b)
                return a
            pair(P)
            tasks=seed()
            before=broker.snapshot()
            for suffix in ("","?limit=0","?limit=1","?limit=2","?limit=2000","?limit=3000","?limit=-1","?ignored=1"):
                status,data=pair(P+suffix);assert status==200,(status,data)
            # Rust decimal i64 accepts arbitrarily many leading zeros
            # inside the existing request bound; padded values must return
            # the same successful queue DTO as their canonical equivalents.
            zeros="0"*100
            for raw,canonical in ((zeros+"1","1"),(zeros+"2","2"),(zeros,"0"),
                                  ("-"+zeros+"1","-1"),("-"+zeros,"0"),
                                  (zeros+"9223372036854775807","2000"),
                                  ("-"+zeros+"9223372036854775808","1"),
                                  ("%2B"+zeros+"2","2")):
                expected=pair(P+"?limit="+canonical)
                actual=pair(P+"?limit="+raw)
                assert expected[0]==actual[0]==200,(raw,expected,actual)
                compare(expected[1],actual[1])
            for suffix,reason in (("?limit="+zeros+"9223372036854775808","limit: number too large to fit in target type"),
                                  ("?limit=-"+zeros+"9223372036854775809","limit: number too small to fit in target type"),
                                  ("?limit=bad&limit=1","limit: invalid digit found in string"),
                                  ("?limit=&limit=1","limit: cannot parse integer from empty string"),
                                  ("?limit=1&limit=bad","duplicate field `limit`"),
                                  ("?limit="+zeros+"1&limit=2","duplicate field `limit`")):
                assert pair(P+suffix)==(400,"Failed to deserialize query string: "+reason)
            expected=pair(P+"?limit=2")
            actual=pair(P+"?ignored=x&ignored=y&limit="+zeros+"2")
            assert expected[0]==actual[0]==200
            compare(expected[1],actual[1])
            print("PASS padded task_queue i64 success DTO, boundary/duplicate typed ordering, ignored keys",flush=True)
            status,data=pair(P)
            ids={r["task_id"] for r in data["tasks"]}
            assert set(tasks[:4]+tasks[6:])<=ids and not set(tasks[4:6])&ids
            assert pair(P,False)[0]==401
            for suffix in ("?limit=bad","?limit=","?limit=1&limit=2","?limit=9223372036854775808"):
                pair(P+suffix)
            assert before==broker.snapshot()
            assert any(row.get("timing",{}).get("observed_retry_wait_seconds")==13
                       for row in data["tasks"]),data
            # Original queue's off-loop C adapter shares bounded capacity.
            for i,prefix,h in ((2,"/api/v1",read.API),(3,"",read.HEADER)):
                port=instances[i][2]
                with ThreadPoolExecutor(max_workers=2) as pool:
                    with async_test.locked("operation_inbox"):
                        req=pool.submit(read.call,port,prefix+P,h)
                        async_test.wait_for(lambda:async_test.waiting("WITH selected AS"))
                        async_test.health(port)
                        assert req.result(timeout=8)[0]==500
                    assert read.call(port,prefix+P,h)[0]==200
            assert before==broker.snapshot()
            print("PASS actual native/legacy task queue both authenticated roles, exact DTO except bounded moving seconds, no write")
    finally:
        for instance in reversed(instances):fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
