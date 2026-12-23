#!/usr/bin/env python3
"""Fault-inject the bounded dictionary HTTP worker's detached pthread startup.

Disposable PG18 and synthetic archives only. A marker arms exactly one
detached pthread_create after /health and /ready, preserving startup threads.
Works with debug binary and optionally ASan (VR_TEST_ASAN_PRELOAD).
"""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import dictionary_import_http_differential as http
import dictionary_import_persist_differential as persist

# Same test-only detached EAGAIN technique as deferred_thread_failure.py.
GUARD=r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
int pthread_create(pthread_t *thread,const pthread_attr_t *attr,
                   void *(*start)(void *),void *arg) {
    int (*real_create)(pthread_t *,const pthread_attr_t *,void *(*)(void *),void *)=
        dlsym(RTLD_NEXT,"pthread_create");
    if(!real_create)abort();
    int detached=0;
    const char *arm=getenv("VR_TEST_THREAD_ARM");
    if(arm&&attr&&pthread_attr_getdetachstate(attr,&detached)==0&&
       detached==PTHREAD_CREATE_DETACHED&&unlink(arm)==0){
        const char *marker=getenv("VR_TEST_THREAD_MARKER");
        if(!marker)abort();
        int fd=open(marker,O_WRONLY|O_APPEND|O_CREAT|O_CLOEXEC,0600);
        if(fd<0||write(fd,"EAGAIN\n",7)!=7||close(fd)!=0)abort();
        return EAGAIN;
    }
    return real_create(thread,attr,start,arg);
}
"""
def files(root):
    # Includes directory entries, not only file contents: a rejected startup
    # may not create any archive root or temporary directory.
    return {str(p.relative_to(root)):None if p.is_dir() else hashlib.sha256(p.read_bytes()).hexdigest()
            for p in root.rglob("*") if not p.name.endswith(".log")}
def main():
    db=fixture.initialize()
    persist.gate="true"
    with tempfile.TemporaryDirectory(prefix="vr-dictionary-thread-fail-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";arm=root/"arm";marker=root/"marker"
        src.write_text(GUARD)
        subprocess.run(["cc","-shared","-fPIC","-Wall","-Wextra","-Werror",str(src),"-o",str(so),"-ldl","-pthread"],check=True)
        original=fixture.env_for
        preload=os.environ.get("VR_TEST_ASAN_PRELOAD")
        fixture.env_for=lambda path,db:dict(original(path,db),
            LD_PRELOAD=(preload+":" if preload else "")+str(so),
            ASAN_OPTIONS="abort_on_error=1:detect_leaks=0",VR_TEST_THREAD_ARM=str(arm),VR_TEST_THREAD_MARKER=str(marker))
        counter=0
        try:
            for name,prefix,headers,starter in [
                ("api","/api/v1",read.API,fixture.start),
                ("service","",read.HEADER,read.service)]:
                storage=root/name;storage.mkdir();instance=starter(fixture.C,storage,db)
                try:
                    port=instance[2]
                    def healthy():
                        assert read.call(port,"/health",{})[0]==200
                        if prefix:assert read.call(port,"/ready",{})[0]==200
                        assert instance[0].poll() is None
                    healthy()
                    before=persist.raw_state();archive_before=files(storage)
                    raw=b"word,translation\nExample,fixture\n"
                    fields={"slug":"thread-eagain-"+name,"source_lang":"en"}
                    # Two consecutive failures prove the shared FS worker count
                    # and per-listener dictionary admission are released once.
                    for _ in range(2):
                        arm.touch();got=http.call(port,prefix,headers,"test.csv",raw,fields)
                        counter+=1
                        assert got==(500,{"detail":"internal server error"}),(name,got)
                        assert not arm.exists() and marker.read_text()=="EAGAIN\n"*counter
                        assert persist.raw_state()==before and files(storage)==archive_before
                        healthy()
                    got=http.call(port,prefix,headers,"test.csv",raw,fields)
                    assert got[0]==200 and got[1]["parsed"]==got[1]["upserted"]==1,got
                    assert got[1]["sha256"]==hashlib.sha256(raw).hexdigest()
                    after=persist.raw_state()
                    assert len(after["sources"])==len(before["sources"])+1
                    assert len(after["entries"])==len(before["entries"])+1
                    assert len(after["batches"])==len(before["batches"])+1
                    batch=next(b for b in after["batches"] if b["id"]==got[1]["batch_id"])
                    path=Path(batch["archive_path"])
                    assert path.resolve().is_relative_to((storage/"dictionary"/"imports").resolve()) and path.read_bytes()==raw
                    healthy()
                finally:
                    fixture.stop(instance)
                    logs="\n".join(p.read_text(errors="replace") for p in storage.glob("*.log"))
                    assert "ERROR: AddressSanitizer" not in logs,logs[-12000:]
                    assert instance[0].returncode in (0,-15),(instance[0].returncode,logs[-4000:])
        finally:fixture.env_for=original
        print("PASS four injected dictionary worker EAGAIN across API/HMAC; complete 500, exact DB/files unchanged, healthy, both uploads recover")
if __name__=="__main__":
    try:main()
    finally:
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
