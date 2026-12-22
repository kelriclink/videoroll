"""Exercise the C single-task stop/resume compatibility routes."""

import json
import os
import subprocess
import urllib.error
import urllib.request
import uuid


token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
base = os.environ.get("VIDEOROLL_TEST_V1_BASE", "http://127.0.0.1:18080/api/v1")


def sql(statement):
    return subprocess.check_output(
        [
            "docker",
            "exec",
            "videoroll-worker-test",
            "psql",
            "-U",
            "postgres",
            "-Atq",
            "-v",
            "ON_ERROR_STOP=1",
            "-c",
            statement,
        ],
        text=True,
    ).strip()


def call(task_id, action):
    request = urllib.request.Request(
        f"{base}/tasks/{task_id}/actions/{action}",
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
    return response.status, json.load(response)


def read_task(task_id):
    request = urllib.request.Request(
        f"{base}/tasks/{task_id}",
        headers={"x-videoroll-v2-internal-token": token},
    )
    with urllib.request.urlopen(request, timeout=20) as response:
        return response.status, json.load(response)


def create_task(status="downloaded", owner="rust", stopped=None):
    identifier = str(uuid.uuid4())
    stopped_sql = "NULL" if stopped is None else "'" + stopped + "'"
    sql(
        "insert into tasks(id,source_type,source_license,status,stopped_status,runtime_owner) "
        f"values('{identifier}','local','own','{status}',{stopped_sql},'{owner}')"
    )
    return identifier


def state(task_id):
    return sql(
        f"select status::text||':'||coalesce(stopped_status::text,'') "
        f"from tasks where id='{task_id}'"
    )


def native_flow(task_id, stage="subtitle", state="running"):
    workflow_id, job_id = str(uuid.uuid4()), str(uuid.uuid4())
    sql(
        f"insert into vr2_workflows(id,task_id,generation,state,current_stage) "
        f"values('{workflow_id}','{task_id}',1,'{state}','{stage}');"
        f"insert into operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status) "
        f"values('{job_id}','task-control-fixture:{job_id}','rust-v2','{task_id}',"
        f"'{workflow_id}','{stage}',1,'pending')"
    )
    return workflow_id, job_id


historical = create_task(owner="python")
native = create_task()
unsafe = create_task(status="approved")
old_live = create_task(owner="python")
failed_paused = create_task(status="canceled", stopped="failed")
repair_task = create_task(status="failed")
old_run = str(uuid.uuid4())
native_id, native_job = native_flow(native)
failed_flow, _ = native_flow(failed_paused, stage="render", state="paused")

try:
    code, stopped = call(historical, "stop")
    assert code == 200 and stopped["status"] == "CANCELED", (code, stopped)
    assert set(stopped) == {
        "id", "source_type", "source_url", "source_license", "source_proof_url",
        "status", "stopped_status", "priority", "created_by", "display_title",
        "error_code", "error_message", "retry_count", "bilibili_upload",
        "created_at", "updated_at",
    }, stopped
    assert stopped["stopped_status"] == "DOWNLOADED"
    assert state(historical) == "canceled:downloaded"
    assert sql(f"select runtime_owner from tasks where id='{historical}'") == "python"

    code, resumed = call(historical, "resume")
    assert code == 200 and resumed["status"] == "DOWNLOADED", (code, resumed)
    assert resumed["stopped_status"] is None
    assert state(historical) == "downloaded:"

    code, stopped = call(native, "stop")
    assert code == 200 and stopped["status"] == "CANCELED", (code, stopped)
    assert state(native) == "canceled:downloaded"
    assert sql(f"select state||':'||generation::text from pipeline_runs where id='{native_id}'") == "paused:1"
    assert sql(
        f"select kind||':'||(details->>'from_status') from workflow_events "
        f"where workflow_id='{native_id}' order by created_at desc limit 1"
    ) == "workflow.legacy_task_stopped:DOWNLOADED"

    code, resumed = call(native, "resume")
    assert code == 200 and resumed["status"] == "DOWNLOADED", (code, resumed)
    assert state(native) == "downloaded:"
    assert sql(f"select state||':'||generation::text from pipeline_runs where id='{native_id}'") == "running:1"
    assert sql(f"select count(*) from operation_inbox where id='{native_job}'") == "1"
    assert sql(
        f"select count(*) from workflow_events where workflow_id='{native_id}' "
        "and kind in ('workflow.legacy_task_stopped','workflow.legacy_task_resumed')"
    ) == "2"

    code, resumed = call(failed_paused, "resume")
    assert code == 200 and resumed["status"] == "SUBTITLE_READY", (code, resumed)
    assert state(failed_paused) == "subtitle_ready:"
    assert sql(f"select state from pipeline_runs where id='{failed_flow}'") == "running"

    sql(
        f"insert into publish_jobs(id,task_id,platform,state,external_id,finished_at) "
        f"values('{uuid.uuid4()}','{repair_task}','bilibili','published',"
        "'BV-task-control-fixture',now())"
    )
    code, repaired = read_task(repair_task)
    assert code == 200 and repaired["status"] == "PUBLISHED", (code, repaired)

    sql(
        f"insert into publish_jobs(id,task_id,platform,state) "
        f"values('{uuid.uuid4()}','{unsafe}','bilibili','unknown')"
    )
    code, blocked = call(unsafe, "stop")
    assert code == 409 and blocked["detail"].startswith("conflict: unsettled publication"), (code, blocked)
    assert state(unsafe) == "approved:"

    missing = str(uuid.uuid4())
    code, error = call(missing, "stop")
    assert code == 404 and error["detail"] == "resource not found: task not found", (code, error)

    sql(
        f"insert into pipeline_runs(id,task_id,engine,workflow_name,state,external_run_id) "
        f"values('{old_run}','{old_live}','hatchet','fixture','running','fixture-external')"
    )
    code, stopped = call(old_live, "stop")
    assert code == 200 and stopped["status"] == "CANCELED", (code, stopped)
    assert state(old_live) == "canceled:downloaded"
    assert call(old_live, "stop")[0] == 200
    code, blocked = call(old_live, "resume")
    assert code == 409 and "historical task requires reconciliation" in blocked["detail"], (code, blocked)
    assert sql(f"select state from pipeline_runs where id='{old_run}'") == "cancel_requested"
    assert sql(
        f"select count(*) from outbox_events where operation_key='workflow-cancel:{old_run}' "
        "and status='pending' and args_json->'args'->>1='fixture-external'"
    ) == "1"
    print("task control PASS")
finally:
    ids = ",".join(f"'{value}'" for value in
                    (historical, native, unsafe, old_live, failed_paused, repair_task))
    sql(
        f"delete from workflow_events where workflow_id in "
        f"(select id from pipeline_runs where task_id in ({ids}));"
        f"delete from operation_inbox where task_id in ({ids});"
        f"delete from publish_jobs where task_id in ({ids});"
        f"delete from outbox_events where aggregate_type='pipeline_run' "
        f"and aggregate_id in (select id::text from pipeline_runs where task_id in ({ids}));"
        f"delete from pipeline_runs where task_id in ({ids});"
        f"delete from tasks where id in ({ids})"
    )
