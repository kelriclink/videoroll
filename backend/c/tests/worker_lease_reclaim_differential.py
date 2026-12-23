#!/usr/bin/env python3
"""Original globally paused Rust maintenance vs C DB-only lease primitives."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.parse import urlparse

import source_recovery_differential as f
from download_ordinary_claim_differential import BINARY,seed,sql
from download_ordinary_next_differential import setting
from download_ordinary_reuse_differential import wait,stop
from worker_exhausted_differential import GUARD

REQUEUE="requeue-expired-subtitles"
RECLAIM="reclaim-paused-media"
EXPIRED="'2000-01-01T00:00:00Z'"
LIVE="'2099-01-01T00:00:00Z'"

def fixture():
    cases={}
    def add(label,expected=None,mirror=None,**kwargs):
        opts=dict(source="local",state="running",attempts=1,max_attempts=5,
                  until=EXPIRED,stage="subtitle",workflow_stage="subtitle")
        opts.update(kwargs)
        t,w,j=seed(**opts)
        sql(f"UPDATE operation_inbox SET lease_owner='old',heartbeat_at=now(),last_error='previous'"
            f" WHERE id='{j}'")
        if mirror:
            op=f"ordinary-test:{j}" if mirror!="unrelated" else "unrelated"
            state="queued" if mirror=="queued" else "running"
            sql(f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at)"
                f" VALUES('{j}','{t}','{state}','{op}','old',{EXPIRED},now())")
        cases[label]=((t,w,j),expected,mirror)
        return t,w,j
    add("subtitle",REQUEUE,mirror="matching")
    add("subtitle-unrelated",REQUEUE,mirror="unrelated")
    add("subtitle-queued-mirror",REQUEUE,mirror="queued")
    add("paused-subtitle-final",RECLAIM,mirror="matching",workflow_state="paused",attempts=5)
    add("paused-download",RECLAIM,workflow_state="paused",stage="download",workflow_stage="download")
    add("paused-render",RECLAIM,workflow_state="paused",stage="render",workflow_stage="render")
    add("paused-parallel-echo",RECLAIM,workflow_state="paused",stage="dubbing",workflow_stage="render",cfg={"parallel_echo":True})
    add("paused-parallel-youdub",RECLAIM,workflow_state="paused",stage="dubbing",workflow_stage="render",cfg={"parallel_youdub":True})
    # Unlike requeue, original paused reclamation permits Rust canceled task.
    add("paused-canceled-task",RECLAIM,workflow_state="paused",task_state="canceled")
    add("running-canceled",task_state="canceled")
    add("live",until=LIVE)
    add("null-lease",until="NULL")
    add("stale-generation",workflow_generation=2)
    add("python-owner",owner="python")
    add("wrong-stage",workflow_stage="render")
    add("paused-wrong-stage",workflow_state="paused",workflow_stage="render")
    add("paused-live",workflow_state="paused",until=LIVE)
    add("paused-null",workflow_state="paused",until="NULL")
    add("paused-publish",workflow_state="paused",stage="publish",workflow_stage="publish",state="pending")
    add("paused-cleanup",workflow_state="paused",stage="cleanup",workflow_stage="cleanup")
    # Live remote renderer blocks paused reclaim for both live states.
    for state in ("running","uploading"):
        t,w,j=add("paused-remote-"+state,workflow_state="paused",stage="render",workflow_stage="render")
        sql(f"INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,state,lease_until)"
            f" VALUES(gen_random_uuid(),'{j}','{t}','{w}','{state}',{LIVE})")
    return cases

def snapshot(entry):
    t,w,j=entry
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT status FROM tasks WHERE id='{t}'),
      'flow',(SELECT jsonb_build_array(state,current_stage) FROM vr2_workflows WHERE id='{w}'),
      'job',(SELECT jsonb_build_array(status,attempt_count,lease_token IS NOT NULL,
          lease_owner,lease_until,heartbeat_at IS NOT NULL,last_error)
          FROM operation_inbox WHERE id='{j}'),
      'mirror',(SELECT jsonb_build_array(status,lease_owner,lease_until,heartbeat_at IS NOT NULL)
          FROM subtitle_jobs WHERE id='{j}'),
      'events',(SELECT coalesce(jsonb_agg(jsonb_build_array(kind,details) ORDER BY created_at),'[]')
          FROM workflow_events WHERE job_id='{j}'))"""))

def verify(cases,initial):
    result={}
    for k,(entry,expected,mirror) in cases.items():
        old=initial[k];now=snapshot(entry)
        if expected:
            want=list(old["job"]);want[0]="pending";want[2]=False;want[4]=None
            if expected==RECLAIM:want[3]=None;want[5]=False
            assert now["job"]==want,(k,now,old)
            assert now["task"]==old["task"] and now["flow"]==old["flow"],k
            assert now["mirror"]==(["queued",None,None,False] if mirror=="matching" else old["mirror"]),k
            assert now["events"]==([["job.paused_lease_reclaimed",
                {"previous_lease_until":old["job"][4],"attempts_preserved":old["job"][1]}]]
                if expected==RECLAIM else []),(k,now)
        else:assert now==old,(k,now,old)
        result[k]=now
    return result

def run_c(db,mode):
    out=subprocess.check_output([str(BINARY),mode,db],text=True,timeout=40)
    return int(out.strip().split(": ")[1])

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-reclaim-") as tmp:
        root=Path(tmp);(root/".asr-broker-v1").write_text("fixture disables broker directory")
        guard=root/"guard.c";guard.write_text(GUARD);so=root/"guard.so"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(guard),"-o",str(so)],check=True)
        setting("workflow.global_pause",{"paused":True})
        setting("youtube.settings",{"home_scan_enabled":False})
        setting("storage.retention",{"days":0})
        rust=fixture();initial={k:snapshot(v[0]) for k,v in rust.items()}
        nr=sum(v[1]==RECLAIM for v in rust.values())
        ns=sum(v[1]==REQUEUE for v in rust.values())
        log=root/"rust-worker.log";guardlog=root/"guard.log"
        env=dict(f.env_for(root,db),VIDEOROLL_V2_REMOTE_RENDER="true",
                 VIDEOROLL_V2_SOURCE_SCANNER="false",VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP="false",
                 VIDEOROLL_V2_DUBBING_BACKEND="",LD_PRELOAD=str(so),
                 GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(guardlog),RUST_LOG="warn")
        assert sql("SELECT value_json->>'paused' FROM app_settings WHERE key='workflow.global_pause'")=="true"
        with log.open("wb") as stream:
            p=subprocess.Popen([str(f.RUST),"worker"],env=env,stdout=stream,stderr=stream)
            try:
                wait(lambda:sql("SELECT count(*) FROM workflow_events WHERE kind='job.paused_lease_reclaimed'")==str(nr),seconds=30)
                assert p.poll() is None
                assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
                assert sql("SELECT value_json->>'paused' FROM app_settings WHERE key='workflow.global_pause'")=="true"
            finally:stop(p)
        marks=guardlog.read_text().splitlines()
        assert "allow-pg" in marks and "deny-unix" in marks,marks
        assert set(marks)<= {"allow-pg","deny-unix"},marks
        assert (root/".asr-broker-v1").is_file()
        rust_result=verify(rust,initial)
        c=fixture();initial_c={k:snapshot(v[0]) for k,v in c.items()}
        with ThreadPoolExecutor(max_workers=4) as pool:
            counts=list(pool.map(lambda m:run_c(db,m),[REQUEUE,RECLAIM,REQUEUE,RECLAIM]))
        assert counts[0]+counts[2]==ns and counts[1]+counts[3]==nr,counts
        assert run_c(db,REQUEUE)==run_c(db,RECLAIM)==0
        assert verify(c,initial_c)==rust_result
        print("PASS actual guarded paused Rust vs C both lease maintenance paths and concurrent idempotence",flush=True)
        # Shared claim advisory gate and row-level SKIP LOCKED.
        a=seed(source="local",state="running",attempts=1,max_attempts=5,until=EXPIRED,stage="subtitle",workflow_stage="subtitle")
        b=seed(source="local",state="running",attempts=1,max_attempts=5,until=EXPIRED,stage="subtitle",workflow_stage="subtitle")
        with subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                              text=True,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,bufsize=1) as holder:
            holder.stdin.write("BEGIN; SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim')); SELECT 'locked';\n");holder.stdin.flush()
            assert holder.stdout.readline().strip()=="";assert holder.stdout.readline().strip()=="locked"
            with ThreadPoolExecutor(max_workers=1) as pool:
                pending=pool.submit(run_c,db,REQUEUE)
                time.sleep(.5)
                assert not pending.done()
                holder.stdin.write("COMMIT;\n");holder.stdin.flush()
                assert pending.result(timeout=15)==2
            holder.stdin.write(f"BEGIN; UPDATE operation_inbox SET status='running',lease_token=gen_random_uuid(),lease_until={EXPIRED} WHERE id IN ('{a[2]}','{b[2]}'); COMMIT; BEGIN; SELECT id FROM operation_inbox WHERE id='{a[2]}' FOR UPDATE; SELECT 'locked';\n");holder.stdin.flush()
            assert holder.stdout.readline().strip()==a[2];assert holder.stdout.readline().strip()=="locked"
            assert run_c(db,REQUEUE)==1
            holder.stdin.write("COMMIT;\n");holder.stdin.flush()
            assert run_c(db,REQUEUE)==1
            holder.stdin.close();holder.wait(timeout=10)
        assert sql("SELECT count(*) FROM assets")=="0"
        assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
        print("PASS shared claim advisory gate, SKIP LOCKED, zero claim/media",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
