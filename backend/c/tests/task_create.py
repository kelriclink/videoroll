"""Exercise V1 local and YouTube task creation against a disposable database."""

import json
import os
import re
import subprocess
import urllib.error
import urllib.request
import uuid
from concurrent.futures import ThreadPoolExecutor


token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
database = os.environ["VIDEOROLL_TEST_DB"]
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


def post(body, path="/tasks"):
    request = urllib.request.Request(
        base + path,
        data=json.dumps(body, ensure_ascii=False).encode("utf-8"),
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


def remember(body):
    if isinstance(body, dict) and body.get("id"):
        task_ids.append(body["id"])


def task_row(task_id):
    return sql(
        "SELECT source_type::text||'|'||COALESCE(source_url,'')||'|'||"
        "source_license::text||'|'||COALESCE(source_proof_url,'')||'|'||"
        "status::text||'|'||priority::text||'|'||COALESCE(created_by,'')||'|'||"
        "COALESCE(origin_kind,'')||'|'||COALESCE(origin_run_id,'')||'|'||"
        "runtime_owner||'|'||COALESCE(runtime_origin,'')||'|'||retry_count::text "
        f"FROM tasks WHERE id='{task_id}'"
    ).split("|")


def cleanup():
    if not task_ids:
        return
    values = ",".join("'" + task_id + "'" for task_id in task_ids)
    sql(
        f"DELETE FROM ingested_videos WHERE task_id IN ({values});"
        f"DELETE FROM tasks WHERE id IN ({values})"
    )


try:
    code, local = post({"source_type": "local"})
    assert code == 201, (code, local)
    remember(local)
    assert set(local) == {
        "id", "source_type", "source_url", "source_license", "source_proof_url",
        "status", "stopped_status", "priority", "created_by", "display_title",
        "error_code", "error_message", "retry_count", "bilibili_upload",
        "created_at", "updated_at",
    }, local
    assert local["source_type"] == "local" and local["status"] == "CREATED"
    assert task_row(local["id"]) == [
        "local", "", "own", "", "created", "0", "web", "v2_local_upload",
        "", "rust", "local_upload", "0",
    ]

    custom_by = "用" * 128
    local_proof = "https://example.test/proof?id=local"
    code, local_custom = post({
        "source_type": "local",
        "source_url": "\u2003  \t",
        "source_license": "authorized",
        "source_proof_url": local_proof,
        "priority": 1000,
        "created_by": custom_by,
    })
    assert code == 201, (code, local_custom)
    remember(local_custom)
    row = task_row(local_custom["id"])
    assert row[0:6] == ["local", "", "authorized", local_proof, "created", "100"], row
    assert row[6] == custom_by and row[9:] == ["rust", "local_upload", "0"], row

    code, local_blank = post({
        "source_type": "local", "source_proof_url": "\u00a0\u2003"
    })
    assert code == 201, (code, local_blank)
    remember(local_blank)
    assert task_row(local_blank["id"])[3] == ""

    code, error = post({"source_type": "local", "source_url": "https://example.test/video.mp4"})
    assert code == 400 and error["detail"] == (
        "invalid input: local upload source URL must be empty"
    ), (code, error)
    code, error = post({"source_type": "url", "source_license": "own"})
    assert code == 400 and error["detail"] == (
        "invalid input: native V1 TaskCreate supports only local and YouTube sources"
    ), (code, error)
    code, error = post({
        "source_type": "local", "source_license": "bad", "source_proof_url": "invalid"
    })
    assert code == 400 and error["detail"] == "invalid input: invalid source license", (code, error)
    code, error = post({"source_type": "local", "source_proof_url": "mailto:test@example.test"})
    assert code == 400 and error["detail"] == "invalid input: invalid proof URL", (code, error)
    code, error = post({"source_type": "local", "created_by": "名" * 129})
    assert code == 400 and error["detail"] == "invalid input: created_by too long", (code, error)

    video_id = uuid.uuid4().hex[:11]
    youtube_url = f"https://youtu.be/{video_id}?si=fixture"
    proof_url = "https://example.test/proof?id=youtube"
    code, youtube = post({
        "source_type": "youtube", "source_url": youtube_url,
        "source_license": "cc", "source_proof_url": proof_url, "priority": -900,
    })
    assert code == 201, (code, youtube)
    remember(youtube)
    task_id = youtube["id"]
    assert youtube["source_type"] == "youtube" and youtube["source_url"] == (
        f"https://www.youtube.com/watch?v={video_id}"
    ), youtube
    row = task_row(task_id)
    assert row[0:6] == [
        "youtube", f"https://www.youtube.com/watch?v={video_id}",
        "cc", proof_url, "created", "-100",
    ], row
    assert row[6:8] == ["source_scan", "source_scan"]
    assert re.fullmatch(r"[0-9a-f]{32}", row[8]), row
    assert row[9:] == ["rust", "youtube_manual", "0"], row
    assert sql(
        f"SELECT count(*) FROM ingested_videos WHERE platform='youtube' "
        f"AND source_id='{video_id}' AND task_id='{task_id}'"
    ) == "1"

    code, duplicate = post({
        "source_type": "youtube",
        "source_url": f"https://www.youtube.com/watch?v={video_id}&list=fixture",
        "source_license": "unknown", "source_proof_url": "https://example.test/other",
        "priority": 88,
    })
    assert code == 200 and duplicate["id"] == task_id, (code, duplicate)
    assert task_row(task_id)[2:6] == ["cc", proof_url, "created", "-100"]

    race_id = uuid.uuid4().hex[:11]
    race_body = {
        "source_type": "youtube",
        "source_url": f"https://www.youtube.com/watch?v={race_id}",
        "source_license": "authorized",
    }
    with ThreadPoolExecutor(max_workers=6) as pool:
        answers = list(pool.map(lambda _: post(race_body), range(6)))
    assert all(status in (200, 201) for status, _ in answers), answers
    race_tasks = {body["id"] for _, body in answers}
    assert len(race_tasks) == 1 and sorted(status for status, _ in answers) == [
        200, 200, 200, 200, 200, 201
    ], answers
    race_task_id = next(iter(race_tasks))
    task_ids.append(race_task_id)
    assert sql(
        f"SELECT count(*) FROM ingested_videos WHERE platform='youtube' "
        f"AND source_id='{race_id}'"
    ) == "1"

    ingest_id = uuid.uuid4().hex[:11]
    code, ingest = post({"url": f"https://youtu.be/{ingest_id}"}, "/youtube/ingest")
    assert code == 201 and ingest == {
        "task_id": ingest["task_id"], "deduped": False, "source_id": ingest_id
    }, (code, ingest)
    task_ids.append(ingest["task_id"])
    assert task_row(ingest["task_id"])[5] == "0"
    code, ingest_duplicate = post(
        {"url": f"https://www.youtube.com/watch?v={ingest_id}"}, "/youtube/ingest"
    )
    assert code == 200 and ingest_duplicate == {
        "task_id": ingest["task_id"], "deduped": True, "source_id": ingest_id
    }, (code, ingest_duplicate)

    old_video_id = uuid.uuid4().hex[:11]
    old_task_id = str(uuid.uuid4())
    task_ids.append(old_task_id)
    sql(
        f"INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner) "
        f"VALUES('{old_task_id}','youtube',"
        f"'https://www.youtube.com/watch?v={old_video_id}','own','created','python');"
        f"INSERT INTO ingested_videos(id,platform,source_id,task_id) "
        f"VALUES('{uuid.uuid4()}','youtube','{old_video_id}','{old_task_id}')"
    )
    code, error = post({
        "source_type": "youtube",
        "source_url": f"https://www.youtube.com/watch?v={old_video_id}",
    })
    assert code == 409 and error["detail"] == (
        "conflict: source belongs to an existing V1 task"
    ), (code, error)

    code, error = post({"source_type": "youtube"})
    assert code == 400 and error["detail"] == "invalid input: YouTube source URL missing", (code, error)
    code, error = post({
        "source_type": "youtube", "source_url": "https://example.test/watch?v=12345678901"
    })
    assert code == 400 and error["detail"] == (
        "invalid input: only YouTube video sources are accepted"
    ), (code, error)
    print("task create PASS")
finally:
    cleanup()
