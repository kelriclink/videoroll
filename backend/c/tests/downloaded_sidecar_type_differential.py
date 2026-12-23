#!/usr/bin/env python3
"""Downloaded sidecar type/proof: exact Rust worker failure or recovery."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading
from http.server import ThreadingHTTPServer

import source_recovery_differential as f
from download_ordinary_claim_differential import sql
from download_ordinary_next_differential import setting,events,retire
from download_ordinary_tick_differential import tick
from download_ordinary_run_differential import setup,snapshot
from download_ordinary_reuse_differential import wait,stop
from download_ordinary_io_differential import HOOK
from downloaded_cover_differential import Proxy

FAKE=r"""#!/usr/bin/env python3
import json,os,pathlib,shutil,sys
args=sys.argv[1:]
mode=os.environ["MODE"]
with open(os.environ["CALLS"],"a") as calls:
    if "-o" not in args:
        calls.write("meta\n")
        print(pathlib.Path(os.environ["INFO"]).read_text())
        sys.exit(0)
    out=pathlib.Path(args[args.index("-o")+1].replace("%(ext)s","mp4"))
    calls.write("native\n")
src=pathlib.Path(os.environ["MEDIA"]);shutil.copyfile(src,out)
sidecar=out.with_suffix(".info.json")
if mode=="dir":sidecar.mkdir()
elif mode=="fifo":os.mkfifo(sidecar,0o600)
elif mode=="symlink":sidecar.symlink_to(os.environ["INFO"])
elif mode=="oversize":
    # Sparse file; no allocation of 64 MiB and no actual read is allowed.
    with sidecar.open("wb") as file:file.truncate(64*1024*1024+1)
elif mode=="empty":sidecar.write_bytes(b"")
elif mode=="truncated":sidecar.write_bytes(b"{")
elif mode=="read-eio":sidecar.write_bytes(pathlib.Path(os.environ["INFO"]).read_bytes())
else:raise AssertionError(mode)
print(f"[download] vr2|{src.stat().st_size}|{src.stat().st_size}|NA|NA|NA|100%")
"""

def main():
    proxy=ThreadingHTTPServer(("127.0.0.1",0),Proxy)
    threading.Thread(target=proxy.serve_forever,daemon=True).start()
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-ordinary-sidecar-type-") as tmp:
            root=Path(tmp);media=root/"fixture.mp4"
            subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=160x90:d=1",
                "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
            fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
            base_info=root/"info.json";base_info.write_text(json.dumps({"id":"0123456789A",
                "title":"sidecar fixture","description":"test","duration":1,"uploader":"fixture",
                "thumbnail":"http://i.ytimg.com/blue"}))
            original_info=base_info.read_bytes()
            hook=root/"fault.c";hook.write_text(HOOK.replace("/source.mp4","/source.info.json"))
            library=root/"fault.so"
            subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(hook),"-o",str(library)],check=True)
            setting("youtube.settings",{"cookies_enabled":False,"parallel_download_enabled":False,
                                       "proxy":f"http://127.0.0.1:{proxy.server_port}"})
            setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
            from download_ordinary_claim_differential import seed
            seed(stage="subtitle",workflow_stage="subtitle",state="running",until="now()+interval '15 minutes'")
            for mode in ("dir","fifo","symlink","oversize","empty","truncated","read-eio"):
                results=[]
                recovered=mode in ("empty","truncated")
                budget=2 if mode=="dir" else 1
                for backend in ("rust","c"):
                    setting("workflow.global_pause",{"paused":False})
                    e,env=setup(root,db,media,mode)
                    t,w,j=e
                    sql(f"UPDATE operation_inbox SET max_attempts={budget} WHERE id='{j}'")
                    marker=root/(t+".fault")
                    if mode=="read-eio":env.update(LD_PRELOAD=str(library),INJECT_TASK=t,INJECT_MODE="read",
                        INJECT_ERRNO="5",INJECT_MARKER=str(marker),LC_ALL="C")
                    if backend=="rust":
                        p=subprocess.Popen([str(f.RUST),"trial-worker","--task",t,"--workflow",w],
                            env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                        try:wait(lambda:sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind IN ('job.succeeded','job.failed_attempt')")=="1")
                        finally:stop(p)
                    else:tick(env,True,recovered)
                    s=snapshot(e)
                    sidecar=root/f"v2/raw/{t}/native/source.info.json"
                    assert (root/f"v2/raw/{t}/native/source.mp4").read_bytes()==media.read_bytes()
                    assert base_info.read_bytes()==original_info and events(e)==1
                    calls=Path(env["CALLS"]).read_text().splitlines()
                    assert calls==(["native","meta"] if recovered else ["native"]),(mode,backend,calls)
                    if recovered:
                        assert s["job"]["state"]=="succeeded" and s["flow"]==["running","subtitle"] and s["subtitle"]
                        assert json.loads(sidecar.read_text())["id"]=="0123456789A"
                    else:
                        expected=("file error: Input/output error (os error 5)" if mode=="read-eio"
                                  else "invalid input: downloaded YouTube metadata invalid")
                        assert s["job"]["error"]==expected and s["job"]["lease_cleared"],(mode,backend,s)
                        assert s["job"]["state"]==("pending" if budget==2 else "failed") and s["job"]["attempts"]==1
                        assert s["assets"]==[] and s["subtitle"] is None and s["event"] is None and s["meta"] is None
                        if mode=="dir":assert sidecar.is_dir()
                        if mode=="fifo":assert sidecar.is_fifo()
                        if mode=="symlink":assert sidecar.is_symlink()
                        if mode=="oversize":assert sidecar.stat().st_size==64*1024*1024+1
                        if mode=="read-eio":assert marker.read_text()=="hit\n"
                    results.append(s)
                    if budget==2:retire(e)
                assert results[0]==results[1],(mode,results)
                print("PASS sidecar Rust/C",mode,flush=True)
            print("PASS downloaded sidecar type and proof: invalid objects settle, empty/truncated metadata recovered, actual I/O stays typed")
    finally:
        proxy.shutdown();proxy.server_close()
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
