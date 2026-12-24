#!/usr/bin/env python3
"""Explicit original Rust/C operator recovery, synthetic media and disposable DB."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import urlparse

import source_recovery_differential as f
from download_ordinary_claim_differential import seed, sql, lit
from worker_reboot_recovery_differential import snapshot
from worker_exhausted_differential import GUARD

EXHAUSTED="stage attempt budget exhausted after worker lease expiry"
TRANSLATION="stage is not available: translation is not a JSON object"
STAMP="'2001-01-01T00:00:00Z'"

def fixture(root,mode):
    stage="dubbing" if mode=="dubbing" else "subtitle"
    item=seed(source="local",state="failed",attempts=5,max_attempts=5,
              task_state="failed",workflow_state="failed",stage=stage,workflow_stage=stage)
    t,w,j=item
    reason=TRANSLATION if mode=="translation" else EXHAUSTED
    sql(f"""UPDATE tasks SET error_code='prior',error_message='old error',updated_at={STAMP} WHERE id='{t}';
      UPDATE pipeline_runs SET error_message='old flow error',updated_at={STAMP} WHERE id='{w}';
      UPDATE operation_inbox SET last_error={lit(reason)},finished_at={STAMP},heartbeat_at={STAMP},lease_owner='old',
       updated_at={STAMP},available_at={STAMP} WHERE id='{j}';
      INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at,error_message,updated_at)
        VALUES('{j}','{t}','{'queued' if mode=='queued-mirror' else 'failed'}','unrelated','old',{STAMP},{STAMP},'old mirror error',{STAMP})""")
    key=f"raw/{t}/source.mp4"
    path=root/key;path.parent.mkdir(parents=True)
    if mode=="directory":path.mkdir()
    elif mode=="symlink":path.symlink_to(root/"fixture-target")
    elif mode=="empty":path.write_bytes(b"")
    elif mode!="missing":path.write_bytes(b"synthetic input")
    if mode=="bad-key":key=f"raw/{t}/../bad"
    if mode!="no-asset":
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes,created_at) VALUES(gen_random_uuid(),'{t}','video_raw',{lit(key)},'{('0'*64)}',999,{STAMP})")
    if mode=="latest-missing":
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','video_raw','raw/{t}/missing-new.mp4',now())")
    mutations={
        "lease-token":f"UPDATE operation_inbox SET lease_token=gen_random_uuid() WHERE id='{j}'",
        "lease-until":f"UPDATE operation_inbox SET lease_until=now() WHERE id='{j}'",
        "attempts":f"UPDATE operation_inbox SET attempt_count=4 WHERE id='{j}'",
        "wrong-state":f"UPDATE operation_inbox SET status='pending' WHERE id='{j}'",
        "wrong-flow":f"UPDATE pipeline_runs SET state='paused' WHERE id='{w}'",
        "wrong-stage":f"UPDATE pipeline_runs SET current_stage='render' WHERE id='{w}'",
        "generation":f"UPDATE pipeline_runs SET generation=2 WHERE id='{w}'",
        "newer":f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES(gen_random_uuid(),'{t}',2,'failed','subtitle')",
        "active-sibling":f"INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,generation,attempt_count,max_attempts,runtime_engine,available_at) VALUES(gen_random_uuid(),'fixture-sibling:{j}','pending','{{}}','{w}','{t}','render',1,0,5,'rust-v2',now())",
        "python":f"UPDATE tasks SET runtime_owner='python' WHERE id='{t}'",
        "stopped":f"UPDATE tasks SET stopped_status='downloaded' WHERE id='{t}'",
        "license":f"UPDATE tasks SET source_license='unknown' WHERE id='{t}'",
        "wrong-task-status":f"UPDATE tasks SET status='downloaded' WHERE id='{t}'",
        "wrong-error":f"UPDATE operation_inbox SET last_error={lit(EXHAUSTED+'!')} WHERE id='{j}'",
        "published-job":f"INSERT INTO publish_jobs(id,task_id,platform,state,meta_json) VALUES(gen_random_uuid(),'{t}','bilibili','draft','{{}}')",
        "publish-batch":f"INSERT INTO publish_batches(id,task_id,state,expected_targets) VALUES(gen_random_uuid(),'{t}','active','[{{\"platform\":\"bilibili\"}}]')",
    }
    if mode in mutations:sql(mutations[mode])
    configs={"opaque-config":'[null,0.125,{"unknown":[true,"opaque"]}]',
             "invalid-number":'{"unused":1e309}', "invalid-depth":"["*128+"0"+"]"*128,
             "invalid-before-eligibility":'{"unused":1e309}'}
    if mode in configs:
        sql(f"UPDATE pipeline_runs SET request_json={lit(configs[mode])}::jsonb WHERE id='{w}'")
        if mode=="invalid-before-eligibility":sql(f"UPDATE operation_inbox SET last_error='incorrect' WHERE id='{j}'")
    return item,path,reason

def exact(item):
    s=snapshot(item)
    s["assets"]=json.loads(sql(f"SELECT coalesce(jsonb_agg(to_jsonb(a) ORDER BY a.id),'[]') FROM assets a WHERE task_id='{item[0]}'"))
    s["publish"]=json.loads(sql(f"SELECT jsonb_build_object('jobs',(SELECT coalesce(jsonb_agg(to_jsonb(p) ORDER BY p.id),'[]') FROM publish_jobs p WHERE task_id='{item[0]}'),'batches',(SELECT coalesce(jsonb_agg(to_jsonb(b) ORDER BY b.id),'[]') FROM publish_batches b WHERE task_id='{item[0]}'))"))
    return s

def run(env,item,rust=False):
    args=[str(f.RUST),"recover-failed-media","--job",item[2]] if rust else [str(f.C),"recover-failed-subtitle",item[2]]
    return subprocess.run(args,env=env,text=True,capture_output=True,timeout=40)

def verify(item,before,reason,mode):
    after=exact(item)
    want=before.copy()
    def changed(name,**fields):
        v=want[name].copy()
        assert after[name]["updated_at"]!=v["updated_at"]
        v.update(updated_at=after[name]["updated_at"],**fields)
        want[name]=v
    changed("task",status="downloaded",error_code=None,error_message=None)
    changed("flow",state="running",error_message=None)
    changed("job",status="pending",attempt_count=0,last_error=None,finished_at=None,available_at=after["job"]["available_at"])
    if mode!="queued-mirror":
        changed("mirror",status="queued",error_message=None,lease_owner=None,lease_until=None,heartbeat_at=None)
    want["events"]=before["events"]+[["job.operator_recovered",{"stage":"subtitle","previous_attempts":5,"previous_error":reason}]]
    assert after==want,(mode,after,want)
    return after

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-operator-recovery-") as tmp:
        root=Path(tmp);(root/"fixture-target").write_bytes(b"synthetic target")
        src=root/"guard.c";src.write_text(GUARD);so=root/"guard.so";glog=root/"guard.log"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),RUST_LOG="warn")
        good={"exhausted","translation","queued-mirror","opaque-config"}
        modes=["exhausted","translation","queued-mirror","dubbing","missing","directory","symlink","empty","bad-key","no-asset","latest-missing",
               "lease-token","lease-until","attempts","wrong-state","wrong-flow","wrong-stage","generation","newer","active-sibling","python",
               "stopped","license","wrong-task-status","wrong-error","published-job","publish-batch","opaque-config","invalid-number","invalid-depth","invalid-before-eligibility"]
        for mode in modes:
            for rust in (True,False):
                item,path,reason=fixture(root,mode);before=exact(item)
                p=run(env,item,rust)
                assert (p.returncode==0)==(mode in good),(mode,rust,p.stdout,p.stderr)
                if mode in good:
                    after=verify(item,before,reason,mode)
                    assert run(env,item,rust).returncode!=0
                    assert exact(item)==after and path.read_bytes()==b"synthetic input"
                else:
                    assert exact(item)==before,(mode,rust)
                    if mode.startswith("invalid-"):
                        assert ("configuration" if rust else "configuration cannot decode") in p.stderr,p.stderr
        print("PASS 31 actual paired Rust/C operator admission cases; exact field delta, immutable asset/publication evidence and replay refusal",flush=True)
        # Intentional fail-closed difference near f64 boundary, no write:
        # Rust Value can represent this finite opaque number, C holds it.
        item,path,reason=fixture(root,"exhausted")
        near='{"opaque":1.5e308}'
        sql(f"UPDATE pipeline_runs SET request_json={lit(near)}::jsonb WHERE id='{item[1]}'")
        before=exact(item);p=run(env,item)
        assert p.returncode!=0 and "safe decode proof" in p.stderr and exact(item)==before
        p=run(env,item,True);assert p.returncode==0,(p.stdout,p.stderr)
        verify(item,before,reason,"exhausted")
        print("PASS near-f64 opaque Value is conservatively held by C without mutation",flush=True)
        # Inject event failure separately against each real command, then
        # remove trigger and allow exactly one successful retry.
        for rust in (True,False):
            item,path,reason=fixture(root,"exhausted");before=exact(item)
            sql(f"""CREATE FUNCTION reject_operator_event() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN IF NEW.job_id='{item[2]}' AND NEW.kind='job.operator_recovered' THEN RAISE EXCEPTION 'fixture operator event failure'; END IF; RETURN NEW; END $$;
              CREATE TRIGGER reject_operator_event BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION reject_operator_event()""")
            try:
                p=run(env,item,rust);assert p.returncode!=0 and exact(item)==before,(p.stdout,p.stderr)
            finally:sql("DROP TRIGGER reject_operator_event ON workflow_events; DROP FUNCTION reject_operator_event()")
            assert run(env,item,rust).returncode==0
            verify(item,before,reason,"exhausted")
        print("PASS actual Rust/C event failure rolls back all parents/job/mirror",flush=True)
        for rust in (True,False):
            item,path,reason=fixture(root,"exhausted");before=exact(item)
            with ThreadPoolExecutor(max_workers=4) as pool:ps=list(pool.map(lambda _:run(env,item,rust),range(4)))
            assert sum(p.returncode==0 for p in ps)==1,[(p.stdout,p.stderr) for p in ps]
            verify(item,before,reason,"exhausted")
        marks=glog.read_text().splitlines()
        assert "allow-pg" in marks and set(marks)<={"allow-pg","deny-unix"},marks
        print("PASS four-way exact-once recovery in each runtime, no actual workers/models/network",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
