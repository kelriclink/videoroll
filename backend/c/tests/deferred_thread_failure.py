#!/usr/bin/env python3
"""Inject EAGAIN once per arm into the deferred HTTP worker startup path.

Only the isolated API child receives LD_PRELOAD. A file marker arms one
detached pthread_create after /health and /ready; no real worker is started.
"""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import source_recovery_differential as f
import subtitle_context_write_differential as ctx
import subtitle_dictionary_write_differential as write
import manual_dubbing_admission_differential as dub

GUARD = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start)(void *), void *arg) {
    int (*real_create)(pthread_t *, const pthread_attr_t *,
                       void *(*)(void *), void *) = dlsym(RTLD_NEXT, "pthread_create");
    if (!real_create) abort();
    int detached = 0;
    const char *arm = getenv("VR_TEST_THREAD_ARM");
    if (arm && attr && pthread_attr_getdetachstate(attr, &detached) == 0 &&
        detached == PTHREAD_CREATE_DETACHED && unlink(arm) == 0) {
        const char *marker = getenv("VR_TEST_THREAD_MARKER");
        if (!marker) abort();
        int fd = open(marker, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0 || write(fd, "EAGAIN\n", 7) != 7 || close(fd) != 0) abort();
        return EAGAIN;
    }
    return real_create(thread, attr, start, arg);
}
"""

def files(root):
    return {str(p.relative_to(root)):hashlib.sha256(p.read_bytes()).hexdigest()
            for p in root.rglob("*") if p.is_file() and p.name != f.C.name+".log"}

def main():
    db=f.initialize();write.gate="false"
    with tempfile.TemporaryDirectory(prefix="vr-deferred-thread-fail-") as tmp:
        root=Path(tmp);storage=root/"storage";storage.mkdir()
        runtime=root/"runtime";runtime.mkdir()
        arm=root/"arm";marker=root/"marker";src=root/"guard.c";so=root/"guard.so"
        src.write_text(GUARD)
        subprocess.run(["cc","-shared","-fPIC","-Wall","-Wextra","-Werror",
                        str(src),"-o",str(so),"-ldl","-pthread"],check=True)
        orig=f.env_for
        preload=os.environ.get("VR_TEST_ASAN_PRELOAD")
        f.env_for=lambda path,db:dict(orig(path,db),
            LD_PRELOAD=(preload+":" if preload else "")+str(so),
            ASAN_OPTIONS="abort_on_error=1:detect_leaks=0",
            VR_TEST_THREAD_ARM=str(arm),VR_TEST_THREAD_MARKER=str(marker),
            VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime),VIDEOROLL_V2_YOUDUB_PYTHON=str(runtime/"python"),
            VIDEOROLL_V2_YOUDUB_BRIDGE=str(runtime/"bridge"))
        inst=None
        try:inst=f.start(f.C,storage,db)
        finally:f.env_for=orig
        try:
            port=inst[2]
            def healthy():
                assert f.request(port,"/health")[0]==200
                assert f.request(port,"/ready")[0]==200
                assert inst[0].poll() is None
            healthy()
            c=ctx.seed(storage);t,p=dub.seed(legacy=True,roots=(storage,))
            def put():
                return write.call(port,"/api/v1"+ctx.path(c["task"]),"PUT",ctx.NEW,
                                  {"x-videoroll-v2-internal-token":f.TOKEN})
            def post():return dub.call(port,t,p)
            def snapshot():
                tables=("tasks","subtitle_jobs","dubbing_jobs","assets","storage_objects",
                        "vr2_workflows","vr2_jobs","workflow_events")
                # Full rows (including timestamps, ownership and lease/attempt
                # columns), not only normalized differential DTOs.
                rows=f.sql("SELECT jsonb_build_array("+",".join(
                    f"(SELECT jsonb_agg(to_jsonb(x) ORDER BY to_jsonb(x)::text) FROM {table} x)"
                    for table in tables)+")::text")
                return rows,files(storage)
            # Fail twice for each route; a leaked shared lane quota would
            # reject the second attempt or first recovery with 503.
            for n,invoke in enumerate((put,put,post,post),start=1):
                before=snapshot();arm.touch()
                got=invoke()
                assert got==(500,{"detail":"internal server error"}),(n,got)
                assert not arm.exists() and marker.read_text()=="EAGAIN\n"*n
                assert snapshot()==before,(n,"DB or storage mutated")
                healthy()
            got=put();assert got[0]==200 and got[1]["available"],got
            assert (storage/got[1]["key"]).is_file()
            assert ctx.get_pointer(c)["artifacts"]["translation_context_key"]==got[1]["key"]
            before=dub.snapshot(t)
            got=post();assert got[0]==200 and got[1]["status"]=="pending",got
            assert len(dub.snapshot(t)["jobs"])==len(before["jobs"])+1
            assert f.sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            healthy()
            print("PASS four injected detached pthread EAGAIN: borrowed context PUT and copied manual dubbing body return 500, exact DB/storage unchanged, quota recovered, both routes subsequently succeed",flush=True)
        finally:
            f.stop(inst)
            log=(storage/(f.C.name+".log")).read_text(errors="replace")
            assert "ERROR: AddressSanitizer" not in log,log[-12000:]
            assert inst[0].returncode in (0,-15), (inst[0].returncode,log[-4000:])
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
