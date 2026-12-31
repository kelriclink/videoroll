"""Real SQLSTATE 57014 during render input loading, on disposable PG18."""
import os
import secrets
import subprocess

from terminal_cleanup_scan_isolated import C, PASSWORD, main, uid


def check(db, storage):
    def sql(query):
        return subprocess.check_output([*db, "-Atq", "-c", query], text=True, timeout=15).strip()

    port = subprocess.check_output(["docker", "port", db[2], "5432/tcp"], text=True).strip().rsplit(":", 1)[1]
    env = dict(PATH=os.environ["PATH"], HOME=str(storage), VIDEOROLL_V2_STORAGE_ROOT=str(storage),
               VIDEOROLL_V2_INTERNAL_TOKEN=secrets.token_hex(32), VIDEOROLL_V2_REMOTE_RENDER="true",
               DATABASE_URL=f"postgresql://postgres:{PASSWORD}@127.0.0.1:{port}/postgres")
    task, flow, job = uid(1), uid(2), uid(3)
    # Only the input query reads render_executions. Claim and refund remain
    # fast, with exactly one budgeted attempt left before the timeout.
    sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','own','ingested','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,current_stage,state) VALUES('{flow}','{task}',1,'render','running');
        INSERT INTO vr2_jobs(id,workflow_id,task_id,generation,stage,operation_key,attempts,max_attempts)
        VALUES('{job}','{flow}','{task}',1,'render','timeout-test',2,3);
        ALTER TABLE render_executions RENAME TO original_executions;
        CREATE VIEW render_executions AS SELECT '{job}'::uuid job_id, 'rust-v2' runtime_engine,
            '{{}}'::jsonb render_spec FROM pg_sleep(5);
        ALTER ROLE postgres SET statement_timeout='500ms'""")
    result = subprocess.run([str(C), "render-dispatch-tick", task, flow], env=env,
                            capture_output=True, text=True, timeout=15)
    assert result.returncode == 1 and "PostgreSQL rejected" in result.stderr, result
    log = subprocess.run(["docker", "logs", db[2]], capture_output=True, text=True, check=True)
    assert "canceling statement due to statement timeout" in log.stderr + log.stdout
    receipt = sql(f"SELECT state,attempts,lease_token IS NULL,lease_until IS NULL,available_at>now(),"
                  f"last_error IS NULL FROM vr2_jobs WHERE id='{job}'")
    assert receipt == "pending|2|t|t|t|t", receipt
    assert sql(f"SELECT kind FROM workflow_events WHERE job_id='{job}' ORDER BY kind") == "job.claimed\njob.deferred"
    assert sql("SELECT count(*) FROM app_settings WHERE key='workflow.global_pause' AND value_json->>'paused'='true'") == "0"
    print("PASS PG18 57014: claimed then deferred, attempts 2/3, released lease, no queue pause")


if __name__ == "__main__":
    main(check)
