#!/usr/bin/env python3
"""Recovery-run SHA read ENOSPC: private PG, targeted injected syscall only."""
import errno
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

import source_recovery_differential as f
from download_ordinary_io_differential import HOOK

# Existing test-only injection targets a single task's source.mp4. Further
# restrict the read to the exact fixture file and the tested worker itself;
# ffprobe children must see the real synthetic media, not the injected error.
HOOK = HOOK.replace('    return failed("read",path);', r'''
    const char *target=getenv("INJECT_PATH"),*exe=getenv("INJECT_EXE");
    char actual[4096];
    ssize_t k=readlink("/proc/self/exe",actual,sizeof(actual)-1);
    if(k<0||!target||!exe)return 0;
    actual[k]='\0';
    if(strcmp(actual,exe)||strcmp(path,target))return 0;
    return failed("read",path);''')
HOOK = HOOK.replace("    errno=atoi(n);return 1;", r"""
    const char *release=getenv("INJECT_RELEASE");
    if(release) {
        for(int i=0;i<250 && access(release,F_OK)!=0;i++) usleep(20000);
        if(access(release,F_OK)!=0) _exit(97);
    }
    errno=atoi(n);return 1;""")
assert "INJECT_EXE" in HOOK and "INJECT_RELEASE" in HOOK

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-recovery-hash-io-") as tmp:
        root=Path(tmp)
        sample=root/"fixture.mp4"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=32x32:d=1",
                        "-threads","1","-c:v","mpeg4",str(sample)],check=True,timeout=20)
        data=sample.read_bytes()
        sha=hashlib.sha256(data).hexdigest()
        hook=root/"fault.c";hook.write_text(HOOK)
        so=root/"fault.so"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(hook),"-o",str(so)],check=True)
        api=f.start(f.C,root,db)
        try:
            for location in ("restored","staged"):
                results=[]
                for backend,binary in (("rust",f.RUST),("c",f.C)):
                    f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
                    case=f.seed(root,sha,len(data),location+" "+backend,object_state="live")
                    assert f.post(api[2],case,"youtube_download_enqueue")[0]==200
                    task=case["task"]
                    flow=f.sql(f"SELECT id FROM vr2_workflows WHERE task_id='{task}' AND generation=2")
                    job=f.sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}'")
                    # Even the final permitted attempt is refunded.
                    f.sql(f"UPDATE vr2_jobs SET max_attempts=1 WHERE id='{job}'")
                    old=root/case["key"]
                    path=old if location=="restored" else root/f"v2/raw/{task}/recovery-{flow}/source.mp4"
                    path.parent.mkdir(parents=True)
                    shutil.copyfile(sample,path)
                    mark=root/(task+".fault")
                    before=f.snapshot(case)
                    env=dict(f.env_for(root,db),LD_PRELOAD=str(so),LC_ALL="C",
                             INJECT_TASK=task,INJECT_MODE="read",INJECT_ERRNO=str(errno.ENOSPC),
                             INJECT_MARKER=str(mark),INJECT_EXE=str(binary.resolve()),INJECT_PATH=str(path))
                    event_query=f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.infrastructure_deferred'"
                    if backend=="rust":
                        log=(root/"rust-worker.log").open("wb")
                        proc=subprocess.Popen([str(binary),"trial-worker","--task",task,"--workflow",flow],
                                              env=env,stdout=log,stderr=log)
                        try:
                            deadline=time.monotonic()+25
                            while time.monotonic()<deadline:
                                if f.sql(event_query)=="1":break
                                if proc.poll() is not None:raise AssertionError((root/"rust-worker.log").read_text()[-3000:])
                                time.sleep(.1)
                            else:raise AssertionError((root/"rust-worker.log").read_text()[-3000:])
                        finally:f.stop((proc,log,None))
                    else:
                        run=subprocess.run([str(binary),"download-recovery-run",task,flow],env=env,
                                           capture_output=True,text=True,timeout=25)
                        assert run.returncode==0 and "settled: no" in run.stdout,run
                    assert mark.read_text()=="hit\n",(location,backend)
                    assert before==f.snapshot(case),(before,f.snapshot(case))
                    assert path.read_bytes()==data and old.exists()==(location=="restored")
                    raw=f.sql(f"""SELECT jsonb_build_object('state',state,'attempts',attempts,'error',last_error,
                        'released',lease_token IS NULL AND lease_until IS NULL,'finished',finished_at IS NOT NULL,
                        'delay',extract(epoch FROM available_at-updated_at)::integer)
                        FROM vr2_jobs WHERE id='{job}'""")
                    state=json.loads(raw)
                    assert state==dict(state="pending",attempts=0,error="disk space unavailable",
                                       released=True,finished=False,delay=60),state
                    event=json.loads(f.sql(f"SELECT details FROM workflow_events WHERE job_id='{job}' AND kind='job.infrastructure_deferred'"))
                    assert event==dict(stage="download",reason="disk space unavailable")
                    assert f.sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind IN ('job.failed_attempt','job.succeeded')")=="0"
                    pause=json.loads(f.sql("SELECT value_json FROM app_settings WHERE key='workflow.global_pause'"))
                    assert len(pause["samples"])==1,pause
                    event_sample=pause["samples"][0]
                    assert event_sample["task"]==task and event_sample["fingerprint"]==hashlib.sha256(b"disk space unavailable").hexdigest()
                    event_sample.pop("at",None);event_sample["task"]="TASK"
                    pause.pop("triggered_at",None)
                    results.append((state,event,pause))
                assert results[0]==results[1],(location,results)
                print("PASS actual Rust/C recovery hash ENOSPC",location,flush=True)
            # Deliberately narrower than Rust: unqualified non-ENOSPC I/O
            # and checkpoint-only mode retain their original hold-on-error
            # behavior. No accidental attempt refund or business failure.
            for command,os_error,extra in (
                ("download-recovery-run",errno.EIO,{}),
                ("download-recovery-run",errno.EACCES,{}),
                ("download-recovery-tick",errno.ENOSPC,{}),
                ("download-recovery-run",errno.ENOSPC,{"VIDEOROLL_V2_REMOTE_RENDER":"true"}),
                ("download-recovery-run",errno.ENOSPC,{"VIDEOROLL_V2_WORKER_GATEWAY":"http://127.0.0.1:1"})
            ):
                f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
                case=f.seed(root,sha,len(data),command+str(os_error),object_state="live")
                assert f.post(api[2],case,"youtube_download_enqueue")[0]==200
                task=case["task"]
                flow=f.sql(f"SELECT id FROM vr2_workflows WHERE task_id='{task}' AND generation=2")
                job=f.sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}'")
                path=root/case["key"]
                path.parent.mkdir(parents=True);shutil.copyfile(sample,path)
                mark=root/(task+".fault")
                env=dict(f.env_for(root,db),LD_PRELOAD=str(so),LC_ALL="C",
                         INJECT_TASK=task,INJECT_MODE="read",INJECT_ERRNO=str(os_error),
                         INJECT_MARKER=str(mark),INJECT_EXE=str(f.C.resolve()),INJECT_PATH=str(path))
                env.update(extra)
                run=subprocess.run([str(f.C),command,task,flow],env=env,
                                   capture_output=True,text=True,timeout=25)
                assert run.returncode!=0 and mark.read_text()=="hit\n",run
                assert f.sql(f"SELECT state||':'||attempts||':'||(lease_token IS NOT NULL)::text FROM vr2_jobs WHERE id='{job}'")=="running:1:true"
                assert f.sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt','job.succeeded')")=="0"
                assert path.read_bytes()==data
                # A held job occupies one real scoped admission slot.
                # Expire only this disposable fixture's proven-held lease
                # before testing the next independent boundary.
                f.sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{job}'")
                print("PASS unqualified C recovery hash I/O remains held",command,os_error, list(extra),flush=True)
            # Pause discovered after the syscall must win over infrastructure,
            # and a replaced/expired lease must not record retry or sample.
            for boundary in ("pause","stale"):
                f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
                case=f.seed(root,sha,len(data),boundary,object_state="live")
                assert f.post(api[2],case,"youtube_download_enqueue")[0]==200
                task=case["task"]
                flow=f.sql(f"SELECT id FROM vr2_workflows WHERE task_id='{task}' AND generation=2")
                job=f.sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}'")
                path=root/case["key"]
                path.parent.mkdir(parents=True);shutil.copyfile(sample,path)
                mark=root/(task+".fault");release=root/(task+".release")
                env=dict(f.env_for(root,db),LD_PRELOAD=str(so),LC_ALL="C",
                         INJECT_TASK=task,INJECT_MODE="read",INJECT_ERRNO=str(errno.ENOSPC),
                         INJECT_MARKER=str(mark),INJECT_EXE=str(f.C.resolve()),INJECT_PATH=str(path),
                         INJECT_RELEASE=str(release))
                proc=subprocess.Popen([str(f.C),"download-recovery-run",task,flow],env=env,
                                      stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                try:
                    deadline=time.monotonic()+8
                    while not mark.exists() and time.monotonic()<deadline and proc.poll() is None:time.sleep(.05)
                    assert mark.exists(),proc.poll()
                    if boundary=="pause":
                        f.sql("""INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{"paused":true}')""")
                    else:
                        f.sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{job}'")
                    release.touch()
                    out,err=proc.communicate(timeout=10)
                    if boundary=="pause":
                        assert proc.returncode==0 and "settled: no" in out,(out,err)
                        assert f.sql(f"SELECT state||':'||attempts||':'||(lease_token IS NULL)::text FROM vr2_jobs WHERE id='{job}'")=="pending:0:true"
                        assert f.sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.global_paused'")=="1"
                    else:
                        assert proc.returncode!=0,(out,err)
                        assert f.sql(f"SELECT state||':'||attempts||':'||(lease_token IS NOT NULL)::text FROM vr2_jobs WHERE id='{job}'")=="running:1:true"
                    assert f.sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt','job.succeeded')")=="0"
                    assert path.read_bytes()==data
                    print("PASS recovery hash ENOSPC",boundary,"boundary",flush=True)
                finally:
                    release.touch()
                    if proc.poll() is None:proc.kill();proc.communicate()
            f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
            # Child's text mentioning disk space is not a syscall errno.
            f.sql("""INSERT INTO app_settings(key,value_json) VALUES('youtube.settings',
               '{"cookies_enabled":false,"parallel_download_enabled":false,"compatibility_mode_enabled":false}')
                ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json""")
            fake=root/"disk-text.sh"
            fake.write_text('#!/bin/sh\nif [ "$1" = "--version" ]; then echo 2026.01.01; exit 0; fi\necho "ERROR: No space left on device" >&2\nexit 1\n')
            fake.chmod(0o700)
            results=[]
            for backend,binary in (("rust",f.RUST),("c",f.C)):
                f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
                case=f.seed(root,sha,len(data),"text "+backend,object_state="live")
                assert f.post(api[2],case,"youtube_download_enqueue")[0]==200
                task=case["task"]
                flow=f.sql(f"SELECT id FROM vr2_workflows WHERE task_id='{task}' AND generation=2")
                job=f.sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}'")
                env=dict(f.env_for(root,db),VIDEOROLL_V2_YT_DLP=str(fake),LC_ALL="C")
                event_query=f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.failed_attempt'"
                if backend=="rust":
                    log=(root/"text-rust-worker.log").open("wb")
                    proc=subprocess.Popen([str(binary),"trial-worker","--task",task,"--workflow",flow],
                                          env=env,stdout=log,stderr=log)
                    try:
                        deadline=time.monotonic()+25
                        while time.monotonic()<deadline:
                            if f.sql(event_query)=="1":break
                            if proc.poll() is not None:raise AssertionError((root/"text-rust-worker.log").read_text()[-3000:])
                            time.sleep(.1)
                        else:raise AssertionError((root/"text-rust-worker.log").read_text()[-3000:])
                    finally:f.stop((proc,log,None))
                else:
                    run=subprocess.run([str(binary),"download-recovery-run",task,flow],env=env,
                                       capture_output=True,text=True,timeout=25)
                    assert run.returncode==0 and "settled: no" in run.stdout,run
                state=json.loads(f.sql(f"""SELECT jsonb_build_object('state',state,'attempts',attempts,'error',last_error,
                    'released',lease_token IS NULL AND lease_until IS NULL,'delay',extract(epoch FROM available_at-updated_at)::integer)
                    FROM vr2_jobs WHERE id='{job}'"""))
                assert state["state"]=="pending" and state["attempts"]==1 and state["delay"]==30 and state["released"],state
                assert f.sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.infrastructure_deferred'")=="0"
                assert not (root/case["key"]).exists()
                results.append(state)
            assert results[0]==results[1],results
            print("PASS misleading child disk text does not defer",flush=True)
        finally:f.stop(api)

if __name__=="__main__":
    try:main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
