#!/usr/bin/env python3
"""Real child spawn errors vs extractor diagnostics in ordinary worker."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

import source_recovery_differential as f
from download_ordinary_claim_differential import sql
from download_ordinary_next_differential import setting,events,retire
from download_ordinary_tick_differential import tick
from download_ordinary_reuse_differential import wait,stop
from download_ordinary_run_differential import setup,snapshot

# Inject only actual download spawn, not capability or metadata probes. POSIX
# error return (not errno) is authoritative; leave errno deliberately different.
HOOK=r"""
#define _GNU_SOURCE
#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int posix_spawnp(pid_t *pid,const char *path,const posix_spawn_file_actions_t *actions,
                 const posix_spawnattr_t *attr,char *const argv[],char *const envp[]) {
    const char *target=getenv("FAULT_BIN"), *code=getenv("FAULT_CODE");
    int transfer=0;
    for(int i=0;argv[i];++i) if(!strcmp(argv[i],"-o")) transfer=1;
    if(target&&code&&transfer&&!strcmp(path,target)) {
        const char *marker=getenv("FAULT_MARKER");
        int fd=marker?open(marker,O_WRONLY|O_CREAT|O_APPEND,0600):-1;
        if(fd>=0){(void)write(fd,"hit\n",4);close(fd);}
        *pid=-1; errno=EACCES;
        return atoi(code);
    }
    int (*real)(pid_t*,const char*,const posix_spawn_file_actions_t*,const posix_spawnattr_t*,char*const[],char*const[])=dlsym(RTLD_NEXT,"posix_spawnp");
    if(!real) return ENOSYS;
    return real(pid,path,actions,attr,argv,envp);
}
"""

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-ordinary-spawn-") as tmp:
        root=Path(tmp);media=root/"fixture.mp4"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=32x32:d=1",
            "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
        hook=root/"hook.c";hook.write_text(HOOK);so=root/"hook.so"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(hook),"-ldl","-o",str(so)],check=True)
        missing=root/"missing"
        denied=root/"denied";denied.write_text("#!/bin/sh\nexit 0\n");denied.chmod(0o600)
        interp=root/"bad-interpreter";interp.write_text("#!/not/a/real/interpreter\nexit 0\n");interp.chmod(0o700)
        child=root/"exit127";child.write_text("#!/bin/sh\nexit 127\n");child.chmod(0o700)
        good=root/"never-execute";good.write_text("#!/bin/sh\nprintf unexpected > \"$FAULT_MARKER.unexpected\"\nexit 3\n");good.chmod(0o700)
        setting("youtube.settings",{"cookies_enabled":False,"parallel_download_enabled":False})
        setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
        for mode,binary,err,budget in (("missing",missing,2,1),("permission",denied,13,2),
             ("interpreter",interp,2,1),("injected-enospc",good,28,1),
             ("injected-eagain",good,11,2),("actual-child-exit127",child,None,1)):
            results=[]
            for backend in ("rust","c"):
                setting("workflow.global_pause",{"paused":False})
                e,env=setup(root,db,media,"failure")
                t,w,j=e
                env.update(VIDEOROLL_V2_YT_DLP=str(binary),LC_ALL="C")
                marker=root/(t+".fault")
                if mode.startswith("injected"):
                    env.update(LD_PRELOAD=str(so),FAULT_BIN=str(binary),FAULT_CODE=str(err),FAULT_MARKER=str(marker))
                sql(f"UPDATE operation_inbox SET max_attempts={budget} WHERE id='{j}'")
                if backend=="rust":
                    p=subprocess.Popen([str(f.RUST),"trial-worker","--task",t,"--workflow",w],
                        env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                    try:wait(lambda:sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt')")=="1")
                    finally:stop(p)
                else:tick(env,True,False)
                if mode.startswith("injected"):
                    assert marker.read_text()=="hit\n",(mode,backend)
                    assert not Path(str(marker)+".unexpected").exists()
                s=snapshot(e)
                event=json.loads(sql(f"SELECT details FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt')"))
                kind=sql(f"SELECT kind FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt')")
                if err==28:
                    assert s["job"]["attempts"]==0 and s["job"]["state"]=="pending",s
                    assert s["job"]["error"]=="disk space unavailable" and kind=="job.infrastructure_deferred",s
                    assert sql(f"SELECT extract(epoch FROM available_at-updated_at)::integer FROM vr2_jobs WHERE id='{j}'")=="60"
                else:
                    expected=(f"file error: {os.strerror(err)} (os error {err})" if err
                        else "stage is not available: yt-dlp native: unclassified extractor failure")
                    assert s["job"]["error"]==expected and kind=="job.failed_attempt",(mode,backend,s)
                    assert s["job"]["attempts"]==1 and s["job"]["state"]==("failed" if budget==1 else "pending"),s
                    if budget==2:assert sql(f"SELECT extract(epoch FROM available_at-updated_at)::integer FROM vr2_jobs WHERE id='{j}'")=="30"
                assert s["job"]["lease_cleared"] and s["subtitle"] is None and s["assets"]==[] and s["event"] is None
                assert events(e)==1
                results.append((s,event))
                if s["job"]["state"]=="pending":retire(e)
            assert results[0]==results[1],(mode,results)
            print("PASS typed actual downloader launch",mode,flush=True)
        print("PASS ordinary downloader spawn errors vs child status: exact Rust/C errno, retry/refund, lease, no media")
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
