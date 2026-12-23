#!/usr/bin/env python3
"""Retain the exact spawned process-group leader until drain/cancel/reap."""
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

HOOK=r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
static void trace(const char *kind,pid_t pid) {
    const char *file=getenv("GROUP_TRACE");
    if(!file) return;
    int saved=errno;
    int fd=open(file,O_WRONLY|O_CREAT|O_APPEND,0600);
    if(fd>=0){
        char buf[96];int n=snprintf(buf,sizeof(buf),"%s %ld\n",kind,(long)pid);
        if(n>0)(void)write(fd,buf,(size_t)n);
        close(fd);
    }
    errno=saved;
}
int waitid(idtype_t type,id_t id,siginfo_t *info,int options) {
    int (*real)(idtype_t,id_t,siginfo_t*,int)=dlsym(RTLD_NEXT,"waitid");
    int result=real(type,id,info,options);
    if(result==0 && type==P_PID && (options&WNOWAIT) && info->si_pid>0){
        trace("observe",info->si_pid);
        const char *mode=getenv("GROUP_MODE");
        if(mode&&!strcmp(mode,"echild")){
            /* Simulate an unexpected other reaper of the exact owned fixture
             * process only. The supervisor must not use the freed numeric ID. */
            pid_t (*reap)(pid_t,int*,int)=dlsym(RTLD_NEXT,"waitpid");
            int status;
            if(reap(info->si_pid,&status,0)==info->si_pid){
                trace("external-reap",info->si_pid);
                errno=ECHILD;return -1;
            }
        }
    }
    return result;
}
pid_t waitpid(pid_t pid,int *status,int options) {
    pid_t (*real)(pid_t,int*,int)=dlsym(RTLD_NEXT,"waitpid");
    pid_t result=real(pid,status,options);
    if(result>0)trace("reap",result);
    return result;
}
int kill(pid_t pid,int sig) {
    int (*real)(pid_t,int)=dlsym(RTLD_NEXT,"kill");
    if(sig==SIGKILL&&pid<-1){
        char path[80];snprintf(path,sizeof(path),"/proc/%ld/stat",(long)-pid);
        int fd=open(path,O_RDONLY);
        if(fd>=0){
            char data[1024];ssize_t n=read(fd,data,sizeof(data)-1);close(fd);
            if(n>0){
                data[n]='\0';char *end=strrchr(data,')');
                trace(end&&end[1]==' '&&end[2]=='Z'?"group-kill-zombie":"group-kill-live",-pid);
            }
        }else trace("group-kill-without-leader",-pid);
    }
    return real(pid,sig);
}
"""
FAKE=r"""#!/usr/bin/env python3
import json,os,pathlib,sys,time
args=sys.argv[1:];assert "-o" in args
path=pathlib.Path(args[args.index("-o")+1].replace("%(ext)s","mp4"))
path.with_suffix(".mp4.part").write_bytes(b"retained partial")
mode=os.environ["MODE"];ready=pathlib.Path(os.environ["READY"])
ids=[os.getpid()]
if mode!="normal":
    pid=os.fork()
    if pid==0:
        # Hold stdout/stderr pipe open past drain. No unbounded orphan:
        # natural exit in 5-8 seconds if original Rust only closes pipes.
        time.sleep(8 if mode=="pause-drain" else 5)
        os._exit(0)
    ids.append(pid)
tmp=ready.with_suffix(".tmp")
tmp.write_text(json.dumps(ids));os.replace(tmp,ready)
if mode=="pause-drain":time.sleep(4)
sys.exit(1)
"""

def proc_state(pid):
    try:return Path(f"/proc/{pid}/stat").read_text().rsplit(")",1)[1].strip().split()[0]
    except OSError:return None

def exited(pid):return proc_state(pid) in (None,"Z")

def launch(root,db,mode,backend,library):
    e,env=setup(root,db,root/"unused.mp4",mode)
    if backend=="c":
        env.update(LD_PRELOAD=str(library),GROUP_TRACE=str(root/(e[0]+".trace")),GROUP_MODE=mode)
    cmd=([str(f.C),"download-ordinary-tick"] if backend=="c" else
         [str(f.RUST),"trial-worker","--task",e[0],"--workflow",e[1]])
    p=subprocess.Popen(cmd,env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try:
        wait(lambda:Path(env["READY"]).exists())
        ids=json.loads(Path(env["READY"]).read_text())
        return e,env,p,ids
    except BaseException:
        stop(p);raise

def trace(entry):
    e,env,p,ids=entry
    return [line.split()[0] for line in Path(env["GROUP_TRACE"]).read_text().splitlines()
            if line.split()[1]==str(ids[0])]

def cleanup(entry):
    e,env,p,ids=entry
    if p.poll() is None:stop(p)
    wait(lambda:all(exited(pid) for pid in ids),seconds=12)

def main():
    db=f.initialize()
    sentinel=None
    try:
        with tempfile.TemporaryDirectory(prefix="vr-ordinary-group-") as tmp:
            root=Path(tmp)
            fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
            hook=root/"hook.c";hook.write_text(HOOK);library=root/"hook.so"
            subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(hook),"-ldl","-o",str(library)],check=True)
            setting("youtube.settings",{"cookies_enabled":False,"parallel_download_enabled":False})
            setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
            # Independent process-group sentinel; no broad process kills.
            sentinel=subprocess.Popen(["sleep","90"],start_new_session=True)
            for mode in ("normal","cutoff"):
                results=[]
                for backend in ("rust","c"):
                    setting("workflow.global_pause",{"paused":False})
                    x=launch(root,db,mode,backend,library);e,env,p,ids=x
                    try:
                        wait(lambda:sql(f"SELECT state FROM vr2_jobs WHERE id='{e[2]}'")=="failed",seconds=8)
                        s=snapshot(e)
                        assert s["job"]["error"]=="stage is not available: yt-dlp native: unclassified extractor failure"
                        assert s["job"]["lease_cleared"] and events(e)==1 and s["subtitle"] is None
                        results.append(s)
                        if backend=="c":
                            assert p.wait(timeout=10)==0
                            logs=trace(x)
                            assert logs.count("reap")==1 and logs[-1]=="reap",logs
                            if mode=="cutoff":
                                assert logs.count("group-kill-zombie")==1,logs
                                assert logs.index("observe")<logs.index("group-kill-zombie")<logs.index("reap")
                                wait(lambda:all(exited(pid) for pid in ids),seconds=1)
                            else:assert not any(k.startswith("group-kill") for k in logs),logs
                        assert sentinel.poll() is None
                    finally:cleanup(x)
                assert results[0]==results[1],(mode,results)
                print("PASS group",mode,flush=True)
            # Pause after leader exited but before 2s drain ends, while child
            # zombie still belongs to our exact pid/group. Next 5s pause check
            # must signal that group before releasing the PID.
            setting("workflow.global_pause",{"paused":False})
            x=launch(root,db,"pause-drain","c",library);e,env,p,ids=x
            try:
                wait(lambda:proc_state(ids[0])=="Z",seconds=6)
                setting("workflow.global_pause",{"paused":True})
                wait(lambda:sql(f"SELECT (state='pending' AND attempts=0 AND lease_token IS NULL)::text FROM vr2_jobs WHERE id='{e[2]}'")=="true",seconds=5)
                assert p.wait(timeout=10)==0
                logs=trace(x)
                assert logs.count("group-kill-zombie")==1 and logs[-1]=="reap",logs
                wait(lambda:all(exited(pid) for pid in ids),seconds=1)
                assert sentinel.poll() is None
            finally:cleanup(x);retire(e)
            # Deliberately unexpected external reap of our fixture leader:
            # the old numeric ID is no longer owned. Never signal that group.
            setting("workflow.global_pause",{"paused":False})
            x=launch(root,db,"echild","c",library);e,env,p,ids=x
            try:
                wait(lambda:sql(f"SELECT state FROM vr2_jobs WHERE id='{e[2]}'")=="failed")
                assert p.wait(timeout=10)==0
                logs=trace(x)
                assert "external-reap" in logs and not any(k.startswith("group-kill") for k in logs),logs
                assert snapshot(e)["job"]["error"]=="file error: No child processes (os error 10)"
                assert sentinel.poll() is None
            finally:cleanup(x)
            print("PASS retained process group: normal no kill, cutoff/cancel signal before reap, ECHILD no group signal, separate sentinel unaffected")
    finally:
        if sentinel is not None and sentinel.poll() is None:
            sentinel.terminate();sentinel.wait(timeout=5)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
