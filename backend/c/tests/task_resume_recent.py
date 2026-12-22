"""Exercise recent failed-task recovery against the C API and PostgreSQL."""

import hashlib
import json
import os
import subprocess
import urllib.error
import urllib.request
import uuid
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
database = os.environ["VIDEOROLL_TEST_DB"]
root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
base = os.environ.get("VIDEOROLL_TEST_V1_BASE", "http://127.0.0.1:18080/api/v1")
task_ids = []


def sql(statement):
    return subprocess.check_output(
        [
            "docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
            "-d", database, "-Atq", "-v", "ON_ERROR_STOP=1", "-c", statement,
        ],
        text=True,
    ).strip()


def literal(value):
    return "'" + value.replace("'", "''") + "'"


def post(hours=24, limit=200):
    request = urllib.request.Request(
        f"{base}/tasks/actions/resume_failed_recent?window_hours={hours}&limit={limit}",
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


def seed(source="youtube", owner="rust", license_name="own", old=False,
         raw=False, old_job=False, stage=None):
    task = str(uuid.uuid4())
    task_ids.append(task)
    source_url = "https://www.youtube.com/watch?v=0123456789A" if source == "youtube" else None
    columns = "id,source_type,source_url,source_license,status,runtime_owner"
    values = (
        literal(task)
        + ","
        + literal(source)
        + ","
        + ("NULL" if source_url is None else literal(source_url))
        + ","
        + literal(license_name)
        + ",'failed',"
        + literal(owner)
    )
    if old:
        columns += ",updated_at"
        values += ",now()-interval '10 days'"
    sql(
        "INSERT INTO tasks("
        + columns
        + ") VALUES("
        + values
        + ")"
    )
    raw_key = None
    if raw:
        raw_key = f"raw/{task}/source.mp4"
        path = root / raw_key
        path.parent.mkdir(parents=True, exist_ok=True)
        data = b"recent resume fixture video bytes"
        path.write_bytes(data)
        digest = hashlib.sha256(data).hexdigest()
        sql(
            "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES("
            + literal(str(uuid.uuid4()))
            + ","
            + literal(task)
            + ",'video_raw',"
            + literal(raw_key)
            + ","
            + literal(digest)
            + ","
            + str(len(data))
            + ")"
        )
    if old_job:
        request = {
            "task_id": task,
            "runtime_profile": False,
            "input": {"type": "storage", "key": raw_key},
            "asr": {"engine": "auto", "language": "en"},
            "translate": {"enabled": True, "target_lang": "zh-Hans", "bilingual": True},
            "output": {
                "formats": ["srt", "ass"],
                "render": {"burn_in": True, "video_codec": "h264"},
            },
            "output_prefix": f"sub/{task}/",
        }
        sql(
            "INSERT INTO subtitle_jobs(id,task_id,status,request_json) VALUES("
            + literal(str(uuid.uuid4()))
            + ","
            + literal(task)
            + ",'failed',"
            + literal(json.dumps(request, ensure_ascii=False))
            + "::jsonb)"
        )
    if stage:
        workflow = str(uuid.uuid4())
        job = str(uuid.uuid4())
        sql(
            "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES("
            + literal(workflow)
            + ","
            + literal(task)
            + ",1,'failed',"
            + literal(stage)
            + ",'{}'::jsonb);"
            + "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
            "runtime_engine,status,max_attempts) VALUES("
            + literal(job)
            + ","
            + literal(workflow)
            + ","
            + literal(task)
            + ","
            + literal(stage)
            + ",1,"
            + literal("fixture:" + job)
            + ",'rust-v2','failed',4)"
        )
    return task


def task_status(task):
    return sql(f"SELECT status::text FROM tasks WHERE id='{task}'")


def workflow_rows(task):
    return sql(
        "SELECT string_agg(generation::text||':'||state||':'||current_stage,"
        " ',' ORDER BY generation) FROM vr2_workflows WHERE task_id='"
        + task
        + "'"
    )


def cleanup():
    if not task_ids:
        return
    values = ",".join(literal(task) for task in set(task_ids))
    sql(
        "DELETE FROM workflow_events WHERE workflow_id IN "
        f"(SELECT id FROM vr2_workflows WHERE task_id IN ({values}));"
        f"DELETE FROM operation_inbox WHERE task_id IN ({values});"
        f"DELETE FROM subtitle_jobs WHERE task_id IN ({values});"
        f"DELETE FROM assets WHERE task_id IN ({values});"
        f"DELETE FROM vr2_workflows WHERE task_id IN ({values});"
        f"DELETE FROM tasks WHERE id IN ({values})"
    )


try:
    native = seed(stage="download")
    download = seed()
    raw_youtube = seed(raw=True)
    old_subtitle = seed(raw=True, old_job=True)
    old_checkpoint = seed(raw=True, old_job=True)
    old_job_id = sql(
        "SELECT id::text FROM subtitle_jobs WHERE task_id='" + old_checkpoint
        + "' ORDER BY created_at DESC,id DESC LIMIT 1"
    )
    original_request = json.loads(sql(
        "SELECT request_json::text FROM subtitle_jobs WHERE id='" + old_job_id + "'"
    ))
    source_bytes = json.dumps(
        [{"start": 0.0, "end": 0.9, "text": "original subtitle"}],
        separators=(",", ":"),
    ).encode()
    source_digest = hashlib.sha256(source_bytes).hexdigest()
    source_key = (
        f"sub/{old_checkpoint}/segments_{source_digest[:16]}_0123456789ab.json"
    )
    source_path = root / source_key
    source_path.parent.mkdir(parents=True, exist_ok=True)
    source_path.write_bytes(source_bytes)
    sql(
        "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES("
        + literal(str(uuid.uuid4()))
        + ","
        + literal(old_checkpoint)
        + ",'segments_json',"
        + literal(source_key)
        + ","
        + literal(source_digest)
        + ","
        + str(len(source_bytes))
        + ");"
        + "UPDATE subtitle_jobs SET request_json="
        + literal(json.dumps({
            **original_request, "artifacts": {"source_segments_key": source_key}
        }, ensure_ascii=False))
        + "::jsonb WHERE id="
        + literal(old_job_id)
    )
    unknown = seed(license_name="unknown")
    local = seed(source="local")
    publish = seed(stage="publish")
    expired = seed(old=True)
    python = seed(owner="python")

    code, body = post(hours=0)
    assert code == 400 and "window_hours" in body["detail"], (code, body)
    code, body = post(limit=501)
    assert code == 400 and "limit" in body["detail"], (code, body)

    code, body = post()
    assert code == 200 and body["matched_count"] == 8, (code, body)
    assert (body["resumed_count"], body["skipped_count"], body["failed_count"]) == (
        5, 3, 0
    ), body
    results = {item["task_id"]: item for item in body["results"]}
    for task, stage in ((native, "download"), (download, "download"),
                        (raw_youtube, "subtitle"), (old_subtitle, "subtitle"),
                        (old_checkpoint, "subtitle")):
        assert results[task]["status"] == "queued", results[task]
        assert results[task]["detail"] == stage, results[task]
        assert results[task]["job_id"], results[task]
    for task in (unknown, local, publish):
        assert results[task]["status"] == "skipped", results[task]
        assert results[task]["job_id"] is None, results[task]
    assert workflow_rows(native) == "1:failed:download,2:running:download"
    assert workflow_rows(download) == "1:running:download"
    assert workflow_rows(raw_youtube) == "1:running:subtitle"
    assert workflow_rows(old_subtitle) == "1:running:subtitle"
    assert task_status(native) == "created"
    assert task_status(raw_youtube) == "downloaded"
    assert task_status(old_subtitle) == "downloaded"
    config = json.loads(sql(
        "SELECT configuration::text FROM vr2_workflows WHERE task_id='"
        + old_subtitle
        + "' ORDER BY generation DESC LIMIT 1"
    ))
    assert config["subtitle"]["translate_enabled"] is True, config
    assert config["subtitle"]["bilingual"] is True, config
    assert config["auto_publish"] is False and config["auto_dub_p2"] is False, config
    assert "historical_adoption" in config and config["historical_adoption"] is True, config
    checkpoint_config = json.loads(sql(
        "SELECT configuration::text FROM vr2_workflows WHERE task_id='"
        + old_checkpoint
        + "' ORDER BY generation DESC LIMIT 1"
    ))
    assert checkpoint_config["subtitle_resume_plan"] == {
        "original_job": old_job_id,
        "video": {
            "key": f"raw/{old_checkpoint}/source.mp4",
            "sha256": hashlib.sha256(
                b"recent resume fixture video bytes"
            ).hexdigest(),
        },
        "source": {"key": source_key, "sha256": source_digest},
        "final_segments": None,
        "original_translated": True,
    }, checkpoint_config
    assert task_status(unknown) == "failed" and workflow_rows(local) == ""
    assert workflow_rows(publish) == "1:failed:publish"
    assert workflow_rows(expired) == "" and workflow_rows(python) == ""

    code, repeated = post()
    assert code == 200 and repeated["resumed_count"] == 0, (code, repeated)

    race = seed()
    with ThreadPoolExecutor(max_workers=4) as pool:
        answers = list(pool.map(lambda _: post(), range(4)))
    assert all(status == 200 for status, _ in answers), answers
    assert sum(body["resumed_count"] for _, body in answers) == 1, answers
    assert workflow_rows(race) == "1:running:download"
    print("task resume recent PASS")
finally:
    cleanup()
