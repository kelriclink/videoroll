#!/usr/bin/env python3
"""Scoped standalone publish lease quarantine, never calls a publisher."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
from download_ordinary_claim_differential import BINARY,seed,sql,lit
from download_ordinary_next_differential import setting
from download_ordinary_reuse_differential import wait,stop
from worker_exhausted_differential import GUARD

EXPIRED="'2000-01-01T00:00:00Z'"
LIVE="'2099-01-01T00:00:00Z'"
DETAILS={"recovery":"unknown","error":"native publish lease expired; confirm external Bilibili archive manually",
         "native_bilibili":True,"confirmed":False,"verify_platform_before_retry":True}
MODE="quarantine-publish-scoped"

def entry(*,mapping=None,response=None,receipt_state="submitting",inbox_owner="rust-v2",platform="bilibili",
          batch=False,**opts):
    kwargs=dict(source="local",stage="publish",workflow_stage="publish",state="running",
                until=EXPIRED,attempts=1,task_state="publishing")
    kwargs.update(opts)
    t,w,j=seed(**kwargs)
    sql(f"UPDATE operation_inbox SET operation_key='vr2:{w}:publish:1',lease_owner='c-bilibili-v1' WHERE id='{j}'")
    p=None;b=None
    if mapping:
        p=str(uuid4())
        cfg={"bilibili_direct_v1":{"publish_job_id":p}} if mapping=="direct" else {"bilibili_auto_job_id":p}
        sql(f"UPDATE vr2_workflows SET configuration={lit(json.dumps(cfg))}::jsonb WHERE id='{w}'")
        if batch:
            b=str(uuid4())
            sql(f"INSERT INTO publish_batches(id,task_id,state,expected_targets) VALUES('{b}','{t}','active','[{{\"platform\":\"bilibili\"}}]')")
        response_sql="NULL" if response is None else lit(json.dumps(response))+"::jsonb"
        sql(f"INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,meta_json,response_json,upload_active,"
            f" upload_progress,lease_owner,lease_until,heartbeat_at,operation_key) VALUES('{p}','{t}',"
            f"{lit(b) if b else 'NULL'},{lit(platform)},{lit(receipt_state)},'{{\"snapshot\":true}}',{response_sql},true,"
            f"77,'rust-v2',{LIVE},now(),'publish-job:{p}')")
        sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,lease_owner,lease_until,result_json)"
            f" VALUES(gen_random_uuid(),'publish-job:{p}','python','processing',{lit(inbox_owner)},{LIVE},'{{\"previous\":1}}')")
    return t,w,j,p,b

def fixture():
    cases={}
    def add(label,expected=True,**opts):
        e=entry(**opts);cases[label]=(e,expected);return e
    add("unmapped")
    add("direct-object",mapping="direct",response={"fixture":1})
    add("auto-scalar",mapping="auto",response=["old"])
    add("direct-null",mapping="direct")
    add("different-inbox-owner",mapping="direct",inbox_owner="python")
    add("already-published",mapping="direct",receipt_state="published")
    add("different-platform",mapping="auto",platform="douyin")
    add("paused",workflow_state="paused",mapping="direct")
    add("python-task-owner",owner="python",mapping="direct")
    t,w,j,p,b=add("stale-awaiting",state="awaiting",until="NULL")
    sql(f"UPDATE vr2_jobs SET updated_at={EXPIRED} WHERE id='{j}'")
    add("live",False,until=LIVE)
    add("null",False,until="NULL")
    add("fresh-awaiting",False,state="awaiting",until="NULL")
    t,w,j,p,b=add("native-batch-ticket",False,state="awaiting",until="NULL")
    sql(f"UPDATE vr2_jobs SET external_ticket='native-batch:fixture',updated_at={EXPIRED} WHERE id='{j}'")
    add("pending",False,state="pending",until="NULL")
    return cases

def snapshot(e):
    t,w,j,p,b=e
    return json.loads(sql(f"""SELECT jsonb_build_object(
        'task',(SELECT jsonb_build_array(status,error_code,error_message) FROM tasks WHERE id='{t}'),
        'flow',(SELECT jsonb_build_array(state,last_error) FROM vr2_workflows WHERE id='{w}'),
        'job',(SELECT jsonb_build_array(state,attempts,lease_token IS NOT NULL,lease_until,
                    last_error,finished_at IS NOT NULL) FROM vr2_jobs WHERE id='{j}'),
        'receipt',(SELECT jsonb_build_array(state,response_json,upload_active,upload_progress,
                    lease_owner,lease_until,heartbeat_at IS NOT NULL,finished_at IS NOT NULL,meta_json,external_id,external_url)
                    FROM publish_jobs WHERE id={lit(p) if p else 'NULL'}::uuid),
        'inbox',(SELECT jsonb_build_array(status,result_json,lease_owner,lease_until,completed_at IS NOT NULL)
                    FROM operation_inbox WHERE operation_key='publish-job:{p}'),
        'events',(SELECT coalesce(jsonb_agg(jsonb_build_array(kind,details) ORDER BY created_at),'[]')
                    FROM workflow_events WHERE job_id='{j}'),
        'batch',(SELECT jsonb_build_array(state,finished_at,cleanup_enqueued_at)
                    FROM publish_batches WHERE id={lit(b) if b else 'NULL'}::uuid))"""))

def verify(cases,initial):
    result={}
    for k,(e,expected) in cases.items():
        old=initial[k];now=snapshot(e)
        if expected:
            job=old["job"].copy();job[0]="unknown";job[2]=False;job[3]=None
            job[4]="publish ownership expired; external outcome must be verified"
            assert now["job"]==job,(k,now,old)
            assert now["flow"]==(["unknown","publish outcome unconfirmed"]
                                  if old["flow"][0]=="running" else old["flow"]),k
            assert now["events"]==[["publish.unknown",{"reason":"lease_expired"}]],k
            changed=old["receipt"] and k not in ("already-published","different-platform")
            if changed:
                receipt=old["receipt"].copy();response=receipt[1]
                receipt[0]="unknown";receipt[1]=DETAILS if response is None else {
                    **(response if isinstance(response,dict) else {}),"previous_response":response,**DETAILS}
                receipt[2]=False;receipt[4]=receipt[5]=None;receipt[6]=receipt[7]=True
                assert now["receipt"]==receipt,(k,now,old)
                inbox=old["inbox"].copy()
                if inbox[2]=="rust-v2":
                    inbox=["completed",{"previous_result":inbox[1],**DETAILS},None,None,True]
                assert now["inbox"]==inbox,k
                task=old["task"] if k=="python-task-owner" else ["failed","PUBLISH_OUTCOME_UNKNOWN",
                    "Bilibili outcome uncertain: verify the archive on the platform before retry"]
                assert now["task"]==task,(k,now,old)
            else:
                assert now["receipt"]==old["receipt"] and now["inbox"]==old["inbox"] and now["task"]==old["task"],(k,now,old)
        else:assert now==old,(k,now,old)
        result[k]=now
    return result

def run_c(db):
    return tuple(map(int,subprocess.check_output([str(BINARY),MODE,db],text=True,timeout=40).split()))

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-publish-quarantine-") as tmp:
        root=Path(tmp);(root/".asr-broker-v1").write_text("fixture disables broker directory")
        guard=root/"guard.c";guard.write_text(GUARD);so=root/"guard.so"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(guard),"-o",str(so)],check=True)
        setting("workflow.global_pause",{"paused":True})
        setting("youtube.settings",{"home_scan_enabled":False})
        setting("storage.retention",{"days":0})
        rust=fixture();initial={k:snapshot(v[0]) for k,v in rust.items()}
        n=sum(v[1] for v in rust.values());log=root/"rust-worker.log";guardlog=root/"guard.log"
        env=dict(f.env_for(root,db),VIDEOROLL_V2_REMOTE_RENDER="true",
                 VIDEOROLL_V2_SOURCE_SCANNER="false",VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP="false",
                 VIDEOROLL_V2_DUBBING_BACKEND="",LD_PRELOAD=str(so),
                 GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(guardlog),RUST_LOG="warn")
        assert sql("SELECT value_json->>'paused' FROM app_settings WHERE key='workflow.global_pause'")=="true"
        with log.open("wb") as stream:
            p=subprocess.Popen([str(f.RUST),"worker"],env=env,stdout=stream,stderr=stream)
            try:
                wait(lambda:sql("SELECT count(*) FROM workflow_events WHERE kind='publish.unknown'")==str(n),seconds=30)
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
        # Production C must not adopt foreign/paused workflows or mutate an
        # ambiguous reservation. Rust historically quarantines these too.
        deferred={"different-inbox-owner","already-published","different-platform"}
        guarded=deferred|{"paused","python-task-owner"}
        for key in guarded:
            c[key]=(c[key][0],False)
        with ThreadPoolExecutor(max_workers=4) as pool:
            counts=list(pool.map(lambda _:run_c(db),range(4)))
        assert sum(x[0] for x in counts)==n-len(guarded) and all(x[1]==len(deferred) for x in counts),counts
        assert run_c(db)==(0,len(deferred))
        c_result=verify(c,initial_c)
        assert all(c_result[k]==rust_result[k] for k in c if k not in guarded)
        print("PASS actual scoped Rust/C standalone quarantine, previous receipts and Python inbox, concurrent idempotence",flush=True)
        # Deliberately unsupported batch: full candidate rollback, even
        # when linked original receipt is already published.
        for state in ("submitting","published"):
            q=entry(mapping="direct",batch=True,receipt_state=state,response={"retain":True})
            before=snapshot(q)
            assert run_c(db)==(0,len(deferred)+(1 if state=="submitting" else 2))
            assert snapshot(q)==before
        # Trigger fails final audit insert: rollback task, workflow, Job,
        # original publish receipt and Python operation atomically.
        q=entry(mapping="auto",response={"rollback":True});before=snapshot(q)
        sql(f"""CREATE FUNCTION fail_quarantine_event() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN IF NEW.job_id='{q[2]}' AND NEW.kind='publish.unknown'
            THEN RAISE EXCEPTION 'fixture final audit failure'; END IF; RETURN NEW; END $$;
            CREATE TRIGGER fail_quarantine_event BEFORE INSERT ON workflow_events
            FOR EACH ROW EXECUTE FUNCTION fail_quarantine_event()""")
        assert subprocess.run([str(BINARY),MODE,db],capture_output=True,timeout=40).returncode==1
        assert snapshot(q)==before
        sql("DROP TRIGGER fail_quarantine_event ON workflow_events; DROP FUNCTION fail_quarantine_event()")
        assert run_c(db)==(1,len(deferred)+2)
        assert snapshot(q)["job"][0]=="unknown"
        assert sql("SELECT count(*) FROM assets")=="0"
        assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
        assert sql("SELECT count(*) FROM outbox_events")=="0"
        print("PASS batch defer entire untouched, failed event transaction rollback/retry, zero claim/media/outbox",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
