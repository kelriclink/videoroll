#!/usr/bin/env python3
"""Exercise the real maintenance process and 60 s cadence against private PG18."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
from urllib.parse import quote
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


def wait_for(process, log, predicate, timeout=15):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        assert process.poll() is None, log.read_text()
        value = predicate()
        if value:
            return value
        time.sleep(.2)
    raise AssertionError(log.read_text())


def seed(db, stage="subtitle", state="running", max_attempts=5):
    task, workflow, job = (str(uuid4()) for _ in range(3))
    db.sql(f"""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
          VALUES('{task}','local','authorized','created','rust',100);
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
          VALUES('{workflow}','{task}',1,'{state}','{stage}','{"{}"}');
        INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,
          generation,attempt_count,max_attempts,lease_token,lease_until,runtime_engine,available_at)
          VALUES('{job}','maintenance-test:{job}','running','{"{}"}','{workflow}','{task}','{stage}',
          1,1,{max_attempts},gen_random_uuid(),now()-interval '1 day','rust-v2',now());
    """)
    return task, job


def exercise(db, binary, env):
    sock_alias = db.root / "db-available"
    command = [str(binary), "worker-maintenance"]
    env = dict(env, DATABASE_URL=f"postgresql://postgres:{db.password}@localhost/postgres?host="
                               + quote(str(sock_alias), safe=""),
               VIDEOROLL_V2_INTERNAL_TOKEN=db.token, VIDEOROLL_V2_STORAGE_ROOT=str(db.root))
    log = db.root / "worker.log"
    task, expired = seed(db)
    _, paused = seed(db, "download", "paused")
    _, exhausted = seed(db, "subtitle", max_attempts=1)
    trace = str(uuid4())
    db.sql(f"""
        INSERT INTO translation_agent_runs(id,agent_type,status,task_id,term,query,checkpoint,
          checkpoint_version,steps,result,started_at,created_at,updated_at)
          VALUES('{trace}','subtitle_translation_thinking','running','{task}','fixture','fixture',
            jsonb_build_object('native_job_id','{expired}','native_lease','old-token'),
            1,'[]','{"{}"}',now()-interval '1 day',now()-interval '1 day',now()-interval '1 day');
        CREATE FUNCTION fail_once() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
          PERFORM pg_sleep(45); RETURN NEW; END $$;
        CREATE TRIGGER fail_tick BEFORE UPDATE ON operation_inbox
          FOR EACH ROW WHEN (OLD.id = '{expired}'::uuid) EXECUTE FUNCTION fail_once();
    """)
    with log.open("wb") as stream, subprocess.Popen(command, env=env, stdout=stream, stderr=stream) as process:
        try:
            wait_for(process, log, lambda: "worker maintenance setup:" in log.read_text())
            print("PASS starts before PostgreSQL is reachable and retries", flush=True)
            sock_alias.symlink_to(db.sock, target_is_directory=True)
            def worker_in_query():
                return db.sql("SELECT pid FROM pg_stat_activity WHERE application_name='videoroll-c-backend' "
                              "AND wait_event='PgSleep' AND query LIKE '%operation_inbox%'")
            pid = int(wait_for(process, log, worker_in_query))
            assert db.sql(f"SELECT pg_terminate_backend({pid}, 3000)") == "t"
            db.sql("DROP TRIGGER fail_tick ON operation_inbox")
            wait_for(process, log, lambda: "translation trace reap:" in log.read_text())
            assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{expired}'") == "running"
            print("PASS interrupted round reports failure and does not immediately replay", flush=True)

            end_marker = "translation trace reap: 1"
            wait_for(process, log, lambda: end_marker in log.read_text(), timeout=75)
            assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{expired}'") == "pending"
            assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{paused}'") == "pending"
            assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{exhausted}'") == "failed"
            assert db.sql(f"SELECT status FROM translation_agent_runs WHERE id='{trace}'") == "interrupted"
            assert log.read_text().count("expired subtitle requeue: 1") == 1
            _, after = seed(db)
            process.terminate()
            assert process.wait(timeout=3) == 0, log.read_text()
            assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{after}'") == "running"
            print("PASS next regular tick reconnects and runs all four stages; SIGTERM stops", flush=True)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)

    sock_alias.unlink()
    with log.open("wb") as stream, subprocess.Popen(command, env=env, stdout=stream, stderr=stream) as process:
        try:
            wait_for(process, log, lambda: "worker maintenance setup:" in log.read_text())
            process.send_signal(signal.SIGINT)
            assert process.wait(timeout=3) == 0, log.read_text()
            print("PASS SIGINT interrupts database retry wait", flush=True)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--c", required=True, type=Path)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-maint-res-") as directory:
        root = Path(directory)
        env = {"PATH": PATH, "HOME": str(root)}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(root, env)
        try:
            fixture.init()
            exercise(fixture, args.c.resolve(strict=True), env)
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
