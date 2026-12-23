#!/usr/bin/env python3
"""Dormant subtitle failure settlement: real guarded Rust missing-raw path."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
from native_subtitle_lease_differential import BINARY,seed,claim,mirror,mirror_state,row,sql,release,setting,GUARD

def op(x):return "ordinary-test:"+x[2]
def fail(db,x,token,message,*,key=None,generation=1):
    return subprocess.run([str(BINARY),"fail",db,*x,token,str(generation),key or op(x),message],
                          capture_output=True,text=True,timeout=20)
def snap(x):
    t,w,j=x
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT jsonb_build_array(status,error_code,error_message) FROM tasks WHERE id='{t}'),
      'flow',(SELECT jsonb_build_array(state,current_stage,last_error) FROM vr2_workflows WHERE id='{w}'),
      'job',(SELECT jsonb_build_object('state',state,'attempts',attempts,'max',max_attempts,'lease',lease_until IS NOT NULL,
        'token',lease_token IS NOT NULL,'finished',finished_at IS NOT NULL,'error',last_error,
        'delay',extract(epoch FROM available_at-updated_at)::integer,'payload',payload,'result',result) FROM vr2_jobs WHERE id='{j}'),
      'mirror',(SELECT jsonb_build_array(status,error_message,lease_owner IS NOT NULL,lease_until IS NOT NULL,
        heartbeat_at IS NOT NULL,progress,request_json,logs_key) FROM subtitle_jobs WHERE id='{j}'),
      'event',(SELECT COALESCE(jsonb_agg(details ORDER BY created_at,id),'[]') FROM workflow_events WHERE job_id='{j}' AND kind='job.failed_attempt')
      )"""))
def snapshot_exact(x):
    t,w,j=x
    return sql(f"""SELECT jsonb_build_object('tasks',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
      'flows',(SELECT to_jsonb(w) FROM vr2_workflows w WHERE id='{w}'),
      'jobs',(SELECT to_jsonb(j) FROM operation_inbox j WHERE id='{j}'),
      'mirror',(SELECT to_jsonb(s) FROM subtitle_jobs s WHERE id='{j}'),
      'events',(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM workflow_events e WHERE job_id='{j}'),
      'pause',(SELECT to_jsonb(v) FROM app_settings v WHERE key='workflow.global_pause'))::text""")
def setup(x,with_mirror=True,wrong_op=False):
    t,w,j=x
    sql(f"UPDATE vr2_jobs SET payload='{{\"resume\":true}}',result='{{\"checkpoint\":\"durable-proof\"}}' WHERE id='{j}'")
    if with_mirror:
        mirror(x,str(uuid4()),op="different:"+j if wrong_op else None,status="succeeded")
        sql(f"UPDATE subtitle_jobs SET progress=73,request_json='{{\"artifacts\":{{\"segments_key\":\"fixture\"}}}}',"
            f" logs_key='fixture-log',heartbeat_at='2026-01-01',error_message='prior error' WHERE id='{j}'")
def wait_for_failure(env,x):
    p=subprocess.Popen([str(f.RUST),"trial-worker","--task",x[0],"--workflow",x[1]],
                       env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    try:
        for _ in range(150):
            if sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{x[2]}' AND kind='job.failed_attempt'")=="1":break
            if p.poll() is not None:raise AssertionError(p.communicate())
            time.sleep(.1)
        else:raise AssertionError("original failure not settled")
        return snap(x)
    finally:
        if p.poll() is None:p.terminate()
        try:p.communicate(timeout=5)
        except subprocess.TimeoutExpired:p.kill();p.communicate(timeout=5)
def pause_summary():
    value=json.loads(sql("SELECT value_json::text FROM app_settings WHERE key='workflow.global_pause'"))
    return (value.get("paused"),value.get("stage"),value.get("count"),
        [(s["stage"],s["fingerprint"]) for s in value.get("samples",[])])
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-fail-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD)
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),
                 VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false")
        message=None
        for budget,attempts,kind,task_state in ((1,0,"normal","created"),(2,0,"normal","created"),
                (8,5,"wrong_op","created"),(1,0,"missing","published")):
            setting("workflow.global_pause",{"paused":False})
            kw=dict(max_attempts=budget,attempts=attempts,task_state=task_state)
            r,c=seed(**kw),seed(**kw)
            for x in (r,c):setup(x,kind!="missing",kind=="wrong_op")
            rr=wait_for_failure(env,r);message=rr["job"]["error"]
            assert "raw video is missing for transcription" in message
            rs=pause_summary();setting("workflow.global_pause",{"paused":False})
            token=claim(db,c)["lease_token"];p=fail(db,c,token,message)
            assert p.returncode==0,p.stderr
            cc=snap(c)
            assert cc==rr,(kind,rr,cc)
            assert pause_summary()==rs
            assert cc["job"]["result"]=={"checkpoint":"durable-proof"}
            assert not cc["job"]["lease"] and not cc["job"]["token"]
            expected="failed" if attempts+1>=budget else "pending"
            assert cc["job"]["state"]==expected
            assert cc["job"]["delay"]==15*(2**min(attempts+1,5))
            before=snapshot_exact(c)
            assert fail(db,c,token,message).returncode!=0 and snapshot_exact(c)==before
        print("PASS real Rust/C ordinary missing-raw terminal/retry, bounded backoff, published protection, legacy mirror/receipt and replay fence",flush=True)
        # Repeated distinct task failures within the same window refund only
        # the triggering attempt and pause globally. Compare actual original
        # and C series separately (not a fabricated fingerprint oracle).
        series=[]
        for mode in ("rust","c"):
            setting("workflow.global_pause",{"paused":False});res=[]
            for i in range(3):
                x=seed(max_attempts=1);setup(x)
                if mode=="rust":value=wait_for_failure(env,x)
                else:
                    token=claim(db,x)["lease_token"]
                    p=fail(db,x,token,message);assert p.returncode==0,p.stderr
                    value=snap(x)
                res.append((value,pause_summary()))
            series.append(res)
        assert series[0]==series[1],series
        trip=series[1][-1][0]
        assert trip["job"]["attempts"]==0 and trip["job"]["delay"]==0 and trip["job"]["state"]=="pending"
        assert trip["mirror"][0]=="queued" and trip["flow"][0]=="running" and trip["event"][0]["auto_paused"]
        assert "deny-" not in glog.read_text()
        setting("workflow.global_pause",{"paused":False})
        print("PASS actual circuit breaker parity: three tasks, exact samples, trigger refund and no false terminal state",flush=True)
        # Stale or superseded ownership: no state, mirror, event or pause changes.
        for mode in ("token","expire","paused","canceled","generation","operation","cursor","foreign"):
            x=seed();setup(x);token=claim(db,x)["lease_token"]
            if mode=="token":token=str(uuid4())
            if mode=="expire":release(x)
            if mode=="paused":sql(f"UPDATE vr2_workflows SET state='paused' WHERE id='{x[1]}'")
            if mode=="canceled":sql(f"UPDATE tasks SET status='canceled' WHERE id='{x[0]}'")
            if mode=="generation":sql(f"UPDATE vr2_workflows SET generation=2 WHERE id='{x[1]}'")
            if mode=="operation":sql(f"UPDATE vr2_jobs SET operation_key='different:{x[2]}' WHERE id='{x[2]}'")
            if mode=="cursor":sql(f"UPDATE vr2_workflows SET current_stage='render' WHERE id='{x[1]}'")
            if mode=="foreign":sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{x[0]}'")
            before=snapshot_exact(x);p=fail(db,x,token,message)
            assert p.returncode!=0 and "stale stage failure ignored" in p.stderr and snapshot_exact(x)==before,(mode,p.stderr)
            release(x)
        # A holder takes only a Job row lock (no UPDATE), preserving the
        # original row and snapshot. The failing caller's SELECT reaches
        # that lock while the lease is active and resumes after expiry.
        x=seed();setup(x);token=claim(db,x)["lease_token"]
        sql(f"UPDATE vr2_jobs SET lease_until=clock_timestamp()+interval '8 seconds' WHERE id='{x[2]}'")
        before=snapshot_exact(x)
        holder=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,bufsize=1)
        pending=None
        try:
            holder.stdin.write(f"BEGIN; SELECT id FROM operation_inbox WHERE id='{x[2]}' FOR UPDATE; SELECT 'LOCKED';\n")
            holder.stdin.flush()
            assert holder.stdout.readline().strip()==x[2]
            assert holder.stdout.readline().strip()=="LOCKED"
            pending=subprocess.Popen([str(BINARY),"fail",db,*x,token,"1",op(x),message],
                                     stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            for _ in range(40):
                if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock'"
                       " AND query LIKE 'SELECT attempts::text,max_attempts::text FROM vr2_jobs WHERE%')")=="t":break
                assert pending.poll() is None
                time.sleep(.1)
            else:raise AssertionError("failure caller never waited on claimed row")
            assert sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{x[2]}'")=="t"
            while sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{x[2]}'")=="t":
                time.sleep(.1)
            holder.stdin.write("COMMIT;\\q\n");holder.stdin.flush()
            holder.wait(timeout=5);assert holder.returncode==0
            out,err=pending.communicate(timeout=10)
            assert pending.returncode!=0 and "stale stage failure ignored" in err,(out,err)
            assert snapshot_exact(x)==before,"expired lock waiter mutated job, mirror, event or circuit"
        finally:
            if holder.poll() is None:holder.terminate();holder.wait(timeout=5)
            if pending and pending.poll() is None:pending.kill();pending.communicate(timeout=5)
        print("PASS unchanged job row-lock waiter crosses lease expiry, rejects with no mutation",flush=True)
        x=seed();setup(x);token=claim(db,x)["lease_token"]
        before=snapshot_exact(x)
        sql(f"""CREATE FUNCTION reject_failure() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.job_id='{x[2]}' AND NEW.kind='job.failed_attempt' THEN RAISE EXCEPTION 'fixture failure event rollback'; END IF; RETURN NEW; END $$;
          CREATE TRIGGER reject_failure BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION reject_failure()""")
        try:
            p=fail(db,x,token,message);assert p.returncode!=0 and snapshot_exact(x)==before,p.stderr
        finally:sql("DROP TRIGGER reject_failure ON workflow_events; DROP FUNCTION reject_failure()")
        # One and only one caller may settle the same active lease.
        with ThreadPoolExecutor(max_workers=4) as pool:results=list(pool.map(lambda _:fail(db,x,token,message),range(4)))
        assert sum(p.returncode==0 for p in results)==1,results
        assert len(snap(x)["event"])==1
        # Original Rust cuts by Unicode scalar count, not UTF-8 byte count.
        setting("workflow.global_pause",{"paused":False})
        x=seed();setup(x);token=claim(db,x)["lease_token"];msg="汉🙂"*1100
        assert fail(db,x,token,msg).returncode==0
        s=snap(x)
        assert s["job"]["error"]==msg[:2000] and s["flow"][2]==msg[:2000] and s["mirror"][1]==msg[:2000]
        assert s["task"][2]==msg[:1000] and s["event"][0]["error"]==msg[:800]
        # Use the actual C-returned WorkItem identity, not reconstructed DB IDs.
        # A full-width 255-character operation key occupies 1020 UTF-8 bytes.
        setting("workflow.global_pause",{"paused":False})
        x=seed();setup(x);key="🙂"*255
        sql(f"UPDATE vr2_jobs SET operation_key='{key}' WHERE id='{x[2]}';"
            f"UPDATE subtitle_jobs SET operation_key='{key}' WHERE id='{x[2]}'")
        p=subprocess.run([str(BINARY),"claim-fail",db,*x[:2],message],capture_output=True,text=True,timeout=20)
        assert p.returncode==0,p.stderr
        assert snap(x)["job"]["state"]=="failed" and snap(x)["mirror"][0]=="failed"
        print("PASS stale/canceled/generation/operation fences, concurrent once-only settlement, full rollback and UTF-8 character/actual claim identity limits",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
