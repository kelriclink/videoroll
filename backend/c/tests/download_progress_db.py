"""Check lease-fenced download telemetry writes against disposable PostgreSQL."""

import os
import subprocess
import uuid


database_url = "postgresql://postgres@127.0.0.1:55432/postgres"
binary = os.environ["VIDEOROLL_PROGRESS_TEST_BINARY"]


def sql(query):
    return subprocess.check_output(
        ["docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
         "-Atq", "-v", "ON_ERROR_STOP=1", "-c", query],
        text=True,
    ).strip()


task, flow, job, token = (str(uuid.uuid4()) for _ in range(4))

def record(bytes_value):
    return subprocess.run(
        [binary, "record", database_url, job, token, str(bytes_value), "6000", "3456.5", "7", "20"],
        capture_output=True, text=True, timeout=20,
    )


try:
    sql(f"""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','youtube','own','created','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,current_stage,state,configuration)
        VALUES('{flow}','{task}',1,'download','running','{{}}');
        INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state)
        VALUES('{job}','{task}','{flow}',1,'download','download-progress-test:{flow}','running');
        UPDATE operation_inbox SET lease_token='{token}',lease_until=now()+interval '5 minutes'
        WHERE id='{job}';
    """)
    live = record(1234)
    assert live.returncode == 0 and "recorded: yes" in live.stdout, live
    state = sql(f"SELECT download_stage_job_id::text||':'||download_stage_bytes||':'||"
                f"download_stage_total_bytes||':'||download_stage_speed||':'||"
                f"download_stage_eta_seconds||':'||download_stage_percent FROM tasks WHERE id='{task}'")
    assert state == f"{job}:1234:6000:3456.5:7:20", state

    sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 second' WHERE id='{job}'")
    stale = record(9999)
    assert stale.returncode == 0 and "recorded: no" in stale.stdout, stale
    unchanged = sql(f"SELECT download_stage_bytes FROM tasks WHERE id='{task}'")
    assert unchanged == "1234", unchanged
    print("PASS: current download lease writes progress; expired lease cannot overwrite it")
finally:
    sql(f"""
        UPDATE tasks SET download_stage_job_id=NULL WHERE id='{task}';
        DELETE FROM operation_inbox WHERE id='{job}';
        DELETE FROM pipeline_runs WHERE id='{flow}';
        DELETE FROM tasks WHERE id='{task}';
    """)
