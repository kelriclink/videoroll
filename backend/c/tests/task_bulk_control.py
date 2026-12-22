"""Exercise C bulk task stop/resume against a disposable PostgreSQL clone."""

import json
import os
import subprocess
import time
import urllib.error
import urllib.request
import uuid


token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
database = os.environ["VIDEOROLL_TEST_DB"]
base = os.environ.get("VIDEOROLL_TEST_V1_BASE", "http://127.0.0.1:18080/api/v1")


def sql(statement):
    return subprocess.check_output(
        [
            "docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
            "-d", database, "-Atq", "-v", "ON_ERROR_STOP=1", "-c", statement,
        ],
        text=True,
    ).strip()


def post(path):
    request = urllib.request.Request(
        base + path,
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


def create_task(status="downloaded", owner="rust", stopped=None):
    task_id = str(uuid.uuid4())
    stopped_sql = "NULL" if stopped is None else "'" + stopped + "'"
    sql(
        "INSERT INTO tasks(id,source_type,source_license,status,stopped_status,runtime_owner) "
        f"VALUES('{task_id}','local','own','{status}',{stopped_sql},'{owner}')"
    )
    return task_id


def state(task_id):
    return sql(
        f"SELECT status::text||':'||COALESCE(stopped_status::text,'') "
        f"FROM tasks WHERE id='{task_id}'"
    )


def native_flow(task_id, stage, generation=1, state="running"):
    workflow_id, job_id = str(uuid.uuid4()), str(uuid.uuid4())
    sql(
        f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) "
        f"VALUES('{workflow_id}','{task_id}',{generation},'{state}','{stage}');"
        f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status) "
        f"VALUES('{job_id}','bulk-control-fixture:{job_id}','rust-v2','{task_id}',"
        f"'{workflow_id}','{stage}',{generation},'pending')"
    )
    return workflow_id, job_id


def cleanup(task_ids):
    if not task_ids:
        return
    for offset in range(0, len(task_ids), 100):
        values = ",".join(
            "'" + task_id + "'" for task_id in task_ids[offset : offset + 100]
        )
        sql(
            f"DELETE FROM workflow_events WHERE workflow_id IN "
            f"(SELECT id FROM pipeline_runs WHERE task_id IN ({values}));"
            f"DELETE FROM operation_inbox WHERE task_id IN ({values});"
            f"DELETE FROM subtitle_jobs WHERE task_id IN ({values});"
            f"DELETE FROM render_jobs WHERE task_id IN ({values});"
            f"DELETE FROM publish_jobs WHERE task_id IN ({values});"
            f"DELETE FROM publish_batches WHERE task_id IN ({values});"
            f"DELETE FROM outbox_events WHERE aggregate_type='pipeline_run' "
            f"AND aggregate_id IN (SELECT id::text FROM pipeline_runs WHERE task_id IN ({values}));"
            f"DELETE FROM pipeline_runs WHERE task_id IN ({values});"
            f"DELETE FROM tasks WHERE id IN ({values})"
        )


normal = create_task("downloaded")
failed_subtitle = create_task("failed")
failed_render = create_task("failed")
failed_native = create_task("failed")
unsafe_publish = create_task("approved")
multiple_workflows = create_task("downloaded")
historical = create_task("downloaded", owner="python")
historical_quiet = create_task("downloaded", owner="python")
failed_without_live_work = create_task("failed")
already_stopped = create_task("canceled", stopped="ingested")
native_id, _ = native_flow(failed_native, "render")
multi_id, _ = native_flow(multiple_workflows, "download", generation=1)
other_multi_id, _ = native_flow(multiple_workflows, "subtitle", generation=2)
old_run = str(uuid.uuid4())
sql(
    f"INSERT INTO subtitle_jobs(id,task_id,status,request_json) "
    f"VALUES('{uuid.uuid4()}','{failed_subtitle}','running','{{}}');"
    f"INSERT INTO render_jobs(id,task_id,status,request_json) "
    f"VALUES('{uuid.uuid4()}','{failed_render}','queued','{{}}');"
    f"INSERT INTO publish_jobs(id,task_id,platform,state) "
    f"VALUES('{uuid.uuid4()}','{unsafe_publish}','bilibili','unknown');"
    f"INSERT INTO pipeline_runs(id,task_id,engine,workflow_name,state,external_run_id) "
    f"VALUES('{old_run}','{historical}','hatchet','bulk fixture','running','bulk-external')"
)

fixture_ids = [
    normal, failed_subtitle, failed_render, failed_native, unsafe_publish,
    multiple_workflows, historical, historical_quiet, failed_without_live_work,
    already_stopped,
]
try:
    code, body = post("/tasks/actions/stop_all")
    assert code == 200 and body == {"matched_count": 8, "changed_count": 6}, (code, body)
    for task_id, expected in [
        (normal, "canceled:downloaded"),
        (failed_subtitle, "canceled:failed"),
        (failed_render, "canceled:failed"),
        (failed_native, "canceled:failed"),
        (historical, "canceled:downloaded"),
        (historical_quiet, "canceled:downloaded"),
    ]:
        assert state(task_id) == expected, (task_id, state(task_id))
    assert state(unsafe_publish) == "approved:"
    assert state(multiple_workflows) == "downloaded:"
    assert state(failed_without_live_work) == "failed:"
    assert state(already_stopped) == "canceled:ingested"
    assert sql(f"SELECT state||':'||generation::text FROM pipeline_runs WHERE id='{native_id}'") == "paused:1"
    assert sql(f"SELECT state||':'||generation::text FROM pipeline_runs WHERE id='{multi_id}'") == "running:1"
    assert sql(f"SELECT state||':'||generation::text FROM pipeline_runs WHERE id='{other_multi_id}'") == "running:2"
    assert sql(f"SELECT state FROM pipeline_runs WHERE id='{old_run}'") == "cancel_requested"
    assert sql(
        f"SELECT count(*) FROM outbox_events WHERE operation_key='workflow-cancel:{old_run}' "
        "AND status='pending'"
    ) == "1"

    assert post("/tasks/actions/stop_all")[1] == {"matched_count": 2, "changed_count": 0}
    code, body = post("/tasks/actions/resume_stopped")
    assert code == 200 and body == {"matched_count": 7, "changed_count": 4}, (code, body)
    assert state(normal) == "downloaded:"
    assert state(failed_native) == "subtitle_ready:"
    assert state(historical) == "canceled:downloaded"
    assert state(historical_quiet) == "downloaded:"
    assert state(already_stopped) == "ingested:"
    assert state(failed_subtitle) == state(failed_render) == "canceled:failed"
    assert sql(f"SELECT state||':'||generation::text FROM pipeline_runs WHERE id='{native_id}'") == "running:1"
    assert sql(
        f"SELECT state FROM pipeline_runs WHERE id='{old_run}'"
    ) == "cancel_requested"

    sql(
        f"UPDATE subtitle_jobs SET status='failed' WHERE task_id='{failed_subtitle}';"
        f"UPDATE render_jobs SET status='failed' WHERE task_id='{failed_render}'"
    )
    assert post("/tasks/actions/resume_stopped")[1] == {
        "matched_count": 3, "changed_count": 2
    }
    assert state(failed_subtitle) == state(failed_render) == "failed:"
    print("bulk task control transitions PASS")
finally:
    cleanup(fixture_ids)


limit_ids = [str(uuid.uuid4()) for _ in range(1001)]
values = ",".join(
    f"('{task_id}','local','own','downloaded','rust')" for task_id in limit_ids
)
sql(
    "INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES " + values
)
try:
    code, body = post("/tasks/actions/stop_all")
    assert code == 409 and body["detail"] == (
        "conflict: more than 1000 V2 tasks selected; split the operation"
    ), (code, body)
    assert sql(
        "SELECT count(*) FROM tasks WHERE id=ANY(ARRAY["
        + ",".join("'" + task_id + "'::uuid" for task_id in limit_ids)
        + "]) AND status::text='downloaded'"
    ) == "1001"
finally:
    cleanup(limit_ids)


rollback_ids = sorted([create_task("downloaded"), create_task("downloaded")])
sql(
    "CREATE FUNCTION fixture_bulk_stop_failure() RETURNS trigger LANGUAGE plpgsql AS $$ "
    "BEGIN IF NEW.status::text='canceled' AND NEW.error_code='FIXTURE_ABORT' THEN "
    "RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END $$;"
    "CREATE TRIGGER fixture_bulk_stop_failure BEFORE UPDATE ON tasks "
    "FOR EACH ROW EXECUTE FUNCTION fixture_bulk_stop_failure();"
    f"UPDATE tasks SET error_code='FIXTURE_ABORT' WHERE id='{rollback_ids[-1]}'"
)
try:
    code, body = post("/tasks/actions/stop_all")
    assert code == 500 and body == {"detail": "internal server error"}, (code, body)
    assert all(state(task_id) == "downloaded:" for task_id in rollback_ids)
finally:
    sql(
        "DROP TRIGGER fixture_bulk_stop_failure ON tasks;"
        "DROP FUNCTION fixture_bulk_stop_failure()"
    )
    cleanup(rollback_ids)


busy_task = create_task("downloaded")
holder = subprocess.Popen(
    [
        "docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres", "-d",
        database, "-Atq", "-v", "ON_ERROR_STOP=1", "-c",
        "BEGIN; LOCK TABLE publish_jobs IN ROW EXCLUSIVE MODE; "
        "SELECT 'LOCKED'; SELECT pg_sleep(5)",
    ],
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
try:
    deadline = time.monotonic() + 3
    locked = False
    while time.monotonic() < deadline:
        locked = sql(
            "SELECT count(*)>0 FROM pg_locks WHERE relation='publish_jobs'::regclass "
            "AND mode='RowExclusiveLock' AND granted"
        ) == "t"
        if locked:
            break
        time.sleep(0.05)
    assert locked and holder.poll() is None, "fixture did not retain the publish table lock"
    code, body = post("/tasks/actions/stop_all")
    assert code == 409 and "another worker is updating task control ledgers" in body["detail"], (code, body)
    assert state(busy_task) == "downloaded:"
finally:
    holder.communicate(timeout=10)
    cleanup([busy_task])

print("task bulk control PASS")
