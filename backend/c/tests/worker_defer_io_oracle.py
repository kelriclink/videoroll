#!/usr/bin/env python3
"""Exact source-extracted typed syscall adapter, with fake settlement only.

No PostgreSQL, network, downloader or worker startup. Actual SQL behavior
remains covered separately by the existing guarded differential fixtures.
"""
import pathlib
import subprocess
import tempfile

src = pathlib.Path(__file__).resolve().parents[1]
failure = (src / "src/services/worker_failure.c").read_text()
adapter = failure[failure.index("bool vr_download_worker_defer_io("):
                  failure.index("bool vr_download_worker_scope_defer(")]
guard = (src / "src/services/download_reuse.c").read_text()
# Ensure the exact existing post-guard, pause-first scope was wired, not a
# generic HTTP/error path or the unqualified historical recovery path.
assert guard.count("vr_download_worker_defer_io(") == 1
assert """if (suspended) return vr_download_worker_defer(database,&lease,NULL,error);
        if (outside_scope) return vr_download_worker_scope_defer(database,&lease,outside_scope,error);
        if (original.system_errno==ENOSPC)
            return vr_download_worker_defer_io(database,&lease,&original,error);""" in guard

driver = r'''
#include "videoroll/download_runtime.h"
#include "videoroll/worker_policy.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
struct vr_db_pool { int dummy; };
static unsigned calls;
static bool settle_ok;
static struct vr_db_pool db;
static vr_download_job_lease own;

bool vr_download_worker_defer(vr_db_pool *database,const vr_download_job_lease *lease,
                              const char *reason,vr_error *error) {
    ++calls;
    assert(database==&db && lease==&own);
    assert(!strcmp(reason,"disk space unavailable"));
    if(!settle_ok) vr_error_set(error,VR_ERROR_CONFLICT,"pause lease no longer owned");
    return settle_ok;
}
''' + adapter + r'''
int main(void) {
    vr_error source, error;
    const char *messages[]={"disk space unavailable","upstream connection unavailable",
         "HTTP 503","No space left on device","", "ordinary error"};
    const int errnos[]={0,EACCES,EROFS,EIO,ETIMEDOUT,ECONNREFUSED,ENOSPC};
    unsigned cases=0;
    for (int code=VR_ERROR_NONE; code<=VR_ERROR_LOCK_BUSY; ++code) {
        for(size_t m=0;m<sizeof(messages)/sizeof(messages[0]);++m) {
            for(size_t n=0;n<sizeof(errnos)/sizeof(errnos[0]);++n) {
                for(unsigned ok=0;ok<2U;++ok) {
                    calls=0; settle_ok=ok!=0;
                    vr_error_set_io(&source,(vr_error_code)code,errnos[n],messages[m]);
                    vr_error_clear(&error);
                    bool result=vr_download_worker_defer_io(&db,&own,&source,&error);
                    bool expected=errnos[n]==ENOSPC;
                    assert(calls==(unsigned)expected);
                    assert(result==(expected&&settle_ok));
                    if (!expected) assert(error.code==VR_ERROR_INVALID_ARGUMENT);
                    else if (!settle_ok) assert(error.code==VR_ERROR_CONFLICT);
                    assert(source.system_errno==errnos[n] && !strcmp(source.message,messages[m]));
                    ++cases;
                }
            }
        }
    }
    calls=0;
    vr_error_set_io(&source,VR_ERROR_INTERNAL,ENOSPC,"old syscall failure");
    vr_error_set(&source,VR_ERROR_UNAVAILABLE,"disk space unavailable");
    assert(source.system_errno==0);
    assert(!vr_download_worker_defer_io(&db,&own,&source,&error));
    vr_error_set_io(&source,VR_ERROR_INTERNAL,ENOSPC,"real syscall");
    assert(!vr_download_worker_defer_io(NULL,&own,&source,&error));
    assert(!vr_download_worker_defer_io(&db,NULL,&source,&error));
    assert(!vr_download_worker_defer_io(&db,&own,NULL,&error));
    assert(!vr_download_worker_defer_io(&db,&own,&source,NULL));
    assert(calls==0);
    printf("PASS %u typed syscall adapter pairs + 5 reject/clear guards; exact reason and failed-settlement propagation\n",cases);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="vr-worker-defer-io-") as tmp:
    t=pathlib.Path(tmp)
    (t/"driver.c").write_text(driver)
    subprocess.run(["cc","-std=c17","-Wall","-Wextra","-Werror","-Wpedantic",
                    "-Wconversion","-Wshadow","-Wstrict-prototypes","-I",str(src/"include"),
                    str(src/"src/services/worker_policy.c"),str(src/"src/app/error.c"),
                    str(t/"driver.c"),"-o",str(t/"test")],check=True)
    subprocess.run([str(t/"test")],check=True)
