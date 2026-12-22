"""Exercise a C yt-dlp streaming attempt against disposable PostgreSQL."""

import json
import os
import subprocess
import tempfile
import uuid
from pathlib import Path
from urllib.parse import urlparse


ROOT = Path(__file__).resolve().parents[3]
BINARY = Path(os.environ.get(
    "VIDEOROLL_DOWNLOAD_PROGRESS_TEST",
    str(ROOT / "backend/c/.deps/cmake-build/vr_download_progress_test"),
)).resolve()
DATABASE_URL = os.environ.get(
    "DATABASE_URL", "postgresql://postgres@127.0.0.1:55432/postgres"
)
FAKE = ROOT / "backend/c/tests/fake_download_ytdlp.py"
FAKE_FFPROBE = ROOT / "backend/c/tests/fake_ffprobe.py"
parsed = urlparse(DATABASE_URL)
database = parsed.path.lstrip("/")
assert parsed.hostname in ("127.0.0.1", "localhost") and parsed.port == 55432
assert database and BINARY.is_file() and FAKE.is_file() and FAKE_FFPROBE.is_file(), (
    DATABASE_URL, BINARY, FAKE, FAKE_FFPROBE
)


def sql(statement):
    return subprocess.check_output([
        "docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
        "-d", database, "-Atq", "-v", "ON_ERROR_STOP=1", "-c", statement,
    ], text=True).strip()


def lit(value):
    return "'" + str(value).replace("'", "''") + "'"


task, workflow, job = (str(uuid.uuid4()) for _ in range(3))
with tempfile.TemporaryDirectory(prefix="videoroll-download-attempt-") as temp:
    root = Path(temp)
    storage = root / "storage"
    storage.mkdir()
    directory_key = f"v2/raw/{task}/{workflow}"
    try:
        sql(
            "INSERT INTO app_settings(key,value_json,version) VALUES"
            "('workflow.global_pause','{\"paused\":false}'::jsonb,1),"
            "('workflow.youtube_download_concurrency','{\"max_concurrent\":2}'::jsonb,1),"
            "('youtube.settings','{\"cookies_enabled\":false,"
            "\"parallel_download_enabled\":true,"
            "\"parallel_download_connections\":8}'::jsonb,1)"
            " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json,"
            "version=app_settings.version+1;"
            "INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,source_url) VALUES("
            + lit(task) + ",'youtube','authorized','created'::task_status,'rust',"
            + lit("https://youtu.be/0123456789A") + ");"
            "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES("
            + lit(workflow) + "," + lit(task)
            + ",1,'running','download','{\"manual_download_only\":true}'::jsonb);"
            "INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,"
            "workflow_id,task_id,stage,generation,attempt_count,max_attempts) VALUES("
            + lit(job) + "," + lit("download-attempt-test:" + job)
            + ",'rust-v2','pending','{}'::jsonb," + lit(workflow) + "," + lit(task)
            + ",'download',1,0,1)"
        )
        env = os.environ.copy()
        env["VIDEOROLL_V2_YT_DLP"] = str(FAKE)
        env["VIDEOROLL_V2_STORAGE_ROOT"] = str(storage)
        env["VIDEOROLL_V2_FFPROBE"] = str(FAKE_FFPROBE)
        args_log = root / "yt-dlp-args.jsonl"
        env["VIDEOROLL_FAKE_YTDLP_ARGS"] = str(args_log)
        result = subprocess.run([
            str(BINARY), "run", DATABASE_URL, task, workflow,
            "https://youtu.be/0123456789A", directory_key,
        ], env=env, capture_output=True, text=True, timeout=30)
        assert result.returncode == 0, result.stderr
        receipt = json.loads(result.stdout)
        expected_key = f"{directory_key}/native-tv-android-web/source.mp4"
        assert receipt == {
            "claimed": True, "storage_key": expected_key,
            "size_bytes": len(b"offline-video-fixture"), "duration_ms": 61500,
        }, receipt
        output = storage / expected_key
        assert output.read_bytes() == b"offline-video-fixture"
        logged_args = [json.loads(line) for line in args_log.read_text().splitlines()]
        attempts = [args for args in logged_args if "-o" in args]
        assert len(attempts) == 2, logged_args
        assert "/native/source.%(ext)s" in attempts[0][attempts[0].index("-o") + 1]
        assert "/native-tv-android-web/source.%(ext)s" in attempts[1][attempts[1].index("-o") + 1]
        assert attempts[1][attempts[1].index("--extractor-args") + 1] == \
            "youtube:player_client=tv,android_sdkless,web"
        progress = json.loads(sql(
            "SELECT jsonb_build_object('job',download_stage_job_id::text,"
            "'bytes',download_stage_bytes,'total',download_stage_total_bytes,"
            "'percent',download_stage_percent) FROM tasks WHERE id=" + lit(task)
        ))
        assert progress == {"job": job, "bytes": 4096, "total": 4096, "percent": 95}, progress
        state = json.loads(sql(
            "SELECT jsonb_build_object('status',status,'attempts',attempt_count,"
            "'has_lease',lease_token IS NOT NULL) FROM operation_inbox WHERE id=" + lit(job)
        ))
        assert state == {"status": "running", "attempts": 1, "has_lease": True}, state
        print("C yt-dlp fallback, completed-file probe and progress lease PASS")
    finally:
        sql(
            "DELETE FROM workflow_events WHERE workflow_id IN "
            "(SELECT id FROM vr2_workflows WHERE task_id=" + lit(task) + ");"
            "UPDATE tasks SET download_stage_job_id=NULL WHERE id=" + lit(task) + "::uuid;"
            "DELETE FROM operation_inbox WHERE task_id=" + lit(task) + ";"
            "DELETE FROM pipeline_runs WHERE task_id=" + lit(task) + ";"
            "DELETE FROM tasks WHERE id=" + lit(task) + "::uuid"
        )
