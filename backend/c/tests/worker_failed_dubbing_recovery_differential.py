#!/usr/bin/env python3
"""Synthetic post-publish checkpoint admission only; no actual dubbing or publish."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import urlparse
from uuid import uuid4

from worker_failed_subtitle_recovery_differential import f, fixture, exact, sql, lit, STAMP, GUARD

REASON="conflict: nvidia-smi GPU memory query failed: synthetic"
SECOND="conflict: GPU free VRAM is only 0 synthetic"

def make(root,mode):
    item,path,_=fixture(root,"dubbing")
    t,w,j=item
    pub=str(uuid4())
    receipt=str(uuid4())
    reason=SECOND if mode=="second-prefix" else REASON
    config={"post_publish_auto_append":True,"post_publish_p2":pub}
    if mode=="flag-string":config["post_publish_auto_append"]="true"
    if mode=="flag-false":config["post_publish_auto_append"]=False
    if mode=="missing-proof":del config["post_publish_p2"]
    if mode=="wrong-proof":config["post_publish_p2"]=str(uuid4())
    if mode=="nonstring-proof":config["post_publish_p2"]=[pub]
    if mode=="uppercase-proof":config["post_publish_p2"]=pub.upper()
    if mode=="wrong-prefix":reason="prefix "+REASON
    if mode=="boundary-prefix":reason="conflict: nvidia-smi GPU memory query"
    sql(f"""UPDATE tasks SET status='published' WHERE id='{t}';
      UPDATE pipeline_runs SET request_json={lit(json.dumps(config))}::jsonb WHERE id='{w}';
      UPDATE operation_inbox SET last_error={lit(reason)} WHERE id='{j}';
      INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,generation,attempt_count,max_attempts,runtime_engine,available_at)
        VALUES('{pub}','fixture-pub:{pub}','succeeded','{{}}','{w}','{t}','publish',1,1,5,'rust-v2',now());
      INSERT INTO publish_jobs(id,task_id,platform,state,bvid,aid,meta_json,upload_active)
        VALUES('{receipt}','{t}','bilibili','published','BVfixture',1,'{{}}',false);""")
    sub=f"sub/{t}/source.srt"
    srt=root/sub
    srt.parent.mkdir(parents=True)
    if mode=="empty-sub":srt.write_bytes(b"")
    elif mode=="symlink-sub":srt.symlink_to(root/"fixture-target")
    elif mode=="directory-sub":srt.mkdir()
    elif mode!="missing-sub":srt.write_bytes(b"synthetic subtitle")
    if mode!="no-sub":
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','subtitle_srt',{lit(sub)},{STAMP})")
    queries={
        "wrong-task":f"UPDATE tasks SET status='failed' WHERE id='{t}'",
        "bad-publish-stage":f"UPDATE operation_inbox SET stage='render' WHERE id='{pub}'",
        "bad-publish-state":f"UPDATE operation_inbox SET status='failed' WHERE id='{pub}'",
        "null-bvid":f"UPDATE publish_jobs SET bvid=NULL WHERE id='{receipt}'",
        "active-upload":f"UPDATE publish_jobs SET upload_active=true WHERE id='{receipt}'",
        "other-draft":f"INSERT INTO publish_jobs(id,task_id,platform,state,meta_json) VALUES(gen_random_uuid(),'{t}','bilibili','draft','{{}}')",
        "two-published":f"INSERT INTO publish_jobs(id,task_id,platform,state,bvid,meta_json,upload_active) VALUES(gen_random_uuid(),'{t}','bilibili','published','BVfixture2','{{}}',false)",
        # The unified view is evidence on the original publish operation, not another row.
        "append-exists":f"UPDATE operation_inbox SET p2_dubbing_job_id='{j}',p2_aid=1,p2_output_video_key='dummy',p2_title='synthetic',p2_state='queued',p2_attempt=1,p2_created_at=now() WHERE id='{pub}'",
        "latest-sub-missing":f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','subtitle_srt','sub/{t}/new.srt',now())",
        "invalid-config":f"UPDATE pipeline_runs SET request_json=request_json||'{{\"unused\":1e309}}'::jsonb WHERE id='{w}'",
        "stopped":f"UPDATE tasks SET stopped_status='published' WHERE id='{t}'",
        "license":f"UPDATE tasks SET source_license='unknown' WHERE id='{t}'",
    }
    if mode in queries:sql(queries[mode])
    return item,path,srt,reason

def state(item):
    current=exact(item)
    t,w,j=item
    current["append"]=json.loads(sql(f"SELECT coalesce(jsonb_agg(to_jsonb(a) ORDER BY publish_job_id),'[]') FROM vr2_bilibili_p2_appends a WHERE task_id='{t}'"))
    current["other_ops"]=json.loads(sql(f"SELECT coalesce(jsonb_agg(to_jsonb(o) ORDER BY id),'[]') FROM operation_inbox o WHERE task_id='{t}' AND id<>'{j}'"))
    return current

def run(env,item,rust,subtitle=False):
    args=[str(f.RUST),"recover-failed-media","--job",item[2]] if rust else [str(f.C),"recover-failed-subtitle" if subtitle else "recover-failed-dubbing",item[2]]
    return subprocess.run(args,env=env,text=True,capture_output=True,timeout=40)

def verify(item,before,reason):
    after=state(item)
    want=before.copy()
    def changed(name,**fields):
        v=want[name].copy()
        assert after[name]["updated_at"]!=v["updated_at"]
        v.update(updated_at=after[name]["updated_at"],**fields)
        want[name]=v
    changed("flow",state="running",error_message=None)
    changed("job",status="pending",attempt_count=0,last_error=None,finished_at=None,available_at=after["job"]["available_at"])
    want["events"]=before["events"]+[["job.operator_recovered",{"stage":"dubbing","previous_attempts":5,"previous_error":reason}]]
    assert after==want,(after,want)
    return after

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-dubbing-checkpoint-") as tmp:
        root=Path(tmp);(root/"fixture-target").write_bytes(b"synthetic target")
        src=root/"guard.c";src.write_text(GUARD);so=root/"guard.so";glog=root/"guard.log"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),RUST_LOG="warn")
        good={"normal","second-prefix","boundary-prefix"}
        modes=sorted(good)+["flag-string","flag-false","missing-proof","wrong-proof","nonstring-proof","uppercase-proof","wrong-prefix","wrong-task",
          "bad-publish-stage","bad-publish-state","null-bvid","active-upload","other-draft","two-published","append-exists","latest-sub-missing",
          "no-sub","missing-sub","empty-sub","symlink-sub","directory-sub","invalid-config","stopped","license"]
        for mode in modes:
            for rust in (True,False):
                item,path,srt,reason=make(root,mode);before=state(item)
                if mode=="normal" and not rust:
                    assert run(env,item,False,subtitle=True).returncode!=0 and state(item)==before
                p=run(env,item,rust)
                assert (p.returncode==0)==(mode in good),(mode,rust,p.stdout,p.stderr)
                if mode in good:
                    after=verify(item,before,reason)
                    assert run(env,item,rust).returncode!=0 and state(item)==after
                    assert path.read_bytes()==b"synthetic input" and srt.read_bytes()==b"synthetic subtitle"
                else:assert state(item)==before,(mode,rust)
        print("PASS",len(modes),"paired post-publish checkpoint cases, exact immutable publication/task/mirror/assets and replay refusals",flush=True)
        item,path,srt,reason=make(root,"normal")
        sql(f"UPDATE operation_inbox SET last_error={lit(reason)}||repeat('x',65536) WHERE id='{item[2]}'")
        before=state(item);p=run(env,item,False)
        assert p.returncode!=0 and "safe receipt bound" in p.stderr and state(item)==before
        p=run(env,item,True);assert p.returncode==0,(p.stdout,p.stderr)
        verify(item,before,reason+"x"*65536)
        print("PASS oversize error conservative hold; original Rust admits exact full receipt",flush=True)
        for rust in (True,False):
            item,path,srt,reason=make(root,"normal");before=state(item)
            sql(f"""CREATE FUNCTION reject_dubbing_event() RETURNS trigger LANGUAGE plpgsql AS $$
              BEGIN IF NEW.job_id='{item[2]}' THEN RAISE EXCEPTION 'fixture event failure'; END IF; RETURN NEW; END $$;
              CREATE TRIGGER reject_dubbing_event BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION reject_dubbing_event()""")
            try:assert run(env,item,rust).returncode!=0 and state(item)==before
            finally:sql("DROP TRIGGER reject_dubbing_event ON workflow_events; DROP FUNCTION reject_dubbing_event()")
            with ThreadPoolExecutor(max_workers=4) as pool:results=list(pool.map(lambda _:run(env,item,rust),range(4)))
            assert sum(p.returncode==0 for p in results)==1,[(p.stdout,p.stderr) for p in results]
            verify(item,before,reason)
        marks=glog.read_text().splitlines()
        assert "allow-pg" in marks and set(marks)<={"allow-pg","deny-unix"},marks
        print("PASS atomic event rollback and four-way exact-once recovery in both runtimes; no actual worker or external calls",flush=True)

if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
