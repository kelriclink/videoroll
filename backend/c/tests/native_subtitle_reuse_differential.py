#!/usr/bin/env python3
"""Narrow historical legacy SRT reuse settlement; guarded actual Rust, no render/model."""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
from native_subtitle_lease_differential import BINARY,seed,claim,sql,release,setting,GUARD

TEXT=b"1\n00:00:00,000 --> 00:00:01,000\nsynthetic SRT only\n"
SHA=hashlib.sha256(TEXT).hexdigest()
CFG={"auto_publish":False,"auto_dub_p2":False,"auto_publish_platforms":[],"subtitle":{"youtube_subtitle_mode":"off"}}
def fixture(root,registry=False,config=None):
    t,w,j=seed(cfg=config or CFG,generation=2,workflow_generation=2,task_state="downloaded")
    prior,oldflow,asset=map(str,(uuid4(),uuid4(),uuid4()))
    key=f"sub/{t}/historical.srt";raw=f"raw/{t}/unread-source.mp4";log=f"log/{t}/subtitle_{j}.log"
    old_op=f"vr2:{oldflow}:subtitle:1";op=f"ordinary-test:{j}"
    request={"input":{"type":"storage","key":raw},"artifacts":{"historical":True},"preserve":"fixture"}
    receipt={"srt_key":key,"reused":True}
    sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{oldflow}','{t}',1,'succeeded','cleanup','{{}}');
      INSERT INTO operation_inbox(id,operation_key,status,request_json,result_json,workflow_id,task_id,stage,generation,runtime_engine)
        VALUES('{prior}','{old_op}','succeeded','{{}}','{json.dumps(receipt)}','{oldflow}','{t}','subtitle',1,'rust-v2');
      INSERT INTO subtitle_jobs(id,task_id,status,operation_key,progress,request_json,logs_key,error_message)
        VALUES('{prior}','{t}','succeeded','{old_op}',100,'{{}}',NULL,NULL),
        ('{j}','{t}','queued','{op}',73,'{json.dumps(request)}','{log}','prior mirror error');
      INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
        VALUES('{asset}','{t}','subtitle_srt','{key}','{SHA}',{len(TEXT)}),
        (gen_random_uuid(),'{t}','video_raw','{raw}',NULL,NULL),
        (gen_random_uuid(),'{t}','log','{log}','{SHA}',{len(TEXT)});
      UPDATE vr2_jobs SET last_error='prior native error' WHERE id='{j}'""")
    for k in (key,log):
        path=root/k;path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(TEXT)
    if registry:sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        f" VALUES('{key}','{SHA}',{len(TEXT)},'live',now()+interval '2 days')")
    return dict(ids=(t,w,j),prior=prior,asset=asset,key=key,raw=raw,op=op,log=log,root=root)
def start(db,x):
    t,w,j=x["ids"]
    got=claim(db,x["ids"])
    assert got.get("claimed"),(got,sql(f"SELECT to_jsonb(j)::text FROM vr2_jobs j WHERE id='{j}'"),
        sql("SELECT value_json FROM app_settings WHERE key='workflow.global_pause'"))
    token=got["lease_token"]
    # Stage start is deliberately outside this migration; synthesize only
    # the exact current legacy mirror attached to its native claimed lease.
    sql(f"UPDATE subtitle_jobs s SET status='running',lease_owner=j.lease_token::text,lease_until=j.lease_until,"
        f" heartbeat_at=now(),error_message=NULL FROM vr2_jobs j WHERE s.id=j.id AND j.id='{j}'")
    return token
def complete(db,x,token,*,key=None,prior=None,generation=2):
    return subprocess.run([str(BINARY),"complete-srt",db,*x["ids"],token,str(generation),x["op"],
        prior or x["prior"],key or x["key"],str(x["root"])],capture_output=True,text=True,timeout=20)
def normalize(x,value):
    t,w,j=x["ids"]
    return json.loads(json.dumps(value).replace(t,"TASK").replace(w,"FLOW").replace(j,"JOB"))
def snap(x):
    t,w,j=x["ids"]
    result=json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT jsonb_build_array(status,error_code,error_message) FROM tasks WHERE id='{t}'),
      'flow',(SELECT jsonb_build_array(state,current_stage,configuration,last_error) FROM vr2_workflows WHERE id='{w}'),
      'job',(SELECT jsonb_build_array(state,attempts,max_attempts,result,last_error,lease_token IS NULL,lease_until IS NULL,finished_at IS NOT NULL)
        FROM vr2_jobs WHERE id='{j}'),
      'mirror',(SELECT jsonb_build_array(status,progress,request_json,logs_key,error_message,lease_owner IS NULL,
         lease_until IS NULL,heartbeat_at IS NULL) FROM subtitle_jobs WHERE id='{j}'),
      'render',(SELECT jsonb_build_array(state,attempts,max_attempts,payload,operation_key,lease_token IS NULL,lease_until IS NULL)
        FROM vr2_jobs WHERE workflow_id='{w}' AND stage='render'),
      'events',(SELECT COALESCE(jsonb_agg(details ORDER BY id),'[]') FROM workflow_events WHERE job_id='{j}' AND kind='job.succeeded'),
      'claimed',(SELECT count(*) FROM workflow_events WHERE workflow_id='{w}' AND kind='job.claimed'),
      'dubbing',(SELECT count(*) FROM vr2_jobs WHERE workflow_id='{w}' AND stage='dubbing')
      )"""))
    return normalize(x,result)
def exact(x):
    t,w,j=x["ids"]
    return sql(f"""SELECT jsonb_build_object(
      'task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
      'flows',(SELECT jsonb_agg(to_jsonb(f) ORDER BY id) FROM vr2_workflows f WHERE task_id='{t}'),
      'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j WHERE task_id='{t}'),
      'mirrors',(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM subtitle_jobs s WHERE task_id='{t}'),
      'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a WHERE task_id='{t}'),
      'registry',(SELECT to_jsonb(o) FROM storage_objects o WHERE storage_key='{x["key"]}'),
      'events',(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM workflow_events e WHERE workflow_id='{w}'),
      'pause',(SELECT to_jsonb(v) FROM app_settings v WHERE key='workflow.global_pause'))::text""")
def rust_run(env,x):
    t,w,j=x["ids"]
    # Pause inside the exact original success transaction, before a
    # subsequent scoped poll could claim Render. No real render starts.
    sql(f"""CREATE FUNCTION fixture_pause_success() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.job_id='{j}' AND NEW.kind='job.succeeded' THEN
        UPDATE app_settings SET value_json='{{"paused":true}}' WHERE key='workflow.global_pause';
        END IF; RETURN NEW; END $$;
        CREATE TRIGGER fixture_pause_success AFTER INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_pause_success()""")
    proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",t,"--workflow",w],
        env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    try:
        for _ in range(150):
            if sql(f"SELECT state FROM vr2_jobs WHERE id='{j}'")=="succeeded":break
            if proc.poll() is not None:raise AssertionError(proc.communicate())
            time.sleep(.1)
        else:raise AssertionError(("Rust reuse did not complete",sql(f"SELECT to_jsonb(j)::text FROM vr2_jobs j WHERE id='{j}'")))
        assert sql("SELECT value_json->>'paused' FROM app_settings WHERE key='workflow.global_pause'")=="true"
        assert sql(f"SELECT state FROM vr2_jobs WHERE workflow_id='{w}' AND stage='render'")=="pending"
        return snap(x)
    finally:
        if proc.poll() is None:proc.terminate()
        try:proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:proc.kill();proc.communicate(timeout=5)
        sql("DROP TRIGGER fixture_pause_success ON workflow_events; DROP FUNCTION fixture_pause_success()")
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-historical-srt-reuse-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD)
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),
                 VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false",
                 VIDEOROLL_V2_ASR_ENDPOINT="http://127.0.0.1:1/audio/transcriptions")
        setting("subtitle.auto_profile",{"auto_dub_p2":False,"auto_publish":False,"auto_publish_platforms":[]})
        for reg in (False,True):
            setting("workflow.global_pause",{"paused":False})
            r,c=fixture(root,reg),fixture(root,reg);rr=rust_run(env,r)
            assert "deny-" not in glog.read_text(),glog.read_text()
            setting("workflow.global_pause",{"paused":False})
            token=start(db,c);p=complete(db,c,token)
            assert p.returncode==0,p.stderr
            cc=snap(c);assert cc==rr,(rr,cc)
            assert cc["task"]==["downloaded",None,None] and cc["flow"][1]=="render"
            assert cc["job"][0]=="succeeded" and cc["job"][3]=={"srt_key":"sub/TASK/historical.srt","reused":True}
            assert cc["render"]==["pending",0,5,{},"vr2:FLOW:render:2",True,True]
            assert cc["claimed"]==1 and cc["dubbing"]==0 and len(cc["events"])==1
            before=exact(c);assert complete(db,c,token).returncode==0
            assert exact(c)==before and (root/c["key"]).read_bytes()==TEXT
        print("PASS guarded real Rust/C historical SRT reuse success, exact prior/current mirror and receipt, Task untouched and only pending Render; registered/unregistered proof, replay",flush=True)
        # Failed evidence checks must leave the native claim and original
        # mirrors/history entirely untouched. No synthetic raw file exists.
        for mode in ("sha","size","missing","symlink","registry","registry_sha","latest","prior","prior_mirror","prior_active","prior_paused","prior_unknown","render_collision",
                     "mirror","mirror_expiry","raw","operation","stale","expiry","pause","owner",
                     "generation","parallel","dubbing","profile_dub","platform","special"):
            config={k:v for k,v in CFG.items() if k!="auto_dub_p2"} if mode=="profile_dub" else None
            x=fixture(root,registry=mode.startswith("registry"),config=config)
            try:token=start(db,x)
            except AssertionError as e:raise AssertionError((mode,e)) from e
            t,w,j=x["ids"]
            if mode=="sha":sql(f"UPDATE assets SET sha256=repeat('f',64) WHERE id='{x['asset']}'")
            elif mode=="size":sql(f"UPDATE assets SET size_bytes=size_bytes+1 WHERE id='{x['asset']}'")
            elif mode=="missing":(root/x["key"]).unlink()
            elif mode=="symlink":
                path=root/x["key"];path.unlink();path.symlink_to(root/x["log"])
            elif mode=="registry":sql(f"UPDATE storage_objects SET state='deleting' WHERE storage_key='{x['key']}'")
            elif mode=="registry_sha":sql(f"UPDATE storage_objects SET checksum_sha256=repeat('f',64) WHERE storage_key='{x['key']}'")
            elif mode=="latest":sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','subtitle_srt','sub/{t}/new.srt',now()+interval '1 hour')")
            elif mode=="prior":sql(f"UPDATE vr2_jobs SET result='{{}}' WHERE id='{x['prior']}'")
            elif mode=="prior_mirror":sql(f"UPDATE subtitle_jobs SET status='failed' WHERE id='{x['prior']}'")
            elif mode in ("prior_active","prior_paused","prior_unknown"):
                state={"prior_active":"running","prior_paused":"paused","prior_unknown":"unknown"}[mode]
                sql(f"UPDATE vr2_workflows SET state='{state}' WHERE id=(SELECT workflow_id FROM vr2_jobs WHERE id='{x['prior']}')")
            elif mode=="render_collision":
                sql(f"INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,status,request_json,result_json,attempt_count,max_attempts,runtime_engine)"
                    f" VALUES(gen_random_uuid(),'{w}','{t}','render',2,'vr2:{w}:render:2','pending','{{\"unverified\":true}}','{{\"result\":1}}',0,5,'rust-v2')")
            elif mode=="mirror":sql(f"UPDATE subtitle_jobs SET lease_owner='other' WHERE id='{j}'")
            elif mode=="mirror_expiry":sql(f"UPDATE subtitle_jobs SET lease_until=now()-interval '1 second' WHERE id='{j}'")
            elif mode=="raw":sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','video_raw','raw/{t}/new.mp4',now()+interval '1 hour')")
            elif mode=="operation":sql(f"UPDATE vr2_jobs SET operation_key='wrong:{j}' WHERE id='{j}'")
            elif mode=="stale":token=str(uuid4())
            elif mode=="expiry":release(x["ids"])
            elif mode=="pause":sql(f"UPDATE vr2_workflows SET state='paused' WHERE id='{w}'")
            elif mode=="owner":sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{t}'")
            elif mode=="generation":sql(f"UPDATE vr2_workflows SET generation=3 WHERE id='{w}'")
            elif mode=="parallel":sql(f"UPDATE vr2_workflows SET configuration=configuration||'{{\"parallel_youdub\":true}}' WHERE id='{w}'")
            elif mode=="dubbing":sql(f"UPDATE vr2_workflows SET configuration=configuration||'{{\"dubbing\":{{\"enabled\":true}}}}' WHERE id='{w}'")
            elif mode=="profile_dub":setting("subtitle.auto_profile",{"auto_dub_p2":True})
            elif mode=="platform":sql(f"UPDATE vr2_workflows SET configuration=configuration||'{{\"auto_publish_platforms\":null}}' WHERE id='{w}'")
            elif mode=="special":sql(f"UPDATE vr2_workflows SET configuration=configuration||'{{\"selective_retranslate\":{{}}}}' WHERE id='{w}'")
            before=exact(x);p=complete(db,x,token);assert p.returncode!=0 and exact(x)==before,(mode,p.stderr)
            release(x["ids"])
            if mode=="profile_dub":setting("subtitle.auto_profile",{"auto_dub_p2":False,"auto_publish":False,"auto_publish_platforms":[]})
        # Hold only the immutable historical asset row through lease expiry.
        # Job/Task/Workflow and current mirror locks have been acquired:
        # the final wall clock recheck must prevent any false completion.
        x=fixture(root);token=start(db,x);t,w,j=x["ids"]
        sql(f"UPDATE vr2_jobs SET lease_until=clock_timestamp()+interval '8 seconds' WHERE id='{j}'")
        before=exact(x)
        holder=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,bufsize=1)
        pending=None
        try:
            holder.stdin.write(f"BEGIN; SELECT id FROM assets WHERE id='{x['asset']}' FOR UPDATE; SELECT 'LOCKED';\n")
            holder.stdin.flush();assert holder.stdout.readline().strip()==x["asset"];assert holder.stdout.readline().strip()=="LOCKED"
            pending=subprocess.Popen([str(BINARY),"complete-srt",db,*x["ids"],token,"2",x["op"],x["prior"],x["key"],str(root)],
                                     stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            for _ in range(40):
                if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock'"
                       " AND query LIKE 'SELECT sha256,size_bytes::text,storage_key FROM assets%')")=="t":break
                assert pending.poll() is None;time.sleep(.1)
            else:raise AssertionError("SRT completion did not wait on historical asset row")
            assert sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t"
            while sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t":time.sleep(.1)
            holder.stdin.write("COMMIT;\\q\n");holder.stdin.flush();holder.wait(timeout=5);assert holder.returncode==0
            out,err=pending.communicate(timeout=10);assert pending.returncode!=0,(out,err)
            assert exact(x)==before
        finally:
            if holder.poll() is None:holder.terminate();holder.wait(timeout=5)
            if pending and pending.poll() is None:pending.kill();pending.communicate(timeout=5)
        print("PASS actual unchanged historical asset row-lock wait crosses native lease expiry, no mutation",flush=True)
        x=fixture(root);token=start(db,x);t,w,j=x["ids"];before=exact(x)
        sql(f"""CREATE FUNCTION reject_srt_success() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.job_id='{j}' AND NEW.kind='job.succeeded' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END $$;
          CREATE TRIGGER reject_srt_success BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION reject_srt_success()""")
        try:assert complete(db,x,token).returncode!=0 and exact(x)==before
        finally:sql("DROP TRIGGER reject_srt_success ON workflow_events; DROP FUNCTION reject_srt_success()")
        with ThreadPoolExecutor(max_workers=4) as pool:values=list(pool.map(lambda _:complete(db,x,token),range(4)))
        assert all(p.returncode==0 for p in values),values
        assert len(snap(x)["events"])==1
        print("PASS latest/checksum/size/path/registry/prior/current receipt and lease/owner/generation gates, unsupported auto-dub/parallel, atomic rollback and duplicate completion",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
