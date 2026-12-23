#!/usr/bin/env python3
"""Ordinary empty-file proof failures; never overwrite historical bytes."""
from pathlib import Path
import subprocess
import tempfile

import source_recovery_differential as f
from download_ordinary_claim_differential import sql
from download_ordinary_next_differential import setting,events,retire
from download_ordinary_tick_differential import tick
from download_ordinary_reuse_differential import item,snap,wait,stop

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-ordinary-zero-") as tmp:
        root=Path(tmp);media=root/"fixture.mp4"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=32x32:d=1",
            "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
        # Neither proof rejection nor scoped no-overwrite defer can launch
        # media/metadata fetch or probe. A local marker makes that observable.
        forbidden=root/"forbidden.sh"
        forbidden.write_text("#!/bin/sh\nprintf hit > \"$MARKER\"\nexit 3\n")
        forbidden.chmod(0o700)
        setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
        for source,proof,budget,legacy in (("local","valid",1,False),("local","null",2,True),
                 ("local","invalid",1,False),("youtube","null",1,False),("youtube","invalid",2,True)):
            results=[]
            for backend in ("rust","c"):
                setting("workflow.global_pause",{"paused":False})
                row=item(root,media,source=source,legacy=legacy)
                e=(row["task"],row["flow"],row["job"]);dest=root/row["key"]
                dest.write_bytes(b"");before=dest.stat()
                if proof!="valid":
                    value="NULL" if proof=="null" else f.literal("z"*64)
                    sql(f"UPDATE assets SET sha256={value} WHERE id='{row['asset']}'")
                sql(f"UPDATE operation_inbox SET max_attempts={budget} WHERE id='{e[2]}'")
                marker=root/(e[0]+".forbidden")
                env=dict(f.env_for(root,db),VIDEOROLL_V2_FFPROBE=str(forbidden),
                         VIDEOROLL_V2_YT_DLP=str(forbidden),MARKER=str(marker))
                if backend=="rust":
                    p=subprocess.Popen([str(f.RUST),"trial-worker","--task",e[0],"--workflow",e[1]],
                        env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                    try:
                        wait(lambda:sql(f"SELECT (attempts=1 AND state IN ('failed','pending') AND lease_token IS NULL)::text FROM vr2_jobs WHERE id='{e[2]}'")=="true")
                    finally:stop(p)
                else:
                    # Previously scoped reuse was correctly a no-op; still is.
                    p=subprocess.run([str(f.C),"download-ordinary-reuse",e[0],e[1]],env=env,
                         capture_output=True,text=True,timeout=15)
                    assert p.returncode==0 and "settled: no" in p.stdout and events(e)==0
                    if source=="local" and proof=="valid":
                        p=subprocess.run([str(f.C),"download-ordinary-run",e[0],e[1]],env=env,
                             capture_output=True,text=True,timeout=15)
                        assert p.returncode==0,p
                    else:tick(env,True,False)
                s=snap(row)
                expected=("conflict: local task has no registered video_raw; upload it before starting"
                          if proof=="valid" else "conflict: missing registered source has no verified checksum")
                assert s["job"]["error"]==expected and s["job"]["attempts"]==1 and s["job"]["lease_cleared"],s
                assert s["job"]["state"]==("failed" if budget==1 else "pending"),s
                assert s["subtitle"] is None and s["objects"] is None and s["event"] is None
                assert events(e)==1 and not marker.exists()
                assert dest.read_bytes()==b"" and dest.stat().st_ino==before.st_ino
                assert sql(f"SELECT count(*) FROM assets WHERE id='{row['asset']}' AND storage_key='{row['key']}'")=="1"
                results.append(s)
                if budget==2:retire(e)
            assert results[0]==results[1],(source,proof,budget,legacy,results)

        # Valid YouTube proof and empty native path: Rust may attempt remote
        # replacement and even overwrite canonical output. Do not claim that
        # unsafe behavior. Explicit migration-only refund, no file mutation.
        row=item(root,media,source="youtube");e=(row["task"],row["flow"],row["job"])
        dest=root/row["key"];dest.write_bytes(b"");before=dest.stat()
        marker=root/"deferred.forbidden"
        env=dict(f.env_for(root,db),VIDEOROLL_V2_FFPROBE=str(forbidden),
                 VIDEOROLL_V2_YT_DLP=str(forbidden),MARKER=str(marker))
        setting("workflow.global_pause",{"paused":False})
        tick(env,True,False)
        assert sql(f"SELECT status||':'||attempt_count||':'||(lease_token IS NULL AND lease_until IS NULL)::text FROM operation_inbox WHERE id='{e[2]}'")=="pending:0:true"
        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{e[2]}' AND kind='job.ordinary_scope_deferred'")=="1"
        assert not marker.exists() and dest.read_bytes()==b"" and dest.stat().st_ino==before.st_ino
        print("PASS ordinary zero file: five actual Rust/C proof failure cases, retry/terminal, no probe/download, known-proof YouTube safe defer")
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
