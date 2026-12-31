#!/usr/bin/env python3
"""Exercise C's synchronous YouTube download response and atomic admission."""

import json
import os
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import uuid
from contextlib import contextmanager
from pathlib import Path
from urllib.parse import urlparse


ROOT = Path(__file__).resolve().parents[3]
BINARY = Path(os.environ.get(
    "VIDEOROLL_C_TEST_BINARY",
    str(ROOT / "backend/c/.deps/cmake-build/videoroll-c"),
)).resolve()
DATABASE_URL = os.environ.get(
    "DATABASE_URL", "postgresql://postgres@127.0.0.1:55432/postgres"
)
database = urlparse(DATABASE_URL).path.lstrip("/")
container = os.environ.get("VIDEOROLL_C_TEST_POSTGRES", "videoroll-worker-test")
assert database and BINARY.is_file(), (DATABASE_URL, BINARY)
token = "c-youtube-download-test-" + uuid.uuid4().hex * 2
storage_root = Path(tempfile.mkdtemp(prefix="videoroll-c-youtube-download-"))
log_path = storage_root / "yt-meta.log"
tracked = []


def psql(*args):
    return ["docker", "exec", "-i", container, "psql", "-U", "postgres",
            "-d", database, "-XAtq", "-v", "ON_ERROR_STOP=1", *args]


def sql(statement):
    return subprocess.check_output(psql("-c", statement), text=True).strip()


@contextmanager
def hold_claim_lock():
    with subprocess.Popen(psql(), stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0) as lock:
        try:
            lock.stdin.write(b"BEGIN; DO $$ BEGIN PERFORM pg_advisory_xact_lock("
                             b"hashtext('videoroll:v2:job-claim')); END $$; SELECT 'ready';\n")
            assert select.select([lock.stdout], [], [], 5)[0] and lock.stdout.readline() == b"ready\n"
            yield
        finally:
            lock.stdin.close()
            assert lock.wait(timeout=5) == 0


def lit(value):
    return "'" + str(value).replace("'", "''") + "'"


def seed(*, owner="rust", status="created", source="youtube", url=None):
    task = str(uuid.uuid4())
    tracked.append(task)
    if url is None and source == "youtube":
        url = "https://www.youtube.com/watch?v=abcdefghijk"
    sql(
        "INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner) VALUES("
        + lit(task) + "," + lit(source) + ","
        + ("NULL" if url is None else lit(url))
        + ",'authorized'," + lit(status) + "::task_status," + lit(owner) + ")"
    )
    return task


def add_asset(task, kind, key, *, write=True):
    if write:
        path = storage_root / key
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes((kind + " fixture bytes").encode())
    sql(
        "INSERT INTO assets(id,task_id,kind,storage_key,size_bytes) VALUES("
        + lit(str(uuid.uuid4())) + "," + lit(task) + "," + lit(kind)
        + "::asset_kind," + lit(key) + "," + str(len((kind + " fixture bytes").encode())) + ")"
    )


def seed_job(task, state):
    workflow, job = str(uuid.uuid4()), str(uuid.uuid4())
    sql(
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES("
        + lit(workflow) + "," + lit(task) + ",1,'running','download');"
        + "INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,"
        "stage,generation,max_attempts,runtime_engine) VALUES("
        + lit(job) + "," + lit("direct-download-test:" + job) + "," + lit(state)
        + ",'{}'::jsonb," + lit(workflow) + "," + lit(task)
        + ",'download',1,4,'rust-v2')"
    )


def post(base, task):
    request = urllib.request.Request(
        f"{base}/api/v1/tasks/{task}/actions/youtube_download",
        data=b"{}",
        headers={
            "x-videoroll-v2-internal-token": token,
            "Content-Type": "application/json",
        },
        method="POST",
    )
    try:
        response = urllib.request.urlopen(request, timeout=30)
    except urllib.error.HTTPError as error:
        response = error
    with response:
        return response.status, json.load(response)


def verify_admission_rollback(base, task):
    # Check all writes, not just disappearance from the worker's pending view.
    def snapshot():
        return sql(f"""SELECT jsonb_build_array(
            (SELECT to_jsonb(t) FROM tasks t WHERE id='{task}'),
            (SELECT count(*) FROM vr2_workflows WHERE task_id='{task}'),
            (SELECT count(*) FROM operation_inbox WHERE task_id='{task}'),
            (SELECT count(*) FROM workflow_events))""")

    def rejects(label, expected=409):
        before = snapshot()
        status, body = post(base, task)
        assert status == expected, (label, status, body)
        if expected == 409:
            assert body["detail"]["code"] == "YOUTUBE_DOWNLOAD_IN_PROGRESS", body
            assert "admission" in body["detail"]["message"], body
        assert snapshot() == before, label
        print(f"PASS manual download {label}: HTTP {status}, no persisted writes", flush=True)

    def setting(key, value):
        sql(f"UPDATE app_settings SET value_json={lit(json.dumps(value))} WHERE key='{key}'")

    assert sql("SHOW server_version_num").startswith("18")
    pause = "workflow.global_pause"
    setting(pause, {"paused": True})
    try:
        rejects("global pause")
    finally:
        setting(pause, {"paused": False})

    quota = "workflow.youtube_download_concurrency"
    blocker = "youtube-download:" + str(uuid.uuid4())
    sql(f"INSERT INTO operation_inbox(id,operation_key,status,lease_until) VALUES("
        f"gen_random_uuid(),'{blocker}','processing',now()+interval '1 minute')")
    setting(quota, {"max_concurrent": 1})
    try:
        rejects("capacity full")
    finally:
        sql(f"DELETE FROM operation_inbox WHERE operation_key='{blocker}'")
        setting(quota, {"max_concurrent": 2})

    with hold_claim_lock():
        rejects("claim lock busy")

    # Make the job ineligible *after* creation, to exercise the rollback
    # branch beyond the admission checks.
    sql(f"""CREATE FUNCTION defer_direct_download() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN NEW.available_at := now()+interval '1 minute'; RETURN NEW; END $$;
        CREATE TRIGGER defer_direct_download BEFORE INSERT ON operation_inbox FOR EACH ROW
        WHEN (NEW.task_id='{task}'::uuid AND NEW.stage='download')
        EXECUTE FUNCTION defer_direct_download()""")
    try:
        rejects("newly created job unclaimable")
    finally:
        sql("DROP TRIGGER defer_direct_download ON operation_inbox; DROP FUNCTION defer_direct_download()")

    # An invalid claim receipt must roll back the newly created rows too.
    sql("""CREATE FUNCTION skip_direct_claim_event() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RETURN NULL; END $$;
        CREATE TRIGGER skip_direct_claim_event BEFORE INSERT ON workflow_events FOR EACH ROW
        WHEN (NEW.kind='job.claimed') EXECUTE FUNCTION skip_direct_claim_event()""")
    try:
        rejects("claim event missing", 500)
    finally:
        sql("DROP TRIGGER skip_direct_claim_event ON workflow_events; DROP FUNCTION skip_direct_claim_event()")


sql(
    "INSERT INTO app_settings(key,value_json,version) VALUES"
    "('workflow.global_pause','{\"paused\":false}'::jsonb,1),"
    "('workflow.youtube_download_concurrency','{\"max_concurrent\":2}'::jsonb,1)"
    " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json,"
    "version=app_settings.version+1"
)


with socket.socket() as probe:
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
base = f"http://127.0.0.1:{port}"
environment = os.environ.copy()
environment.update({
    "DATABASE_URL": DATABASE_URL,
    "VIDEOROLL_V2_INTERNAL_TOKEN": token,
    "VIDEOROLL_V2_BIND": f"127.0.0.1:{port}",
    "VIDEOROLL_V2_STORAGE_ROOT": str(storage_root),
    "VIDEOROLL_V2_YT_DLP": str(ROOT / "backend/c/tests/fake_yt_dlp.py"),
    "VIDEOROLL_V2_FFPROBE": str(ROOT / "backend/c/tests/fake_ffprobe.py"),
    "VIDEOROLL_YT_META_CALL_LOG": str(log_path),
})

cached = seed()
raw_key = f"v2/raw/{cached}/source.mp4"
cover_key = f"v2/cover/{cached}/cover.jpg"
add_asset(cached, "video_raw", raw_key)
add_asset(cached, "cover_image", cover_key)

missing_cover = seed()
missing_cover_key = f"v2/raw/{missing_cover}/source.mp4"
add_asset(missing_cover, "video_raw", missing_cover_key)
add_asset(missing_cover, "cover_image", f"v2/cover/{missing_cover}/missing.jpg", write=False)

active_legacy = seed()
sql(
    "INSERT INTO operation_inbox(id,operation_key,status) VALUES("
    + lit(str(uuid.uuid4())) + "," + lit("youtube-download:" + active_legacy)
    + ",'pending')"
)

lost = seed()
seed_job(lost, "succeeded")
active = seed()
seed_job(active, "running")
executor_missing = seed()
terminal = seed(status="published")
python_owned = seed(owner="python")
invalid_url = seed(url="https://example.com/not-a-youtube-video")
download_failure = seed(url="https://www.youtube.com/watch?v=failfail001")

api_log = storage_root / "api.log"
api_log_stream = api_log.open("w", encoding="utf-8")
api = subprocess.Popen(
    [str(BINARY), "api"], cwd=ROOT, env=environment,
    stdout=api_log_stream, stderr=subprocess.STDOUT,
)
try:
    for _ in range(100):
        if api.poll() is not None:
            raise RuntimeError(f"C API exited with status {api.returncode}")
        try:
            with urllib.request.urlopen(base + "/health", timeout=1) as health:
                if health.status == 200:
                    break
        except (OSError, urllib.error.URLError):
            time.sleep(0.1)
    else:
        raise RuntimeError("C API did not become ready")

    status, body = post(base, cached)
    assert status == 200 and set(body) == {
        "metadata", "metadata_asset", "video_asset", "cover_asset"
    }, (status, body)
    asset_fields = {
        "id", "kind", "storage_key", "sha256", "size_bytes", "duration_ms", "created_at"
    }
    assert set(body["metadata_asset"]) == asset_fields, body
    assert set(body["video_asset"]) == asset_fields, body
    assert set(body["cover_asset"]) == asset_fields, body
    assert body["metadata"] == {
        "title": "Extracted 视频",
        "description": "metadata from offline yt-dlp fixture",
        "webpage_url": "https://youtu.be/abcdefghijk",
        "uploader": "Fixture uploader",
        "upload_date": "20250102",
        "duration": 61,
    }, body
    assert body["video_asset"]["storage_key"] == raw_key, body
    assert body["cover_asset"]["storage_key"] == cover_key, body
    metadata_id = body["metadata_asset"]["id"]
    assert (storage_root / body["metadata_asset"]["storage_key"]).is_file()

    # The second call must use persisted metadata, preserving the existing DTO.
    status, cached_again = post(base, cached)
    assert status == 200 and cached_again["metadata_asset"]["id"] == metadata_id

    status, body = post(base, missing_cover)
    assert status == 200 and body["cover_asset"] is None, (status, body)
    assert set(body["metadata_asset"]) == asset_fields and \
        set(body["video_asset"]) == asset_fields, body

    status, body = post(base, active_legacy)
    assert status == 409 and body["detail"]["code"] == \
        "YOUTUBE_DOWNLOAD_IN_PROGRESS", (status, body)
    status, body = post(base, lost)
    assert status == 409 and body["detail"]["code"] == \
        "YOUTUBE_DOWNLOAD_RESULT_RECOVERING", (status, body)
    status, body = post(base, active)
    assert status == 409 and body["detail"]["code"] == \
        "YOUTUBE_DOWNLOAD_IN_PROGRESS", (status, body)
    verify_admission_rollback(base, executor_missing)
    status, downloaded = post(base, executor_missing)
    assert status == 200 and set(downloaded) == {
        "metadata", "metadata_asset", "video_asset", "cover_asset"
    }, (status, downloaded)
    assert downloaded["cover_asset"] is None and downloaded["metadata"]["title"] == \
        "Extracted 视频", downloaded
    raw_key = downloaded["video_asset"]["storage_key"]
    assert raw_key.startswith(f"v2/raw/{executor_missing}/") and \
        (storage_root / raw_key).read_bytes() == b"downloaded-video-fixture", downloaded
    settled = json.loads(sql(
        "SELECT jsonb_build_object('task',t.status::text,'workflow',w.state,"
        "'job',j.state,'attempts',j.attempts,'result',j.result)"
        " FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
        " JOIN vr2_jobs j ON j.workflow_id=w.id WHERE t.id=" + lit(executor_missing)
    ))
    assert settled["task"] == "downloaded" and settled["workflow"] == "succeeded" \
        and settled["job"] == "succeeded" and settled["attempts"] == 1, settled
    assert settled["result"]["storage_key"] == raw_key, settled
    assert sql("SELECT count(*) FROM vr2_workflows WHERE task_id=" + lit(executor_missing)) == "1"
    assert sql("SELECT count(*) FROM workflow_events e JOIN vr2_jobs j ON j.id=e.job_id"
               " WHERE e.kind='job.claimed' AND j.task_id=" + lit(executor_missing)) == "1"
    print("PASS manual download retry: HTTP 200, one workflow, one settled attempt", flush=True)
    status, downloaded_again = post(base, executor_missing)
    assert status == 200 and downloaded_again["metadata_asset"]["id"] == \
        downloaded["metadata_asset"]["id"], downloaded_again
    status, failure = post(base, download_failure)
    assert status == 502 and failure["detail"].startswith("youtube download failed: "), \
        (status, failure)
    failed_state = json.loads(sql(
        "SELECT jsonb_build_object('task',t.status::text,'workflow',w.state,"
        "'job',j.state,'has_lease',j.lease_token IS NOT NULL)"
        " FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id"
        " JOIN vr2_jobs j ON j.workflow_id=w.id WHERE t.id=" + lit(download_failure)
    ))
    assert failed_state == {
        "task": "failed", "workflow": "failed", "job": "failed", "has_lease": False
    }, failed_state
    assert post(base, terminal)[0] == 409
    assert post(base, python_owned)[0] == 404
    status, body = post(base, str(uuid.uuid4()))
    assert (status, body) == (404, {
        "detail": "resource not found: V2 task not found"
    }), (status, body)
    status, body = post(base, invalid_url)
    assert status == 400 and body["detail"].startswith("invalid input: ") \
        and len(body["detail"]) > len("invalid input: "), (status, body)

    # Two successful tasks each run metadata extraction once; repeat calls are cache hits.
    assert len(log_path.read_text(encoding="utf-8").splitlines()) == 3
    print("YouTube synchronous download and cached response PASS")
except BaseException:
    api_log_stream.flush()
    print(api_log.read_text(encoding="utf-8", errors="replace"), file=sys.stderr)
    raise
finally:
    api.terminate()
    try:
        api.wait(timeout=10)
    except subprocess.TimeoutExpired:
        api.kill()
        api.wait(timeout=5)
    api_log_stream.close()
    for task in set(tracked):
        sql(
            "DELETE FROM workflow_events WHERE workflow_id IN "
            "(SELECT id FROM vr2_workflows WHERE task_id=" + lit(task) + ");"
            "UPDATE tasks SET download_stage_job_id=NULL WHERE id=" + lit(task) + "::uuid;"
            "DELETE FROM storage_object_refs WHERE owner_type='workflow' AND owner_id IN "
            "(SELECT id FROM vr2_workflows WHERE task_id=" + lit(task) + ");"
            "DELETE FROM storage_object_refs WHERE owner_type='task' AND owner_id=" + lit(task) + "::uuid;"
            "DELETE FROM operation_inbox WHERE task_id=" + lit(task) + ";"
            "DELETE FROM pipeline_runs WHERE task_id=" + lit(task) + ";"
            "DELETE FROM assets WHERE task_id=" + lit(task) + ";"
            "DELETE FROM tasks WHERE id=" + lit(task) + "::uuid"
        )
        sql("DELETE FROM storage_objects WHERE storage_key LIKE "
            + lit(f"v2/youtube-meta/{task}/%"))
        sql("DELETE FROM storage_objects WHERE storage_key LIKE "
            + lit(f"v2/raw/{task}/%"))
    shutil.rmtree(storage_root, ignore_errors=True)
