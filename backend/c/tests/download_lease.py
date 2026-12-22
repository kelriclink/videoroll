"""Verify C's scoped download claim and lease heartbeat against PostgreSQL."""

import json
import os
import subprocess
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
parsed = urlparse(DATABASE_URL)
database = parsed.path.lstrip("/")
assert parsed.hostname in ("127.0.0.1", "localhost") and parsed.port == 55432
assert database and BINARY.is_file(), (DATABASE_URL, BINARY)


def sql(statement):
    return subprocess.check_output([
        "docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
        "-d", database, "-Atq", "-v", "ON_ERROR_STOP=1", "-c", statement,
    ], text=True).strip()


def lit(value):
    return "'" + str(value).replace("'", "''") + "'"


def seed(*, state="pending", lease_until="NULL", attempts=0):
    task, workflow, job = (str(uuid.uuid4()) for _ in range(3))
    sql(
        "INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES("
        + lit(task) + ",'youtube','authorized','created'::task_status,'rust');"
        "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES("
        + lit(workflow) + "," + lit(task)
        + ",1,'running','download','{\"manual_download_only\":true}'::jsonb);"
        "INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,"
        "stage,generation,attempt_count,max_attempts,lease_token,lease_until,runtime_engine) VALUES("
        + lit(job) + "," + lit("download-lease-test:" + job) + "," + lit(state)
        + ",'{}'::jsonb," + lit(workflow) + "," + lit(task) + ",'download',1,"
        + str(attempts) + ",4,"
        + ("gen_random_uuid()" if state == "running" else "NULL") + ","
        + lease_until + ",'rust-v2')"
    )
    return task, workflow, job


def run(*arguments):
    return json.loads(subprocess.check_output(
        [str(BINARY), *arguments], text=True, timeout=15
    ))


def claim(task, workflow):
    return run("claim", DATABASE_URL, task, workflow, "180")


def heartbeat(job, lease_token):
    return run("heartbeat", DATABASE_URL, job, lease_token, "180")


tracked = []


def remember(item):
    tracked.append(item[0])
    return item


try:
    sql(
        "INSERT INTO app_settings(key,value_json,version) VALUES"
        "('workflow.global_pause','{\"paused\":false}'::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json,version=app_settings.version+1"
    )
    normal = remember(seed())
    task, workflow, job = normal
    receipt = claim(task, workflow)
    assert receipt["claimed"] is True, receipt
    assert receipt["task_id"] == task and receipt["workflow_id"] == workflow
    assert receipt["job_id"] == job and receipt["attempts"] == 1
    state = json.loads(sql(
        "SELECT jsonb_build_object('state',status,'attempts',attempt_count,"
        "'lease_token',lease_token::text) FROM operation_inbox WHERE id=" + lit(job)
    ))
    assert state["state"] == "running" and state["attempts"] == 1
    assert state["lease_token"] == receipt["lease_token"], state
    event = json.loads(sql(
        "SELECT details FROM workflow_events WHERE job_id=" + lit(job)
        + " AND kind='job.claimed' ORDER BY created_at DESC LIMIT 1"
    ))
    assert event["stage"] == "download" and event["attempts"] == 1
    assert event["lease_token"] == receipt["lease_token"] and event["host"]
    assert claim(task, workflow) == {"claimed": False}
    assert heartbeat(job, receipt["lease_token"]) == {"held": True}
    sql("UPDATE operation_inbox SET lease_until=now()-interval '1 second' WHERE id=" + lit(job))
    assert heartbeat(job, receipt["lease_token"]) == {"held": False}

    paused = remember(seed())
    sql(
        "INSERT INTO app_settings(key,value_json,version) VALUES"
        "('workflow.global_pause','{\"paused\":true}'::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json,version=app_settings.version+1"
    )
    assert claim(paused[0], paused[1]) == {"claimed": False}
    sql("UPDATE app_settings SET value_json='{\"paused\":false}'::jsonb,version=version+1 "
        "WHERE key='workflow.global_pause'")

    concurrency = remember(seed())
    active = remember(seed(state="running", lease_until="now()+interval '10 minutes'", attempts=1))
    sql(
        "INSERT INTO app_settings(key,value_json,version) VALUES"
        "('workflow.youtube_download_concurrency','{\"max_concurrent\":1}'::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json,version=app_settings.version+1"
    )
    assert claim(concurrency[0], concurrency[1]) == {"claimed": False}
    sql("UPDATE operation_inbox SET lease_until=now()-interval '1 second' WHERE id=" + lit(active[2]))
    claimed = claim(concurrency[0], concurrency[1])
    assert claimed["claimed"] is True, claimed
    sql("UPDATE tasks SET status='canceled'::task_status WHERE id=" + lit(concurrency[0]))
    assert heartbeat(claimed["job_id"], claimed["lease_token"]) == {"held": False}
    print("C download lease claim and heartbeat PASS")
finally:
    for task in set(tracked):
        sql(
            "DELETE FROM workflow_events WHERE workflow_id IN "
            "(SELECT id FROM vr2_workflows WHERE task_id=" + lit(task) + ");"
            "DELETE FROM operation_inbox WHERE task_id=" + lit(task) + ";"
            "DELETE FROM pipeline_runs WHERE task_id=" + lit(task) + ";"
            "DELETE FROM tasks WHERE id=" + lit(task) + "::uuid"
        )
