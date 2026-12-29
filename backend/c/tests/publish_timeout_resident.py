#!/usr/bin/env python3
"""Run real publish-timeout CLI commands on an offline private PG18 database."""
import argparse
import json
from pathlib import Path
import signal
import subprocess
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from publish_timeout_isolated import FLOW_GATE, OLD, q
from worker_maintenance_resident import wait_for


def exercise(db, binary, env):
    env = dict(env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(db.root), PUBLISHING_TASK_TIMEOUT_HOURS="12")

    def task(age=72):
        return db.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
            VALUES(gen_random_uuid(),'local','own','publishing','rust',now()-{age}*interval '1 hour') RETURNING id""")

    def state(task_id):
        return db.sql(f"SELECT status::text,coalesce(error_code,'') FROM tasks WHERE id={q(task_id)}")

    first, young = task(24), task(2)
    result = subprocess.run([binary, "publish-timeout-tick"], env=env, text=True,
                            capture_output=True, timeout=12)
    assert result.returncode == 0, result.stderr
    assert "scanned=1 recovered=1 deferred=0 errors=0" in result.stdout, result.stdout
    assert state(first) == "failed|PUBLISHING_TIMEOUT" and state(young) == "publishing|"
    print("PASS one-shot uses configured cutoff with no native-only flag", flush=True)

    stale, unknown, held = task(), task(), task()
    for task_id, state_name, age in ((unknown, "submitting", OLD), (held, "submitting", "now()")):
        db.sql(f"""INSERT INTO publish_jobs(id,task_id,platform,state,operation_key,response_json,updated_at)
            VALUES(gen_random_uuid(),{q(task_id)},'bilibili',{q(state_name)},
            {q("test-original:" + task_id)},'{{"evidence":17}}',{age})""")
    prior = db.sql(f"SELECT to_jsonb(j) FROM publish_jobs j WHERE task_id={q(held)}")
    log = db.root / "publish-timeout-worker.log"
    client = db.docker("exec", "-i", db.container, "psql", "-XAtq", "-U", "postgres", "-v", "ON_ERROR_STOP=1")
    with open(log, "w") as output, subprocess.Popen(client, env=db.env, stdin=subprocess.PIPE,
                                                      stdout=subprocess.PIPE, text=True) as lock:
        lock.stdin.write(f"SELECT pg_advisory_lock(hashtextextended({q(FLOW_GATE)},0));\nSELECT 'ready';\n")
        lock.stdin.flush()
        assert lock.stdout.readline().strip() == ""
        assert lock.stdout.readline().strip() == "ready"
        start = time.monotonic()
        with subprocess.Popen([binary, "publish-timeout-worker"], env=env, stdout=output,
                              stderr=subprocess.STDOUT) as worker:
            try:
                wait_for(worker, log, lambda: "gate_busy=true" in log.read_text(), timeout=15)
                assert all(state(item) == "publishing|" for item in (stale, unknown, held))
                lock.stdin.write("\\q\n")
                lock.stdin.flush()
                assert lock.wait(timeout=10) == 0
                wait_for(worker, log, lambda: "scanned=3 recovered=2 deferred=1 errors=0"
                         in log.read_text(), timeout=75)
                assert 58 <= time.monotonic() - start <= 80, log.read_text()
                worker.send_signal(signal.SIGTERM)
                assert worker.wait(timeout=5) == 0, log.read_text()
            finally:
                if worker.poll() is None:
                    worker.kill()
                    worker.wait(timeout=5)

    assert state(stale) == "failed|PUBLISHING_TIMEOUT"
    assert state(unknown) == "failed|PUBLISH_OUTCOME_UNKNOWN"
    assert state(held) == state(young) == "publishing|"
    assert db.sql(f"SELECT to_jsonb(j) FROM publish_jobs j WHERE task_id={q(held)}") == prior
    result = json.loads(db.sql(f"SELECT to_jsonb(j) FROM publish_jobs j WHERE task_id={q(unknown)}"))
    assert result["operation_key"] == "test-original:" + unknown and result["state"] == "unknown"
    assert result["response_json"] == {"evidence": 17, "timeout_recovery": "unknown",
                                       "verify_platform_before_retry": True}
    assert db.sql("SELECT count(*) FROM outbox_events") == "0"
    print("PASS shared gate, actual 60s tick, original key, no dispatch, clean SIGTERM", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent-netns", required=True)
    parser.add_argument("--c", required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-publish-timeout-resident-", dir="/tmp") as tmp:
        env = {"PATH": PATH, "HOME": tmp, "LC_ALL": "C", "TMPDIR": tmp}
        namespace_check(env, args.parent_netns)
        db = Fixture(Path(tmp), env)
        try:
            db.init()
            exercise(db, args.c.resolve(strict=True), env)
        finally:
            db.close()


if __name__ == "__main__":
    main()
