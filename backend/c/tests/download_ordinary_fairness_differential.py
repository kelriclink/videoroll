#!/usr/bin/env python3
"""Real subprocess pipe flood cannot starve Worker pause, lease or exit drain."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

import source_recovery_differential as f
from download_ordinary_claim_differential import sql
from download_ordinary_next_differential import setting,events,retire
from download_ordinary_run_differential import setup,snapshot
from download_ordinary_reuse_differential import wait,stop

FAKE=r"""#!/usr/bin/env python3
import json,os,pathlib,sys,time
args=sys.argv[1:];assert "-o" in args
out=pathlib.Path(args[args.index("-o")+1].replace("%(ext)s","mp4"))
out.with_suffix(".mp4.part").write_bytes(b"retained partial")
mode=os.environ["MODE"];ready=pathlib.Path(os.environ["READY"])
pids=[]
def writer(fd):
    if mode=="held-partial":
        if fd==1:
            os.write(1,b"vr2|123|246|NA|NA|NA|50%")
            time.sleep(5)
        os._exit(0)
    payload=(b"diagnostic noise only\n"*160)
    until=time.monotonic()+48
    try:
        while time.monotonic()<until:
            os.write(fd,payload)
    except (BrokenPipeError,OSError):
        pass
    os._exit(0)
for fd in (1,2):
    pid=os.fork()
    if pid==0:writer(fd)
    pids.append(pid)
tmp=ready.with_suffix(".tmp")
tmp.write_text(json.dumps([os.getpid(),*pids]))
os.replace(tmp,ready)
if mode=="descendant-flood":
    sys.exit(1)
if mode=="held-partial":
    sys.exit(0)
time.sleep(48)
sys.exit(1)
"""

def active(pid):
    try:
        # PID from our disposable fake child. Zombie is already not executing.
        status=Path(f"/proc/{pid}/stat").read_text().rsplit(")",1)[1].strip()
        return status.split()[0]!="Z"
    except OSError:
        return False

def start(root,db,mode,backend):
    e,env=setup(root,db,root/"unused.mp4",mode)
    command=([str(f.RUST),"trial-worker","--task",e[0],"--workflow",e[1]] if backend=="rust"
             else [str(f.C),"download-ordinary-tick"])
    p=subprocess.Popen(command,env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try:
        wait(lambda:Path(env["READY"]).exists())
        ids=json.loads(Path(env["READY"]).read_text())
        return e,env,p,ids,time.monotonic()
    except BaseException:
        stop(p);raise

def cleanup(entries):
    for e,env,p,ids,stamp in entries:
        if p.poll() is None:stop(p)
        # Writer children stop after closed pipe, or bounded fixture sleep.
        wait(lambda:not any(active(pid) for pid in ids),seconds=12)

def state(entry):return snapshot(entry[0])

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-ordinary-fairness-") as tmp:
        root=Path(tmp)
        fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
        setting("youtube.settings",{"cookies_enabled":False,"parallel_download_enabled":False})
        setting("workflow.youtube_download_concurrency",{"max_concurrent":2})
        for mode in ("pause","lease"):
            setting("workflow.global_pause",{"paused":False})
            entries=[]
            try:
                # Separate exact scoped original Rust + C next claimant.
                # Rust is admitted before seeding the second candidate.
                entries.append(start(root,db,mode,"rust"))
                entries.append(start(root,db,mode,"c"))
                assert all(active(x[3][0]) and any(map(active,x[3][1:])) for x in entries)
                started=time.monotonic()
                if mode=="pause":
                    setting("workflow.global_pause",{"paused":True})
                    wait(lambda:all(sql(f"SELECT (state='pending' AND attempts=0 AND lease_token IS NULL)::text FROM vr2_jobs WHERE id='{x[0][2]}'")=="true" for x in entries),seconds=12)
                    assert time.monotonic()-started<12
                    for x in entries:
                        s=state(x)
                        assert s["job"]["state"]=="pending" and s["job"]["attempts"]==0 and s["job"]["lease_cleared"]
                        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{x[0][2]}' AND kind='job.global_paused'")=="1"
                    assert entries[1][2].wait(timeout=10)==0
                else:
                    # Revoke both tokens while output is continuously ready.
                    replacement=[]
                    for x in entries:
                        replacement.append(sql(f"UPDATE operation_inbox SET lease_token=gen_random_uuid(),lease_until=now()+interval '2 minutes' WHERE id='{x[0][2]}' RETURNING lease_token::text"))
                    # Original heartbeat every 30 seconds. Both actual fake
                    # process groups/pipe writers must stop, not consume the
                    # replacement lease or mark failed/succeeded.
                    wait(lambda:all(not any(active(pid) for pid in x[3]) for x in entries),seconds=40)
                    assert time.monotonic()-started<40
                    assert entries[1][2].wait(timeout=10)!=0
                    for x,token in zip(entries,replacement):
                        assert sql(f"SELECT lease_token::text FROM vr2_jobs WHERE id='{x[0][2]}'")==token
                        s=state(x)
                        assert s["job"]["state"]=="running" and s["job"]["attempts"]==1
                        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{x[0][2]}' AND kind IN ('job.succeeded','job.failed_attempt','job.global_paused')")=="0"
                for x in entries:
                    s=state(x)
                    assert events(x[0])==1 and s["assets"]==[] and s["subtitle"] is None
                    assert (root/f"v2/raw/{x[0][0]}/native/source.mp4.part").read_bytes()==b"retained partial"
                print("PASS flood controls",mode,flush=True)
            finally:
                cleanup(entries)
                for x in entries:retire(x[0])
        setting("workflow.global_pause",{"paused":False})
        # Reaped parent with descendant writers retaining pipes. The original
        # waits at most 2 seconds for remaining output; no synthetic EOF
        # from a held pipe with an unterminated progress frame.
        for mode in ("descendant-flood","held-partial"):
            results=[]
            for backend in ("rust","c"):
                setting("workflow.global_pause",{"paused":False})
                x=start(root,db,mode,backend)
                try:
                    wait(lambda:sql(f"SELECT state FROM vr2_jobs WHERE id='{x[0][2]}'")=="failed",seconds=8)
                    assert time.monotonic()-x[4]<8
                    s=state(x)
                    expected=("stage is not available: yt-dlp native: unclassified extractor failure"
                              if mode=="descendant-flood" else "stage is not available: yt-dlp returned no valid completed media")
                    assert s["job"]["error"]==expected and s["job"]["lease_cleared"],s
                    assert s["subtitle"] is None and s["assets"]==[] and events(x[0])==1
                    if mode=="held-partial":assert s["progress"]==[0,None,0],s
                    results.append(s)
                    if backend=="c":assert x[2].wait(timeout=10)==0
                finally:cleanup([x])
            assert results[0]==results[1],(mode,results)
            print("PASS descendant-held pipe",mode,flush=True)
        print("PASS real continuous stdout/stderr fairness: pause, revoked lease, bounded exit drain and no fabricated EOF")
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
