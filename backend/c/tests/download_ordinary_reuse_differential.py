#!/usr/bin/env python3
"""Scoped ordinary registered-asset execution; real Rust next-stage differential."""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
import shutil
from uuid import uuid4
import source_recovery_differential as f
from download_ordinary_claim_differential import seed, sql, lit

def item(root, fixture, source="local", legacy=False, wrong=False, gc=False, absent=False):
    task,flow,job=seed(source=source)
    key=f"{'raw' if legacy else 'v2/raw'}/{task}/source.mp4"
    if source=="youtube":
        sql(f"UPDATE tasks SET source_url='https://youtu.be/0123456789A' WHERE id='{task}'")
    dest=root/key
    if not absent:
        dest.parent.mkdir(parents=True,exist_ok=True)
        shutil.copyfile(fixture,dest)
    sha=hashlib.sha256(fixture.read_bytes()).hexdigest()
    digest="0"*64 if wrong else sha
    size=fixture.stat().st_size
    asset=str(uuid4())
    sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES('{asset}','{task}','video_raw','{key}','{digest}',{size})")
    if gc:
        sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{sha}',{size},'deleting',now())")
    return dict(task=task,flow=flow,job=job,asset=asset,key=key,sha=sha,size=size)

def snap(e):
    t,w,j,a,k=map(e.get,("task","flow","job","asset","key"))
    r=json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT status::text FROM tasks WHERE id='{t}'),
      'flow',(SELECT jsonb_build_array(state,current_stage) FROM vr2_workflows WHERE id='{w}'),
      'job',(SELECT jsonb_build_object('state',state,'attempts',attempts,'result',result,
        'lease_cleared',lease_token IS NULL AND lease_until IS NULL,'finished',finished_at IS NOT NULL,'error',last_error)
        FROM vr2_jobs WHERE id='{j}'),
      'subtitle',(SELECT jsonb_build_object('state',state,'attempts',attempts,'max_attempts',max_attempts,
        'generation',generation,'operation_key',operation_key,'payload',payload)
        FROM vr2_jobs WHERE workflow_id='{w}' AND stage='subtitle'),
      'duration',(SELECT duration_ms FROM assets WHERE id='{a}'),
      'objects',(SELECT jsonb_build_object('state',state,'sha',checksum_sha256,'size',size_bytes,
        'pinned',retain_until>now()+interval '47 hours') FROM storage_objects WHERE storage_key='{k}'),
      'refs',(SELECT count(*) FROM storage_object_refs WHERE owner_id='{w}' AND role='video_raw' AND storage_key='{k}'),
      'event',(SELECT details FROM workflow_events WHERE job_id='{j}' AND kind='job.succeeded')
    )"""))
    return json.loads(json.dumps(r).replace(t,"TASK").replace(w,"WORKFLOW"))

def stop(proc):
    proc.terminate()
    try: proc.communicate(timeout=5)
    except subprocess.TimeoutExpired: proc.kill();proc.communicate()

def wait(pred,seconds=20):
    deadline=time.monotonic()+seconds
    while time.monotonic()<deadline:
        if pred(): return
        time.sleep(.15)
    raise AssertionError("condition timed out")

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="ordinary-raw-reuse-") as tmp:
        root=Path(tmp)
        fixture=root/"fixture.mp4"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=32x32:d=1",
                        "-threads","1","-c:v","mpeg4",str(fixture)],check=True,timeout=20)
        env=dict(f.env_for(root,db),VIDEOROLL_V2_SUBTITLE_SLOTS="1")
        # Prevent Rust trial worker consuming the newly queued subtitle;
        # compare the actual durable download settlement, not subsequent phases.
        seed(stage="subtitle",workflow_stage="subtitle",state="running",
             until="now()+interval '15 minutes'")
        def c_run(e,extra=None):
            return subprocess.run([str(f.C),"download-ordinary-reuse",e["task"],e["flow"]],
               env={**env,**(extra or {})},capture_output=True,text=True,timeout=25)
        for source,legacy in (("local",False),("youtube",False),("local",True)):
            rust=item(root,fixture,source,legacy)
            c=item(root,fixture,source,legacy)
            proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",rust["task"],"--workflow",rust["flow"]],
                                  env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
            try:
                wait(lambda: sql(f"SELECT state FROM vr2_jobs WHERE id='{rust['job']}'")=="succeeded")
                r=snap(rust)
            finally: stop(proc)
            result=c_run(c)
            assert result.returncode==0 and "settled: yes" in result.stdout,result
            s=snap(c)
            assert r==s,(source,legacy,r,s)
            assert s["flow"]==["running","subtitle"] and s["subtitle"]["max_attempts"]==5
            assert s["duration"]==1000 and s["job"]["lease_cleared"]
            assert c_run(c).stdout.strip()=="ordinary download settled: no"
            assert snap(c)==s
        for which in ("wrong","gc"):
            r=item(root,fixture,**{which:True})
            c=item(root,fixture,**{which:True})
            subprocess.run([str(f.RUST),"trial-worker","--task",r["task"],"--workflow",r["flow"]],
                           env=env,capture_output=True,timeout=20)
            assert c_run(c).returncode==0
            rr,cc=snap(r),snap(c)
            for field in ("task","flow","job","subtitle","objects","refs","event"):
                assert rr[field]==cc[field],(which,field,rr[field],cc[field])
            # C verifies/registers/settles atomically, so duration does not
            # leak before GC denial; Rust duration update precedes register.
            assert cc["duration"] is None and cc["subtitle"] is None
        # A valid digest does not imply media can be decoded. Actual Rust
        # failures must release the lease, consume attempt once, and retry
        # (or terminalize at exhaustion), not wait for lease expiry.
        corrupt=root/"corrupt.mp4";corrupt.write_bytes(b"not a media container")
        audio=root/"audio.m4a"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","sine=frequency=400:duration=1",
                        "-threads","1","-c:a","aac",str(audio)],check=True,timeout=20)
        for media in (corrupt,audio):
            for budget in (1,2):
                rust=item(root,media);c=item(root,media)
                for e in (rust,c):
                    sql(f"UPDATE vr2_jobs SET max_attempts={budget} WHERE id='{e['job']}'")
                proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",rust["task"],"--workflow",rust["flow"]],
                                      env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                try:
                    wait(lambda: sql(f"SELECT count(*) FROM vr2_jobs WHERE id='{rust['job']}' AND attempts=1 AND state IN ('pending','failed') AND lease_token IS NULL")=="1")
                    rr=snap(rust)
                finally:stop(proc)
                run=c_run(c)
                assert run.returncode==0,run
                cc=snap(c)
                assert rr==cc,(media,budget,rr,cc)
                for e in (rust,c):
                    if budget==2:
                        assert sql(f"SELECT extract(epoch FROM available_at-updated_at)::integer FROM vr2_jobs WHERE id='{e['job']}'")=="30"
                assert cc["job"]["state"]==("failed" if budget==1 else "pending"),cc
                assert cc["job"]["lease_cleared"] and cc["duration"] is None and cc["subtitle"] is None,cc
                # Distinct task failures intentionally share an error sample;
                # isolate each comparison so circuit breaker doesn't obscure it.
                sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
        absent=item(root,fixture,absent=True)
        assert c_run(absent).stdout.strip()=="ordinary download settled: no"
        assert snap(absent)["job"]["attempts"]==0
        echo=item(root,fixture)
        assert c_run(echo,{"VIDEOROLL_V2_DUBBING_BACKEND":"index-echo"}).stdout.strip()=="ordinary download settled: no"
        assert snap(echo)["job"]["attempts"]==0
        pause=item(root,fixture)
        sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
        assert c_run(pause).stdout.strip()=="ordinary download settled: no"
        assert snap(pause)["job"]["attempts"]==0
        sql("UPDATE app_settings SET value_json='{\"paused\":false}' WHERE key='workflow.global_pause'")
        probe=root/"wait-probe.sh"; ready=root/"probe-ready"; release=root/"probe-release"
        probe.write_text('#!/bin/sh\ntouch "$READY"\nwhile [ ! -f "$RELEASE" ]; do sleep .1; done\nexec ffprobe "$@"\n')
        probe.chmod(0o755)
        for mode in ("pause","lease"):
            e=item(root,fixture)
            ready.unlink(missing_ok=True);release.unlink(missing_ok=True)
            proc=subprocess.Popen([str(f.C),"download-ordinary-reuse",e["task"],e["flow"]],
                env={**env,"VIDEOROLL_V2_FFPROBE":str(probe),"READY":str(ready),"RELEASE":str(release)},
                stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            try:
                wait(lambda: ready.exists())
                if mode=="pause":
                    sql("UPDATE app_settings SET value_json='{\"paused\":true}' WHERE key='workflow.global_pause'")
                else:
                    sql(f"UPDATE vr2_jobs SET lease_token=gen_random_uuid() WHERE id='{e['job']}'")
                    release.touch()
                proc.communicate(timeout=20)
                result=snap(e)
                assert result["subtitle"] is None and result["event"] is None and result["duration"] is None and result["refs"]==0,result
                if mode=="pause":
                    assert result["job"]["state"]=="pending" and result["job"]["attempts"]==0,result
                    sql("UPDATE app_settings SET value_json='{\"paused\":false}' WHERE key='workflow.global_pause'")
                else:
                    assert result["job"]["state"]=="running" and result["job"]["attempts"]==1,result
            finally:
                if proc.poll() is None:stop(proc)
        print("PASS ordinary existing asset: real Rust local/YouTube/legacy workflow subtitle settlement, mismatch and GC failures, replay, pause refund and stale lease")

if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
