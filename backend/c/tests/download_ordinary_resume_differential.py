#!/usr/bin/env python3
"""Real historical hard-link survives transaction failure and is reused on lease expiry.

Rust commits asset metadata and storage registration prior to scheduler settlement;
C commits them with the scheduler. The old file and immutable asset proof must
remain intact and the next attempt must not transfer bytes or duplicate stages.
"""
import json
from pathlib import Path
import subprocess
import tempfile
import threading
from http.server import ThreadingHTTPServer
import source_recovery_differential as f
from download_ordinary_run_differential import FAKE,snapshot
from download_ordinary_reuse_differential import wait,stop
from download_ordinary_historical_differential import historical
from downloaded_cover_differential import Proxy
from download_ordinary_claim_differential import seed,sql

def main():
    proxy=ThreadingHTTPServer(("127.0.0.1",0),Proxy)
    thread=threading.Thread(target=proxy.serve_forever,daemon=True);thread.start()
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-ordinary-resume-") as tmp:
            root=Path(tmp);media=root/"fixture.mp4"
            subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=160x90:d=1",
                "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
            fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
            (root/"info.json").write_text(json.dumps({"id":"0123456789A","title":"resume","duration":1,
                "thumbnail":"http://i.ytimg.com/blue"}))
            settings=json.dumps({"cookies_enabled":False,"parallel_download_enabled":False,
                                 "proxy":f"http://127.0.0.1:{proxy.server_port}"})
            sql(f"INSERT INTO app_settings(key,value_json) VALUES('youtube.settings','{settings}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
            seed(stage="subtitle",workflow_stage="subtitle",state="running",until="now()+interval '15 minutes'")
            results=[]
            for backend in ("rust","c"):
                e,env,key,asset=historical(root,db,media,"sidecar")
                t,w,j=e
                sql(f"UPDATE vr2_jobs SET max_attempts=3 WHERE id='{j}';UPDATE tasks SET error_code=NULL,error_message=NULL WHERE id='{t}'")
                sql(f"""CREATE FUNCTION fixture_fail_ordinary_cursor() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN IF NEW.id='{w}'::uuid AND NEW.current_stage='subtitle'
                    THEN RAISE EXCEPTION 'fixture ordinary cursor failure after source link'; END IF;
                RETURN NEW; END $$;
                CREATE TRIGGER fixture_fail_ordinary_cursor BEFORE UPDATE ON pipeline_runs
                    FOR EACH ROW EXECUTE FUNCTION fixture_fail_ordinary_cursor()""")
                def rust_start(logpath):
                    with logpath.open("wb") as log:
                        return subprocess.Popen([str(f.RUST),"trial-worker","--task",t,"--workflow",w],
                            env={**env,"RUST_LOG":"info"},stdout=log,stderr=log)
                try:
                    if backend=="rust":
                        logpath=root/"rust-fail.log";proc=rust_start(logpath)
                        try:wait(lambda:"fixture ordinary cursor failure after source link" in logpath.read_text(),25)
                        finally:stop(proc)
                    else:
                        failure=subprocess.run([str(f.C),"download-ordinary-run",t,w],env=env,
                            capture_output=True,text=True,timeout=25)
                        # libpq-facing error intentionally redacts PostgreSQL details.
                        assert failure.returncode!=0 and "PostgreSQL rejected a parameterized query" in failure.stderr,failure
                    raw=root/key
                    assert raw.read_bytes()==media.read_bytes()
                    inode=raw.stat().st_ino
                    before=snapshot(e)
                    assert before["job"]["state"]=="running" and before["job"]["attempts"]==1
                    assert before["event"] is None and before["subtitle"] is None
                    assert sql(f"SELECT count(*) FROM assets WHERE task_id='{t}' AND kind='video_raw'::asset_kind AND id='{asset}'")=="1"
                    if backend=="c":
                        assert raw.stat().st_nlink>=2
                        assert before["meta"] is None and len(before["assets"])==1
                    else:assert before["meta"] and len(before["assets"])==3
                    calls=Path(env["CALLS"]).read_text()
                    assert calls=="native\n"
                finally:
                    sql("DROP TRIGGER fixture_fail_ordinary_cursor ON pipeline_runs; DROP FUNCTION fixture_fail_ordinary_cursor()")
                sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{j}'")
                if backend=="rust":
                    proc=rust_start(root/"rust-retry.log")
                    try:wait(lambda:sql(f"SELECT state FROM vr2_jobs WHERE id='{j}'")=="succeeded")
                    finally:stop(proc)
                else:
                    run=subprocess.run([str(f.C),"download-ordinary-run",t,w],env=env,capture_output=True,text=True,timeout=25)
                    assert run.returncode==0 and "settled: yes" in run.stdout,run
                assert raw.stat().st_ino==inode and raw.read_bytes()==media.read_bytes()
                assert Path(env["CALLS"]).read_text()==calls
                after=snapshot(e)
                assert after["flow"]==["running","subtitle"] and after["job"]["attempts"]==2,after
                assert after["job"]["result"]["source"]=="existing_asset" and after["job"]["lease_cleared"]
                assert sql(f"SELECT count(*) FROM assets WHERE id='{asset}' AND task_id='{t}' AND duration_ms=1000")=="1"
                assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{w}' AND stage='subtitle'")=="1"
                assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{j}' AND kind='job.succeeded'")=="1"
                # C atomic rollback left no metadata/cover, Rust's earlier
                # ingest transaction committed those before cursor failure.
                after["assets"]=[x for x in after["assets"] if x["kind"]=="video_raw"]
                after.pop("meta")
                results.append(after)
            assert results[0]==results[1],results
            print("PASS historical post-link cursor failure: same inode, exact old proof, expired lease reuse and one Subtitle receipt, no new transfer")
    finally:
        proxy.shutdown();proxy.server_close();thread.join(timeout=3)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":main()
