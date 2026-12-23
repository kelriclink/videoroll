"""Slow integration test: a stalled yt-dlp child is killed and retried on the same backend."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import urlparse
from uuid import uuid4

ROOT=Path(__file__).resolve().parents[3]
BINARY=Path(os.environ["VIDEOROLL_DOWNLOAD_PROGRESS_TEST"]).resolve()
DB=os.environ["DATABASE_URL"]
parsed=urlparse(DB)
assert parsed.hostname=="127.0.0.1" and parsed.port==55432 and parsed.path=="/postgres"
assert BINARY.is_file()

def sql(q):
    return subprocess.check_output(["docker","exec","videoroll-worker-test","psql","-U","postgres",
                                    "-Atq","-v","ON_ERROR_STOP=1","-c",q],text=True).strip()

task,flow,job=(str(uuid4()) for _ in range(3))
with tempfile.TemporaryDirectory(prefix="videoroll-download-stall-") as directory:
    root=Path(directory)
    storage=root/"objects"
    storage.mkdir()
    binary=root/"fake-stall.py"
    binary.write_text("""#!/usr/bin/env python3
import os, pathlib, sys, time
args=sys.argv[1:]
if "--version" in args:
    print("2026.01.01")
    sys.exit(0)
output=pathlib.Path(args[args.index("-o")+1].replace("%(ext)s","mp4"))
log=pathlib.Path(os.environ["STALL_LOG"])
first=not log.exists()
with log.open("a") as handle:
    handle.write(output.parent.name+"\\n")
if first:
    pathlib.Path(os.environ["STALL_PID"]).write_text(str(os.getpid()))
    print("[download] vr2|1|100000000|NA|NA|NA|1%",flush=True)
    time.sleep(160)
    sys.exit(2)
output.write_bytes(b"offline-video-fixture")
print("[download] vr2|21|21|NA|NA|NA|100%",flush=True)
""")
    binary.chmod(0o700)
    sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":false}'),"
        "('youtube.settings','{\"cookies_enabled\":false,\"parallel_download_enabled\":false}')"
        " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json;"
        f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,source_url) VALUES"
        f"('{task}','youtube','authorized','created','rust','https://youtu.be/0123456789A');"
        f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        f" VALUES('{flow}','{task}',1,'running','download','{{\"manual_download_only\":true}}');"
        f"INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,max_attempts)"
        f" VALUES('{job}','{flow}','{task}','download',1,'stall:{job}','pending',1)")
    env=dict(os.environ,VIDEOROLL_V2_YT_DLP=str(binary),VIDEOROLL_V2_STORAGE_ROOT=str(storage),
             VIDEOROLL_V2_FFPROBE=str(ROOT/"backend/c/tests/fake_ffprobe.py"),
             STALL_LOG=str(root/"calls"),STALL_PID=str(root/"pid"))
    try:
        prefix=f"v2/raw/{task}/{flow}"
        result=subprocess.run([str(BINARY),"run",DB,task,flow,"https://youtu.be/0123456789A",prefix],
                              env=env,capture_output=True,text=True,timeout=150)
        assert result.returncode==0,(result.stdout,result.stderr)
        receipt=json.loads(result.stdout)
        assert receipt["claimed"] and receipt["storage_key"]==prefix+"/native/source.mp4",receipt
        assert (storage/receipt["storage_key"]).read_bytes()==b"offline-video-fixture"
        assert (root/"calls").read_text().splitlines()==["native","native"]
        assert sql(f"SELECT attempts FROM vr2_jobs WHERE id='{job}'")=="1"
        assert not Path("/proc", (root/"pid").read_text()).exists(),"stalled child survived"
        print("PASS stalled transfer killed, same-backend retry, original lease and completed media",flush=True)
    finally:
        sql(f"UPDATE tasks SET download_stage_job_id=NULL WHERE id='{task}';"
            f"DELETE FROM workflow_events WHERE workflow_id='{flow}';"
            f"DELETE FROM operation_inbox WHERE id='{job}';DELETE FROM pipeline_runs WHERE id='{flow}';"
            f"DELETE FROM tasks WHERE id='{task}'")
