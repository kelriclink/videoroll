"""Exercise C's durable admission for the original YouTube enqueue action."""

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
container = os.environ.get("VIDEOROLL_TEST_CONTAINER", "videoroll-worker-test")
assert container == "videoroll-worker-test" or container.startswith("videoroll-c-recovery-test-")
root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
base = os.environ.get("VIDEOROLL_TEST_V1_BASE", "http://127.0.0.1:18080/api/v1")
tracked_tasks = []


def sql(statement):
    return subprocess.check_output(
        [
            "docker", "exec", container, "psql", "-U", "postgres",
            "-d", database, "-Atq", "-v", "ON_ERROR_STOP=1", "-c", statement,
        ],
        text=True,
    ).strip()


def lit(value):
    return "'" + str(value).replace("'", "''") + "'"


def post(task):
    request = urllib.request.Request(
        f"{base}/tasks/{task}/actions/youtube_download_enqueue",
        data=b"{}",
        headers={
            "x-videoroll-v2-internal-token": token,
            "Content-Type": "application/json",
        },
        method="POST",
    )
    try:
        response = urllib.request.urlopen(request, timeout=20)
    except urllib.error.HTTPError as error:
        response = error
    with response:
        return response.status, json.load(response)


def seed(source="youtube", owner="rust", status="created", task_id=None):
    task = task_id or str(uuid.uuid4())
    tracked_tasks.append(task)
    source_url = "https://www.youtube.com/watch?v=0123456789A" if source == "youtube" else None
    sql(
        "INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner) VALUES("
        + lit(task) + "," + lit(source) + ","
        + ("NULL" if source_url is None else lit(source_url))
        + ",'authorized'," + lit(status) + "::task_status," + lit(owner) + ")"
    )
    return task


def seed_job(task, state, *, flow_state=None, configuration=None, raw_key=None):
    workflow = str(uuid.uuid4())
    job = str(uuid.uuid4())
    tracked_tasks.append(task)
    config = json.dumps(configuration or {})
    sql(
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES("
        + lit(workflow) + "," + lit(task) + ",1,"
        + lit(flow_state or ("running" if state in ("pending", "running", "awaiting") else "failed"))
        + ",'download'," + lit(config) + "::jsonb);"
        + "INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,"
        "stage,generation,max_attempts,runtime_engine) VALUES("
        + lit(job) + "," + lit("seed:" + job) + "," + lit(state) + ",'{}'::jsonb,"
        + lit(workflow) + "," + lit(task) + ",'download',1,4,'rust-v2')"
    )
    if raw_key is not None:
        path = root / raw_key
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"existing raw video fixture")
        sql(
            "INSERT INTO assets(id,task_id,kind,storage_key,size_bytes) VALUES("
            + lit(str(uuid.uuid4())) + "," + lit(task)
            + ",'video_raw'::asset_kind," + lit(raw_key) + ",26)"
        )
    return workflow, job


try:
    concurrent = seed()
    with ThreadPoolExecutor(max_workers=6) as pool:
        responses = list(pool.map(lambda _: post(concurrent), range(6)))
    assert responses == [(200, {"task_id": concurrent, "status": "queued"})] * 6, responses
    assert sql(
        "SELECT count(*) FROM vr2_workflows WHERE task_id=" + lit(concurrent)
    ) == "1"
    row = json.loads(sql(
        "SELECT jsonb_build_object('state',j.state,'attempts',j.max_attempts,"
        "'config',w.configuration,'task_status',t.status::text) FROM vr2_jobs j "
        "JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id "
        "WHERE j.task_id=" + lit(concurrent)
    ))
    assert row["state"] == "pending" and row["attempts"] == 4, row
    assert row["config"] == {
        "manual_download_only": True,
        "manual_download_enqueued": True,
        "legacy_auto_runtime_profile": False,
        "auto_publish": False,
        "auto_publish_platforms": [],
        "auto_dub_p2": False,
    }, row
    assert row["task_status"] == "created", row
    assert post(concurrent) == (200, {"task_id": concurrent, "status": "queued"})

    local = seed(source="local")
    assert post(local) == (409, {"detail": {
        "code": "YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED",
        "message": "task is not an eligible YouTube automatic download",
    }})

    failed_task = seed(status="failed")
    assert post(failed_task)[0] == 409
    assert post(failed_task)[1]["detail"]["code"] == "YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED"

    active_legacy = seed()
    sql(
        "INSERT INTO operation_inbox(id,operation_key,status) VALUES("
        + lit(str(uuid.uuid4())) + "," + lit("youtube-download:" + active_legacy)
        + ",'processing')"
    )
    assert post(active_legacy) == (409, {"detail": {
        "code": "YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED",
        "message": "historical download ownership must be reconciled",
    }})

    active = seed()
    seed_job(active, "running")
    assert post(active) == (200, {"task_id": active, "status": "queued"})

    cached = seed()
    seed_job(cached, "succeeded", flow_state="succeeded",
             raw_key=f"v2/raw/{cached}/source.mp4")
    assert post(cached) == (200, {"task_id": cached, "status": "completed"})

    lost = seed()
    seed_job(lost, "succeeded", flow_state="succeeded")
    code, body = post(lost)
    assert code == 409 and body == {
        "detail": "conflict: successful download has missing media; reconcile storage before retry"
    }, (code, body)

    uncertain = seed()
    seed_job(uncertain, "unknown", flow_state="unknown")
    code, body = post(uncertain)
    assert code == 409 and body["detail"] == \
        "conflict: download state is uncertain; resolve before retry", body

    exhausted = seed()
    seed_job(exhausted, "failed", flow_state="failed")
    code, body = post(exhausted)
    assert code == 409 and body["detail"]["code"] == \
        "YOUTUBE_DOWNLOAD_RETRIES_EXHAUSTED", body

    python_owned = seed(owner="python")
    # Rust read_task treats unadopted Python ownership as not found,
    # and the enqueue facade maps that to the structured 409 response.
    assert post(python_owned) == (409, {"detail": {
        "code": "YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED",
        "message": "YouTube task not found",
    }})
    assert post(str(uuid.uuid4())) == (409, {"detail": {
        "code": "YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED",
        "message": "YouTube task not found",
    }})
    print("YouTube download enqueue admission PASS")
finally:
    for task in set(tracked_tasks):
        sql(
            "DELETE FROM workflow_events WHERE workflow_id IN "
            "(SELECT id FROM vr2_workflows WHERE task_id=" + lit(task) + ");"
            "DELETE FROM operation_inbox WHERE task_id=" + lit(task) + ";"
            "DELETE FROM pipeline_runs WHERE task_id=" + lit(task) + ";"
            "DELETE FROM assets WHERE task_id=" + lit(task) + ";"
            "DELETE FROM tasks WHERE id=" + lit(task) + "::uuid"
        )
