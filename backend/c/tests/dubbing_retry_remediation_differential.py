#!/usr/bin/env python3
"""Depth limit and off-reactor original provider file reads."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import source_recovery_differential as f
from dubbing_retry_admission_differential import seed,call,expect,pin_path
from auto_subtitle_handoff_differential import snapshot
from download_ordinary_reuse_differential import wait

GUARD=r"""
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
/* Synthetic fixture only; delay actual read of a source pin fd, not DB
 * socket, unrelated file or Reactor system calls. */
ssize_t read(int fd,void *buf,size_t n){
    char name[64],path[4096];
    const char *release=getenv("DUB_TEST_RELEASE"),*marker=getenv("DUB_TEST_MARKER");
    const char *runtime=getenv("VIDEOROLL_V2_YOUDUB_RUNTIME");
    if(release&&marker&&runtime&&access(release,F_OK)!=0){
        int len=snprintf(name,sizeof(name),"/proc/self/fd/%d",fd);
        ssize_t got=len>0?readlink(name,path,sizeof(path)-1):-1;
        if(got>0){
            path[got]='\0';
            if(!strncmp(path,runtime,strlen(runtime))&&strstr(path,"/.videoroll-source-pins/")){
                int log=open(marker,O_WRONLY|O_CREAT|O_APPEND,0600);
                if(log>=0){(void)write(log,"held\n",5);close(log);}
                for(int i=0;i<200&&access(release,F_OK)!=0;++i)usleep(100000);
            }
        }
    }
    return syscall(SYS_read,fd,buf,n);
}
"""
def deep(n):
    return '{"tts_provider":"moss-tts","ignored":'+'['*n+'0'+']'*n+'}'

def raw_closed(port,task,job):
    s=socket.create_connection(("127.0.0.1",port),timeout=5)
    path=f"/api/v1/tasks/{task}/dubbing_jobs/{job}/retry"
    s.sendall(f"POST {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nx-videoroll-v2-internal-token: {f.TOKEN}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".encode())
    return s

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-dub-remediation-") as tmp:
        root=Path(tmp);runtime=root/"runtime";runtime.mkdir();(runtime/".videoroll-source-pins").mkdir()
        control=runtime/"videoroll-control.json";release=root/"release";marker=root/"marker";release.touch()
        src=root/"guard.c";src.write_text(GUARD);so=root/"guard.so"
        subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        original=f.env_for
        rroot=root/"r";croot=root/"c";rroot.mkdir();croot.mkdir()
        f.env_for=lambda root,db:dict(original(root,db),VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime),
            **({"LD_PRELOAD":str(so),"DUB_TEST_RELEASE":str(release),"DUB_TEST_MARKER":str(marker)}
               if root==croot else {}))
        r=c=None
        try:
            r=f.start(f.RUST,rroot,db);c=f.start(f.C,croot,db);rp,cp=r[2],c[2]
        finally:f.env_for=original
        try:
            for n in (126,127,5999):
                for is_pin in (True,False):
                    for port in (rp,cp):
                        control.unlink(missing_ok=True)
                        x=seed();p=pin_path(runtime,x[1]) if is_pin else control
                        p.write_text(deep(n));before=snapshot(x[0]);got=call(port,x[0],x[2])
                        if is_pin and n>126:
                            assert got==(409,{"detail":"conflict: YouDub source pin is invalid"}),(n,port,got)
                            assert snapshot(x[0])==before
                        else:
                            assert got[0]==200,(n,is_pin,port,got)
                            expected="moss-tts" if n<=126 else "voxcpm2"
                            assert snapshot(x[0])["flows"][-1][3]["dubbing"]["provider"]==expected
            control.unlink(missing_ok=True)
            # Delimiters inside a string, including escaped quote and
            # backslash, must not count against structural depth.
            for port in (rp,cp):
                x=seed();pin_path(runtime,x[1]).write_text(json.dumps({"tts_provider":"moss-tts","ignored":'["\\{]'*6000}))
                assert call(port,x[0],x[2])[0]==200
                assert snapshot(x[0])["flows"][-1][3]["dubbing"]["provider"]=="moss-tts"
            print("PASS paired depth 127/128/6000 open containers, ignored strings, pin409 vs control default",flush=True)
            ids=[seed() for _ in range(3)]
            for x in ids:pin_path(runtime,x[1]).write_text('{"tts_provider":"moss-tts"}')
            before=[snapshot(x[0]) for x in ids]
            release.unlink();marker.unlink(missing_ok=True)
            s=None
            with ThreadPoolExecutor(max_workers=1) as pool:
                first=pool.submit(call,cp,ids[0][0],ids[0][2])
                try:
                    s=raw_closed(cp,ids[1][0],ids[1][2])
                    wait(lambda:marker.exists() and len(marker.read_text().splitlines())>=2,seconds=10)
                    assert not first.done()
                    begin=time.monotonic()
                    assert f.request(cp,"/health")[0]==200
                    assert f.request(cp,"/ready")[0]==200
                    assert time.monotonic()-begin<3.0
                    assert not release.exists(),"health completed only after held read was released"
                    assert call(cp,ids[2][0],ids[2][2])==(503,{"detail":"workdir scanner busy"})
                    assert snapshot(ids[2][0])==before[2]
                    s.shutdown(socket.SHUT_RDWR);s.close();s=None
                    time.sleep(.8)
                    # Disconnected job must retain its worker quota until
                    # the read drains, not spawn unbounded replacements.
                    assert call(cp,ids[2][0],ids[2][2])[0]==503
                finally:
                    if s:s.close()
                    release.touch()
                got=first.result(timeout=20)
                assert got[0]==200,got
            wait(lambda:call(cp,ids[2][0],ids[2][2])[0]==200,seconds=10)
            assert snapshot(ids[0][0])["flows"][-1][3]["dubbing"]["provider"]=="moss-tts"
            assert snapshot(ids[1][0])==before[1],"disconnected retry must not enqueue after held read"
            assert sql_no_claim()=="0"
            print("PASS actual held pin reads keep health responsive, shared capacity bounded, disconnect rollback/no late enqueue, recovery",flush=True)
        finally:
            release.touch()
            if c:f.stop(c)
            if r:f.stop(r)
def sql_no_claim():
    from download_ordinary_claim_differential import sql
    return sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
