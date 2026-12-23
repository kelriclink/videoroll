#!/usr/bin/env python3
"""Dormant subtitle defer/suspend, guarded original pause and typed ENOSPC oracle."""
import json
from pathlib import Path
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
from native_subtitle_lease_differential import BINARY,seed,claim,mirror,sql,release,setting,GUARD
from native_subtitle_failure_differential import op,setup,snapshot_exact,pause_summary

# Intercept only the exact synthetic native startup log directory. No raw
# file, decoder, ASR, provider or child process is reached.
DISK_GUARD=GUARD+r"""
#include <string.h>
#include <sys/stat.h>
static int inject_dir(const char *path){
    const char *target=getenv("VR_TEST_FAIL_LOG_DIR");
    if(target&&path&&!strcmp(path,target)){
        mark("fixture-enospc\n",15);errno=ENOSPC;return 1;
    }
    return 0;
}
int mkdir(const char *p,mode_t mode){
    if(inject_dir(p))return -1;
    return (int)syscall(SYS_mkdirat,AT_FDCWD,p,mode);
}
int mkdirat(int fd,const char*p,mode_t mode){
    if(inject_dir(p))return -1;
    return (int)syscall(SYS_mkdirat,fd,p,mode);
}
"""
REASONS=(None,"ASR GPU admission waiting","GPU not ready","upstream connection unavailable",
         "subtitle provider temporarily unavailable","disk space unavailable")
def defer(db,x,token,kind,*,key=None,generation=1):
    return subprocess.run([str(BINARY),"defer",db,*x,token,str(generation),key or op(x),str(kind)],
                          capture_output=True,text=True,timeout=20)
def fixture(**kw):
    x=seed(**kw);setup(x)
    sql(f"UPDATE subtitle_jobs SET status='running' WHERE id='{x[2]}';"
        f"UPDATE operation_inbox SET last_error='prior native error',lease_owner='prior owner',finished_at='2026-01-01' WHERE id='{x[2]}'")
    return x
def snap(x):
    t,w,j=x
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT jsonb_build_array(status,error_code,error_message) FROM tasks WHERE id='{t}'),
      'flow',(SELECT jsonb_build_array(state,current_stage,last_error) FROM vr2_workflows WHERE id='{w}'),
      'job',(SELECT jsonb_build_object('state',status,'attempts',attempt_count,'max',max_attempts,
        'lease',lease_until IS NOT NULL,'token',lease_token IS NOT NULL,'owner',lease_owner IS NOT NULL,
        'finished',finished_at::text,'error',last_error,'delay',extract(epoch FROM available_at-updated_at)::integer,
        'payload',request_json,'result',result_json) FROM operation_inbox WHERE id='{j}'),
      'mirror',(SELECT jsonb_build_array(status,error_message,lease_owner IS NOT NULL,lease_until IS NOT NULL,
        heartbeat_at IS NOT NULL,progress,request_json,logs_key) FROM subtitle_jobs WHERE id='{j}'),
      'events',(SELECT COALESCE(jsonb_agg(jsonb_build_array(kind,details) ORDER BY created_at,id),'[]')
        FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.global_paused','job.infrastructure_deferred'))
      )"""))
def check(x,kind,initial_attempts=0):
    s=snap(x);job=s["job"]
    assert job["state"]=="pending" and job["attempts"]==initial_attempts
    assert not job["lease"] and not job["token"] and not job["owner"]
    assert job["error"]==(REASONS[kind] if kind else "prior native error")
    assert job["delay"]==(60 if kind else 0) and job["finished"].startswith("2026-01-01")
    assert job["payload"]=={"resume":True} and job["result"]=={"checkpoint":"durable-proof"}
    assert s["task"]==["created",None,None] and s["flow"]==["running","subtitle",None]
    assert s["mirror"]==["queued","prior error",False,False,False,73,{"artifacts":{"segments_key":"fixture"}},"fixture-log"]
    assert s["events"]==[["job.infrastructure_deferred" if kind else "job.global_paused",
                          {"stage":"subtitle","reason":REASONS[kind]}]]
    return s
def rust_run(env,x,kind):
    p=subprocess.Popen([str(f.RUST),"trial-worker","--task",x[0],"--workflow",x[1]],
                       env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    expected="job.infrastructure_deferred" if kind else "job.global_paused"
    try:
        for _ in range(160):
            if sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{x[2]}' AND kind='{expected}'")=="1":break
            if p.poll() is not None:raise AssertionError(p.communicate())
            time.sleep(.1)
        else:
            raise AssertionError(("original defer missing",sql(f"SELECT to_jsonb(j)::text FROM vr2_jobs j WHERE id='{x[2]}'")))
        return check(x,kind,initial_attempts=1)
    finally:
        if p.poll() is None:p.terminate()
        try:p.communicate(timeout=5)
        except subprocess.TimeoutExpired:p.kill();p.communicate(timeout=5)
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-native-subtitle-defer-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(DISK_GUARD)
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),
                 GUARD_LOG=str(glog),VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false")
        for kind in (0,5):
            setting("workflow.global_pause",{"paused":False})
            r,c=fixture(attempts=1,max_attempts=2),fixture(attempts=1,max_attempts=2)
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{r[0]}','video_raw','fixture-not-a-real-file')")
            if kind==0:
                # Force cooperative pause after actual claim. A slow local
                # raw-key query gives the immediate pause check deterministic
                # time to win; no raw media access or child invocation.
                sql(f"""CREATE FUNCTION fixture_pause_claim() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN IF NEW.job_id='{r[2]}' AND NEW.kind='job.claimed' THEN
                  UPDATE app_settings SET value_json='{{"paused":true}}' WHERE key='workflow.global_pause';
                END IF; RETURN NEW; END $$;
                CREATE TRIGGER fixture_pause_claim AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_pause_claim();
                ALTER TABLE assets RENAME TO fixture_assets;
                CREATE FUNCTION fixture_slow_raw_key(text) RETURNS text LANGUAGE plpgsql STABLE AS $$
                BEGIN IF current_query() LIKE 'SELECT storage_key FROM assets%' THEN
                  PERFORM pg_sleep(3); RAISE EXCEPTION 'fixture stops before raw media access';
                END IF; RETURN $1; END $$;
                CREATE VIEW assets AS SELECT id,task_id,kind,fixture_slow_raw_key(storage_key) AS storage_key,
                  sha256,size_bytes,duration_ms,created_at FROM fixture_assets""")
                try:rr=rust_run(env,r,kind)
                finally:
                    sql("DROP TRIGGER fixture_pause_claim ON workflow_events; DROP FUNCTION fixture_pause_claim(); DROP VIEW assets; DROP FUNCTION fixture_slow_raw_key(text); ALTER TABLE fixture_assets RENAME TO assets")
            else:
                rr=rust_run(dict(env,VR_TEST_FAIL_LOG_DIR=str(root/"log"/r[0])),r,kind)
                assert "fixture-enospc" in glog.read_text(),glog.read_text()
            rs=pause_summary()
            setting("workflow.global_pause",{"paused":False})
            token=claim(db,c)["lease_token"]
            if kind==0:setting("workflow.global_pause",{"paused":True})
            p=defer(db,c,token,kind);assert p.returncode==0,p.stderr
            assert check(c,kind,initial_attempts=1)==rr
            assert pause_summary()==rs
            before=snapshot_exact(c);p=defer(db,c,token,kind)
            assert p.returncode!=0 and snapshot_exact(c)==before
        assert "deny-" not in glog.read_text(),glog.read_text()
        print("PASS real guarded Rust/C global pause and native startup ENOSPC deferral, exact refund/checkpoint/delay/mirror/circuit and replay",flush=True)
        # Remaining original typed reasons are tested at the dormant
        # settlement boundary only. No actual GPU/model/upstream activity.
        for kind in (1,2,3,4):
            setting("workflow.global_pause",{"paused":False})
            x=fixture();token=claim(db,x)["lease_token"];p=defer(db,x,token,kind)
            assert p.returncode==0,p.stderr;check(x,kind)
            paused,stage,count,samples=pause_summary()
            assert not paused
            if kind==2:assert not samples
            else:assert len(samples)==1 and samples[0][0]=="subtitle"
        # GPU admission wait must never enter circuit, while typed provider
        # availability from distinct tasks trips after three and all refund.
        for kind in (2,4):
            setting("workflow.global_pause",{"paused":False})
            for i in range(3):
                x=fixture();token=claim(db,x)["lease_token"];assert defer(db,x,token,kind).returncode==0
                check(x,kind)
            paused,stage,count,samples=pause_summary()
            if kind==2:assert not paused and not samples
            else:assert paused and stage=="subtitle" and count==3
        setting("workflow.global_pause",{"paused":False})
        for kind in (0,5):
            for mode in ("token","expiry","paused","cancel","generation","operation","cursor","wrong_owner"):
                x=fixture();token=claim(db,x)["lease_token"]
                if mode=="token":token=str(uuid4())
                if mode=="expiry":release(x)
                if mode=="paused":sql(f"UPDATE vr2_workflows SET state='paused' WHERE id='{x[1]}'")
                if mode=="cancel":sql(f"UPDATE tasks SET status='canceled' WHERE id='{x[0]}'")
                if mode=="generation":sql(f"UPDATE vr2_workflows SET generation=2 WHERE id='{x[1]}'")
                if mode=="operation":sql(f"UPDATE vr2_jobs SET operation_key='different:{x[2]}' WHERE id='{x[2]}'")
                if mode=="cursor":sql(f"UPDATE vr2_workflows SET current_stage='render' WHERE id='{x[1]}'")
                if mode=="wrong_owner":sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{x[0]}'")
                before=snapshot_exact(x);p=defer(db,x,token,kind)
                assert p.returncode!=0 and "pause lease no longer owned" in p.stderr and snapshot_exact(x)==before,mode
                release(x)
        # Mirror with a different operation identity or non-running status
        # is left completely untouched, even though native refund succeeds.
        for mode in ("operation","status","task"):
            x=fixture();token=claim(db,x)["lease_token"]
            if mode=="operation":sql(f"UPDATE subtitle_jobs SET operation_key='wrong:{x[2]}' WHERE id='{x[2]}'")
            if mode=="status":sql(f"UPDATE subtitle_jobs SET status='succeeded' WHERE id='{x[2]}'")
            if mode=="task":
                other=seed();sql(f"UPDATE subtitle_jobs SET task_id='{other[0]}' WHERE id='{x[2]}'")
            before=sql(f"SELECT to_jsonb(s)::text FROM subtitle_jobs s WHERE id='{x[2]}'")
            assert defer(db,x,token,0).returncode==0
            assert before==sql(f"SELECT to_jsonb(s)::text FROM subtitle_jobs s WHERE id='{x[2]}'")
        # A blocked original Job lock can pass the first predicate before
        # expiry: the UPDATE is evaluated again after the lock is acquired.
        x=fixture();token=claim(db,x)["lease_token"]
        sql(f"UPDATE vr2_jobs SET lease_until=clock_timestamp()+interval '8 seconds' WHERE id='{x[2]}'")
        before=snapshot_exact(x)
        holder=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,bufsize=1)
        pending=None
        try:
            holder.stdin.write(f"BEGIN; SELECT id FROM operation_inbox WHERE id='{x[2]}' FOR UPDATE; SELECT 'LOCKED';\n")
            holder.stdin.flush();assert holder.stdout.readline().strip()==x[2];assert holder.stdout.readline().strip()=="LOCKED"
            pending=subprocess.Popen([str(BINARY),"defer",db,*x,token,"1",op(x),"5"],
                                     stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            for _ in range(40):
                if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock'"
                    " AND query LIKE 'SELECT id FROM vr2_jobs WHERE task_id=%')")=="t":break
                assert pending.poll() is None;time.sleep(.1)
            else:raise AssertionError("deferral didn't wait on Job row")
            assert sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{x[2]}'")=="t"
            while sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{x[2]}'")=="t":time.sleep(.1)
            holder.stdin.write("COMMIT;\\q\n");holder.stdin.flush();holder.wait(timeout=5);assert holder.returncode==0
            out,err=pending.communicate(timeout=10)
            assert pending.returncode!=0 and "pause lease no longer owned" in err,(out,err)
            assert snapshot_exact(x)==before
        finally:
            if holder.poll() is None:holder.terminate();holder.wait(timeout=5)
            if pending and pending.poll() is None:pending.kill();pending.communicate(timeout=5)
        # Rust suspend does not take the admission advisory; infrastructure
        # sampling must wait for the same advisory as claims/failures.
        setting("workflow.global_pause",{"paused":False})
        suspended,infra=fixture(),fixture()
        st,dt=claim(db,suspended)["lease_token"],claim(db,infra)["lease_token"]
        holder=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,bufsize=1)
        pending=None
        try:
            holder.stdin.write("BEGIN; WITH l AS (SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))) SELECT 'LOCKED' FROM l;\n")
            holder.stdin.flush();assert holder.stdout.readline().strip()=="LOCKED"
            assert defer(db,suspended,st,0).returncode==0;check(suspended,0)
            pending=subprocess.Popen([str(BINARY),"defer",db,*infra,dt,"1",op(infra),"5"],
                                     stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            for _ in range(40):
                if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock' AND wait_event='advisory'"
                       " AND query LIKE 'SELECT pg_advisory_xact_lock%')")=="t":break
                assert pending.poll() is None;time.sleep(.1)
            else:raise AssertionError("infrastructure deferral didn't wait on admission advisory")
            assert snap(infra)["job"]["state"]=="running"
            holder.stdin.write("COMMIT;\\q\n");holder.stdin.flush();holder.wait(timeout=5);assert holder.returncode==0
            out,err=pending.communicate(timeout=10);assert pending.returncode==0,(out,err);check(infra,5)
        finally:
            if holder.poll() is None:holder.terminate();holder.wait(timeout=5)
            if pending and pending.poll() is None:pending.kill();pending.communicate(timeout=5)
        setting("workflow.global_pause",{"paused":False})
        # Event rejection rolls back refund, mirror and circuit atomically.
        x=fixture();token=claim(db,x)["lease_token"];before=snapshot_exact(x)
        assert defer(db,x,token,99).returncode!=0 and snapshot_exact(x)==before
        sql(f"""CREATE FUNCTION reject_deferral() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.job_id='{x[2]}' AND NEW.kind='job.infrastructure_deferred' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END $$;
        CREATE TRIGGER reject_deferral BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION reject_deferral()""")
        try:assert defer(db,x,token,5).returncode!=0 and snapshot_exact(x)==before
        finally:sql("DROP TRIGGER reject_deferral ON workflow_events; DROP FUNCTION reject_deferral()")
        with ThreadPoolExecutor(max_workers=4) as pool:results=list(pool.map(lambda _:defer(db,x,token,5),range(4)))
        assert sum(p.returncode==0 for p in results)==1
        check(x,5)
        print("PASS typed allowlist and GPU exclusion, stale/owner/mirror, active post-lock expiry, atomic rollback and concurrent once-only refund",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
