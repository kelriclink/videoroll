#!/usr/bin/env python3
"""Ordinary dispatch + typed OS failure settlement, fault injection only in test processes."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
from download_ordinary_run_differential import setup,snapshot
from download_ordinary_reuse_differential import item,wait,stop
from download_ordinary_claim_differential import sql
import source_recovery_differential as f

HOOK=r"""
#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int failed(const char *mode,const char *path) {
    const char *want=getenv("INJECT_TASK"),*which=getenv("INJECT_MODE"),*n=getenv("INJECT_ERRNO");
    if (!want||!which||!n||strcmp(mode,which)!=0||!path) return 0;
    if (!strcmp(mode,"mkdir")) {
        const char *leaf=strrchr(path,'/');
        if (strcmp(leaf?leaf+1:path,want)!=0) return 0;
    } else if (!strstr(path,want)||!strstr(path,"/source.mp4")) return 0;
    const char *marker=getenv("INJECT_MARKER");
    if(marker) {
        int fd=(int)syscall(SYS_openat,AT_FDCWD,marker,O_WRONLY|O_CREAT|O_APPEND,0600);
        if(fd>=0){syscall(SYS_write,fd,"hit\n",4);syscall(SYS_close,fd);}
    }
    errno=atoi(n);return 1;
}
static int failed_fd(int fd) {
    char name[64],path[4096];
    snprintf(name,sizeof(name),"/proc/self/fd/%d",fd);
    ssize_t n=readlink(name,path,sizeof(path)-1);
    if(n<0)return 0;
    path[n]='\0';
    return failed("read",path);
}
int mkdir(const char *p,mode_t m){if(failed("mkdir",p))return -1;return (int)syscall(SYS_mkdirat,AT_FDCWD,p,m);}
int mkdirat(int d,const char *p,mode_t m){if(failed("mkdir",p))return -1;return (int)syscall(SYS_mkdirat,d,p,m);}
ssize_t read(int fd,void *buf,size_t n){if(failed_fd(fd))return -1;return syscall(SYS_read,fd,buf,n);}
ssize_t pread(int fd,void *buf,size_t n,off_t off){if(failed_fd(fd))return -1;return syscall(SYS_pread64,fd,buf,n,off);}
ssize_t pread64(int fd,void *buf,size_t n,off64_t off){if(failed_fd(fd))return -1;return syscall(SYS_pread64,fd,buf,n,off);}
"""

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-ordinary-io-") as tmp:
        root=Path(tmp);media=root/"fixture.mp4"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=32x32:d=1",
            "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
        # Inject exactly the failing syscall in the disposable test process,
        # never run downloads, fill a disk or change host filesystem settings.
        hook=root/"fault.c";hook.write_text(HOOK)
        so=root/"fault.so"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(hook),"-o",str(so)],check=True)
        for mode,err,budget in (("mkdir",28,1),("mkdir",13,1),("mkdir",5,2),
                                ("read",28,2),("read",5,1)):
            results=[]
            for backend in ("rust","c"):
                if mode=="mkdir":
                    e,env=setup(root,db,media,"failure")
                    # No fake downloader binary needed: directory fault precedes it.
                    env["VIDEOROLL_V2_YT_DLP"]="/bin/false"
                else:
                    row=item(root,media)
                    e=(row["task"],row["flow"],row["job"])
                    env=f.env_for(root,db)
                t,w,j=e
                sql(f"UPDATE vr2_jobs SET max_attempts={budget} WHERE id='{j}'")
                marker=root/(t+".fault")
                env.update(LD_PRELOAD=str(so),INJECT_TASK=t,INJECT_MODE=mode,INJECT_ERRNO=str(err),INJECT_MARKER=str(marker),LC_ALL="C")
                if backend=="rust":
                    proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",t,"--workflow",w],
                        env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                    try:wait(lambda: sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt')")=="1",20)
                    finally:stop(proc)
                else:
                    r=subprocess.run([str(f.C),"download-ordinary-run",t,w],env=env,
                        capture_output=True,text=True,timeout=25)
                    assert r.returncode==0,r
                assert marker.exists() and marker.read_text()=="hit\n",(mode,err,backend)
                state=snapshot(e)
                event=json.loads(sql(f"SELECT details FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt')"))
                kind=sql(f"SELECT kind FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt')")
                if err==28:
                    assert kind=="job.infrastructure_deferred"
                    assert state["job"]["attempts"]==0 and state["job"]["state"]=="pending"
                    assert state["job"]["error"]=="disk space unavailable"
                    assert event=={"stage":"download","reason":"disk space unavailable"}
                    assert sql(f"SELECT extract(epoch FROM available_at-updated_at)::integer FROM vr2_jobs WHERE id='{j}'")=="60"
                else:
                    assert kind=="job.failed_attempt"
                    assert state["job"]["attempts"]==1 and state["job"]["state"]==("failed" if budget==1 else "pending")
                    assert state["job"]["error"]==f"file error: {os.strerror(err)} (os error {err})"
                    if budget==2:assert sql(f"SELECT extract(epoch FROM available_at-updated_at)::integer FROM vr2_jobs WHERE id='{j}'")=="30"
                assert state["job"]["lease_cleared"] and state["subtitle"] is None and state["event"] is None
                results.append((state,event))
                sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
            assert results[0]==results[1],(mode,err,results)
            print("PASS typed ordinary Rust/C",mode,err,flush=True)
        # A nonexistent ffprobe is exec errno, while a real child explaining
        # "no space left" is merely yt-dlp's Unavailable diagnostic. Only the
        # actual ENOSPC OS error qualifies for infrastructure refund.
        disk_fake=root/"disk-fake.sh"
        disk_fake.write_text('#!/bin/sh\nif [ "$1" = "--version" ]; then echo 2026.01.01; exit 0; fi\necho "ERROR: No space left on device" >&2\nexit 1\n')
        disk_fake.chmod(0o700)
        for kind in ("spawn","diagnostic"):
            results=[]
            for backend in ("rust","c"):
                if kind=="spawn":
                    row=item(root,media)
                    e=(row["task"],row["flow"],row["job"])
                    env=dict(f.env_for(root,db),VIDEOROLL_V2_FFPROBE=str(root/"not-installed-probe"))
                else:
                    e,env=setup(root,db,media,"failure")
                    env["VIDEOROLL_V2_YT_DLP"]=str(disk_fake)
                t,w,j=e
                sql(f"UPDATE vr2_jobs SET max_attempts=2 WHERE id='{j}'")
                if backend=="rust":
                    proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",t,"--workflow",w],
                        env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                    try:wait(lambda:sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.failed_attempt'")=="1")
                    finally:stop(proc)
                else:
                    run=subprocess.run([str(f.C),"download-ordinary-run",t,w],env=env,capture_output=True,text=True,timeout=25)
                    assert run.returncode==0,run
                state=snapshot(e)
                assert state["job"]["attempts"]==1 and state["job"]["state"]=="pending" and state["job"]["lease_cleared"],state
                assert sql(f"SELECT extract(epoch FROM available_at-updated_at)::integer FROM vr2_jobs WHERE id='{j}'")=="30"
                expected="file error: No such file or directory (os error 2)" if kind=="spawn" else "stage is not available: yt-dlp native: local storage write failed"
                assert state["job"]["error"]==expected,state
                results.append(state)
                sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
            assert results[0]==results[1],(kind,results)
            print("PASS ordinary spawn vs diagnostic errno distinction",kind,flush=True)
        for source,url in (("local",None),("url","https://example.invalid/video"),("youtube",None),
                           ("youtube","https://youtu.be/bad"),("youtube","https://example.invalid/video")):
            results=[]
            for backend in ("rust","c"):
                e,env=setup(root,db,media,"failure");t,w,j=e
                url_sql="NULL" if url is None else f"'{url}'"
                sql(f"UPDATE tasks SET source_type='{source}',source_url={url_sql} WHERE id='{t}'")
                env["VIDEOROLL_V2_YT_DLP"]="/bin/false"
                if backend=="rust":
                    run=subprocess.run([str(f.RUST),"trial-worker","--task",t,"--workflow",w],env=env,
                        capture_output=True,text=True,timeout=20)
                else:
                    run=subprocess.run([str(f.C),"download-ordinary-run",t,w],env=env,capture_output=True,text=True,timeout=20)
                    assert run.returncode==0,run
                state=snapshot(e)
                assert state["job"]["attempts"]==1 and state["job"]["state"]=="failed" and state["job"]["lease_cleared"],state
                assert state["subtitle"] is None and not Path(env["CALLS"]).exists(),state
                results.append(state)
                sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
            assert results[0]==results[1],(source,url,results)
            print("PASS invalid ordinary source",source,url,flush=True)
        results=[]
        for backend in ("rust","c"):
            row=item(root,media)
            t,w,j=row["task"],row["flow"],row["job"]
            env=f.env_for(root,db)
            sql(f"UPDATE assets SET storage_key='v2/raw/11111111-1111-4111-8111-111111111111/source.mp4' WHERE id='{row['asset']}'")
            if backend=="rust":
                subprocess.run([str(f.RUST),"trial-worker","--task",t,"--workflow",w],env=env,capture_output=True,timeout=20)
            else:
                run=subprocess.run([str(f.C),"download-ordinary-run",t,w],env=env,capture_output=True,text=True,timeout=20)
                assert run.returncode==0,run
            state=snapshot((t,w,j))
            assert state["job"]["error"]=="conflict: source storage key does not belong to task",state
            assert state["job"]["state"]=="failed" and state["job"]["lease_cleared"],state
            results.append(state)
        assert results[0]==results[1],results
        print("PASS cross-task registered raw proof rejected under lease")
        print("PASS ordinary typed IO deferral and invalid dispatch; no real external requests")

if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
