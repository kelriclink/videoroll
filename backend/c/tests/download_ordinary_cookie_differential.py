#!/usr/bin/env python3
"""Synthetic cookie preparation: typed OS errors, private mode and owned cleanup."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

import source_recovery_differential as f
from download_ordinary_claim_differential import sql
from download_ordinary_next_differential import setting,events,retire
from download_ordinary_tick_differential import tick
from download_ordinary_run_differential import setup,snapshot
from download_ordinary_reuse_differential import wait,stop

# Synthetic fixture only, no production or account credentials. This format
# is the original DB compatibility representation; no real secret lookup.
COOKIE=".youtube.com\tTRUE\t/\tTRUE\t0\tSID\tfixture-only-cookie-marker"
FAKE=r"""#!/usr/bin/env python3
import os,pathlib,stat,sys
args=sys.argv[1:]
assert "-o" in args and "--cookies" in args
cookie=pathlib.Path(args[args.index("--cookies")+1])
calls=pathlib.Path(os.environ["CALLS"]);calls.write_text("launched\n")
if stat.S_IMODE(cookie.stat().st_mode)!=0o600 or b"fixture-only-cookie-marker" not in cookie.read_bytes():
    sys.exit(2)
# Do not echo contents, file path, or any credential into stdout/diagnostics.
calls.write_text("launched\nchecked\n")
sys.exit(1)
"""
HOOK=r"""
#define _GNU_SOURCE
#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
static int match(const char *mode,const char *path){
    const char *kind=getenv("FAULT_MODE"),*base=getenv("FAULT_BASE");
    return kind&&base&&path&&!strcmp(mode,kind)&&strstr(path,base)&&strstr(path,".videoroll-private");
}
static int fault(void){
    const char *marker=getenv("FAULT_MARKER"),*number=getenv("FAULT_ERRNO");
    if(marker){
        int fd=(int)syscall(SYS_openat,AT_FDCWD,marker,O_WRONLY|O_CREAT|O_APPEND,0600);
        if(fd>=0){(void)syscall(SYS_write,fd,"hit\n",4);(void)syscall(SYS_close,fd);}
    }
    errno=number?atoi(number):EIO;
    return -1;
}
static int match_fd(const char *mode,int fd){
    char path[4096],name[64];snprintf(name,sizeof(name),"/proc/self/fd/%d",fd);
    ssize_t n=readlink(name,path,sizeof(path)-1);
    if(n<0)return 0;
    path[n]='\0';
    return match(mode,path);
}
int mkdir(const char *path,mode_t mode){
    if(match("mkdir",path))return fault();
    return (int)syscall(SYS_mkdirat,AT_FDCWD,path,mode);
}
int mkdirat(int dir,const char *path,mode_t mode){
    if(match("mkdir",path))return fault();
    return (int)syscall(SYS_mkdirat,dir,path,mode);
}
ssize_t write(int fd,const void *buf,size_t count){
    if(match_fd("write",fd))return fault();
    return syscall(SYS_write,fd,buf,count);
}
ssize_t writev(int fd,const struct iovec *iov,int count){
    if(match_fd("write",fd))return fault();
    return syscall(SYS_writev,fd,iov,count);
}
ssize_t pwrite(int fd,const void *buf,size_t count,off_t off){
    if(match_fd("write",fd))return fault();
    return syscall(SYS_pwrite64,fd,buf,count,off);
}
ssize_t pwrite64(int fd,const void *buf,size_t count,off64_t off){
    if(match_fd("write",fd))return fault();
    return syscall(SYS_pwrite64,fd,buf,count,off);
}
int fsync(int fd){
    if(match_fd("fsync",fd))return fault();
    return (int)syscall(SYS_fsync,fd);
}
int mkostemp(char *name,int flags){
    if(match("unowned",name)){
        /* Failed creation can leave template containing an existing name.
         * This test sentinel is ours, never let caller unlink an unowned file. */
        size_t length=strlen(name);
        if(length>=6)memcpy(name+length-6,"ABCDEF",6);
        return fault();
    }
    int (*real)(char*,int)=dlsym(RTLD_NEXT,"mkostemp");
    return real(name,flags);
}
"""

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-ordinary-cookie-") as tmp:
        root=Path(tmp)
        fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
        hook=root/"fault.c";hook.write_text(HOOK);library=root/"hook.so"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(hook),"-ldl","-o",str(library)],check=True)
        setting("youtube.settings",{"cookies_enabled":True,"cookies_txt_enc":"dbplain:v1:"+COOKIE,
                                   "parallel_download_enabled":False})
        setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
        private=root/".videoroll-private"
        outside=root/"outside";outside.mkdir(mode=0o700)
        separate=root/"configured-cookie.txt";separate.write_text(COOKIE+"\n");separate.chmod(0o600)
        for mode,err,budget in (("unsafe-mode",None,1),("symlink",None,1),("mkdir",28,1),
                                ("write",28,1),("write",5,2),("fsync",5,1),
                                ("cleanup",None,1),("configured",None,1)):
            results=[]
            for backend in ("rust","c"):
                if private.is_symlink():private.unlink()
                elif private.exists():shutil.rmtree(private)
                setting("workflow.global_pause",{"paused":False})
                e,env=setup(root,db,root/"unused.mp4",mode)
                t,w,j=e
                sql(f"UPDATE operation_inbox SET max_attempts={budget} WHERE id='{j}'")
                marker=root/(t+".fault")
                if mode=="unsafe-mode":private.mkdir(mode=0o755);private.chmod(0o755)
                elif mode=="symlink":private.symlink_to(outside,target_is_directory=True)
                elif mode=="configured":env["YOUTUBE_COOKIE_FILE"]=str(separate)
                if err is not None:
                    env.update(LD_PRELOAD=str(library),FAULT_MODE=mode,FAULT_BASE=str(root),
                               FAULT_ERRNO=str(err),FAULT_MARKER=str(marker),LC_ALL="C")
                if backend=="rust":
                    p=subprocess.Popen([str(f.RUST),"trial-worker","--task",t,"--workflow",w],
                        env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                    try:wait(lambda:sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.infrastructure_deferred','job.failed_attempt')")=="1")
                    finally:stop(p)
                else:tick(env,True,False)
                s=snapshot(e)
                assert s["job"]["lease_cleared"] and s["assets"]==[] and s["subtitle"] is None and events(e)==1
                if mode=="write" and backend=="rust":
                    # Tokio 1.54.1 File::write_all can accept buffered bytes;
                    # sync_all stashes last_write_err but returns fsync status.
                    # The original then launches with incomplete credentials.
                    # C intentionally refuses that unsafe behavior.
                    assert s["job"]["state"]==("pending" if budget==2 else "failed")
                    assert s["job"]["attempts"]==1 and s["job"]["error"]=="stage is not available: yt-dlp native: unclassified extractor failure",s
                elif err==28:
                    assert s["job"]["state"]=="pending" and s["job"]["attempts"]==0 and s["job"]["error"]=="disk space unavailable",(mode,backend,marker.exists(),s)
                    assert sql(f"SELECT extract(epoch FROM available_at-updated_at)::integer FROM vr2_jobs WHERE id='{j}'")=="60"
                else:
                    expected={"unsafe-mode":"invalid input: private cookie directory is not mode 0700",
                              "symlink":"invalid input: cookie directory must not be a symlink",
                              "cleanup":"stage is not available: yt-dlp native: unclassified extractor failure",
                              "configured":"stage is not available: yt-dlp native: unclassified extractor failure"}.get(mode,
                                   f"file error: {os.strerror(err)} (os error {err})" if err else "")
                    assert s["job"]["error"]==expected,(mode,backend,s)
                    assert s["job"]["attempts"]==1 and s["job"]["state"]==("pending" if budget==2 else "failed")
                if err is not None:assert marker.read_text()=="hit\n",(mode,backend)
                if mode in ("cleanup","configured"):
                    assert Path(env["CALLS"]).read_text()=="launched\nchecked\n"
                    if mode=="configured":assert not private.exists()
                elif mode=="write" and backend=="rust":
                    assert Path(env["CALLS"]).read_text()=="launched\n"
                else:assert not Path(env["CALLS"]).exists()
                if mode=="symlink":
                    assert private.is_symlink() and not list(outside.iterdir())
                elif private.exists():assert not list(private.iterdir()),(mode,backend,list(private.iterdir()))
                assert separate.read_text()==COOKIE+"\n"
                assert "fixture-only-cookie-marker" not in json.dumps(s)
                results.append(s)
                if s["job"]["state"]=="pending":retire(e)
            if mode=="write":
                assert results[0]!=results[1]
                print("PASS intentional C fail-closed write difference",err,flush=True)
            else:
                assert results[0]==results[1],(mode,err,results)
                print("PASS cookie Rust/C",mode,err,flush=True)
        # C-specific secure mkostemp ownership: an unsuccessful O_EXCL attempt
        # does not authorize deleting an existing path in the private directory.
        if private.exists():shutil.rmtree(private)
        private.mkdir(mode=0o700);owned=private/"yt-source-ABCDEF";owned.write_bytes(b"unowned fixture sentinel")
        setting("workflow.global_pause",{"paused":False})
        e,env=setup(root,db,root/"unused.mp4","unowned")
        marker=root/"unowned.fault"
        env.update(LD_PRELOAD=str(library),FAULT_MODE="unowned",FAULT_BASE=str(root),
                   FAULT_ERRNO="17",FAULT_MARKER=str(marker),LC_ALL="C")
        tick(env,True,False)
        assert snapshot(e)["job"]["error"]=="file error: File exists (os error 17)"
        assert marker.read_text()=="hit\n" and owned.read_bytes()==b"unowned fixture sentinel"
        print("PASS synthetic cookie typed IO/private mode/cleanup, unowned creation failure retains sentinel")
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
