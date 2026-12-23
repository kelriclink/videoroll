#!/usr/bin/env python3
"""Real subprocess framed stdout: Rust LinesCodec vs native C bounded UTF-8."""
import json
from pathlib import Path
import subprocess
import tempfile

import source_recovery_differential as f
from download_ordinary_claim_differential import sql
from download_ordinary_next_differential import setting,events
from download_ordinary_run_differential import setup,snapshot
from download_ordinary_reuse_differential import wait,stop

FAKE=r"""#!/usr/bin/env python3
import os,pathlib,sys,time
args=sys.argv[1:]
assert "-o" in args
out=pathlib.Path(args[args.index("-o")+1].replace("%(ext)s","mp4"))
out.with_suffix(".mp4.part").write_bytes(b"retained partial")
mode=os.environ["MODE"]
ready=pathlib.Path(os.environ["READY"]);release=pathlib.Path(os.environ["RELEASE"])
line=b"vr2|123|246|NA|NA|NA|50%"
ready.touch()
if mode=="exact":
    os.write(1,line.ljust(8192,b" ")+b"\n")
elif mode=="crlf":
    os.write(1,line.ljust(8191,b" ")+b"\r\n")
elif mode=="split":
    # UTF-8 code point and a progress line split across reads.
    os.write(1,b"valid \xf0\x9f")
    time.sleep(.15);os.write(1,b"\x98\x80\r\n")
    os.write(1,line[:9]);time.sleep(.15);os.write(1,line[9:]+b"\r\n")
elif mode=="nul":
    # NUL is legal UTF-8 but not a numeric field terminator. Rust ignores
    # the malformed reported percent, falls back to total-derived 50.
    os.write(1,b"vr2|123|246|NA|NA|NA|80%\x00suffix\n")
elif mode=="burst":
    # More complete frames than a C control-cycle budget, same pipe write.
    os.write(1,b"vr2|0|246|NA|NA|NA|0%\n"*20+line+b"\n")
elif mode=="eof":
    os.write(1,line)
    os.close(1)
elif mode=="over":
    os.write(1,b"x"*8193+b"\n")
elif mode=="over-crlf":
    os.write(1,b"x"*8192+b"\r\n")
elif mode=="bad-utf8":
    os.write(1,line+b"\n");time.sleep(.15)
    os.write(1,b"invalid \xed\xa0\x80 private-token-should-not-persist\n")
elif mode=="bad-eof":
    os.write(1,b"invalid \xf0\x9f")
    os.close(1)
else:raise AssertionError(mode)
for _ in range(250):
    if release.exists():break
    time.sleep(.1)
else:sys.exit(3)
sys.exit(1)
"""

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-ordinary-frames-") as tmp:
        root=Path(tmp)
        fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
        setting("youtube.settings",{"cookies_enabled":False,"parallel_download_enabled":False})
        setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
        valid_modes={"exact","crlf","split","nul","burst","eof"}
        for mode in ("exact","crlf","split","nul","burst","eof","over","over-crlf","bad-utf8","bad-eof"):
            results=[]
            for backend in ("rust","c"):
                setting("workflow.global_pause",{"paused":False})
                e,env=setup(root,db,root/"unused.mp4",mode)
                t,w,j=e
                command=([str(f.RUST),"trial-worker","--task",t,"--workflow",w] if backend=="rust"
                         else [str(f.C),"download-ordinary-tick"])
                p=subprocess.Popen(command,env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
                try:
                    wait(lambda:Path(env["READY"]).exists())
                    if mode in valid_modes:
                        # The frame must be recorded before the child exits:
                        # includes EOF with no LF, while other streams live.
                        wait(lambda:sql(f"SELECT COALESCE(download_stage_percent,-1) FROM tasks WHERE id='{t}'")=="50")
                        assert p.poll() is None
                        Path(env["RELEASE"]).touch()
                    wait(lambda:sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.failed_attempt'")=="1")
                    if backend=="c":
                        out,err=p.communicate(timeout=12)
                        assert p.returncode==0,(out,err)
                finally:
                    if p.poll() is None:stop(p)
                s=snapshot(e)
                assert s["job"]["state"]=="failed" and s["job"]["attempts"]==1 and s["job"]["lease_cleared"],s
                expected=("stage is not available: yt-dlp native: unclassified extractor failure"
                    if mode in valid_modes else "stage is not available: yt-dlp exceeded bounded progress output line")
                assert s["job"]["error"]==expected,(mode,backend,s)
                assert events(e)==1 and s["assets"]==[] and s["subtitle"] is None
                assert "private-token-should-not-persist" not in json.dumps(s)
                assert (root/f"v2/raw/{t}/native/source.mp4.part").read_bytes()==b"retained partial"
                if mode in valid_modes or mode=="bad-utf8":
                    assert s["progress"]==[123,246,50],s
                else:
                    assert not Path(env["RELEASE"]).exists()
                results.append(s)
            assert results[0]==results[1],(mode,results)
            print("PASS Rust/C subprocess frames",mode,flush=True)
        print("PASS bounded stream frames: exact 8192, CRLF raw budget, split UTF-8, NUL numeric semantics, EOF live, oversize/invalid UTF-8 fixed errors")
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
