#!/usr/bin/env python3
"""Resident download claims survive exhausted cleanup stalls on disposable PG18."""
from contextlib import contextmanager
from pathlib import Path
import subprocess
import tempfile
import time

from download_worker import f, item, seed, setting, sql, state, wait


@contextmanager
def locked_task(task):
    # Keep this transaction open even after the resident claims a normal job.
    # psql echoes a marker only after it has actually acquired the row lock.
    with subprocess.Popen(["docker", "exec", "-i", f.CONTAINER, "psql", "-U", "postgres",
                           "-Atq", "-v", "ON_ERROR_STOP=1"], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as holder:
        try:
            holder.stdin.write(f"BEGIN; SELECT id FROM tasks WHERE id='{task}' FOR UPDATE;\n")
            holder.stdin.flush()
            assert holder.stdout.readline().strip() == task
            yield
        finally:
            holder.stdin.close()  # Disconnect rolls back and releases the lock.
            assert holder.wait(timeout=5) == 0


@contextmanager
def slow_settlement(job):
    # Cancel late in the transaction, after the job/workflow/task updates.
    sql(f"""CREATE FUNCTION stall_exhausted_fixture() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN
            IF NEW.job_id='{job}' AND NEW.kind='job.failed_attempt' THEN
                PERFORM pg_sleep(30);
            END IF;
            RETURN NEW;
        END $$;
        CREATE TRIGGER stall_exhausted_fixture BEFORE INSERT ON workflow_events
          FOR EACH ROW EXECUTE FUNCTION stall_exhausted_fixture()""")
    try:
        yield
    finally:
        sql("DROP TRIGGER stall_exhausted_fixture ON workflow_events; DROP FUNCTION stall_exhausted_fixture()")


def check(root, db, media, mode):
    expired = seed(state="running", attempts=1, until="now()-interval '1 minute'")
    task, flow, job = expired
    normal = item(root, media)["job"]
    activity = "FROM pg_stat_activity WHERE application_name='videoroll-c-backend'"
    blocked = (" AND cardinality(pg_blocking_pids(pid))>0 AND query LIKE '%FOR UPDATE%'" if mode == "lock busy"
               else " AND wait_event='PgSleep' AND query LIKE 'INSERT INTO workflow_events%'")
    stall = locked_task(task) if mode == "lock busy" else slow_settlement(job)
    budget = 1 if mode == "lock busy" else 3
    claim = f"SELECT count(*) FROM workflow_events WHERE job_id='{normal}' AND kind='job.claimed'"
    unchanged = f"""SELECT j.state='running' AND j.attempts=1 AND j.lease_token IS NOT NULL
       AND t.status='created' AND w.state='running'
       AND NOT EXISTS (SELECT 1 FROM workflow_events WHERE job_id='{job}' AND kind='job.failed_attempt')
       FROM vr2_jobs j JOIN tasks t ON t.id='{task}' JOIN vr2_workflows w ON w.id='{flow}' WHERE j.id='{job}'"""
    log_path = root / f"worker-{budget}s.log"

    def blocked_pid():
        nonlocal pid
        pid = sql("SELECT pid " + activity + blocked)
        return bool(pid)

    pid = ""
    with log_path.open("w") as log:
        proc = None
        try:
            with stall:
                start = time.monotonic()
                proc = subprocess.Popen([f.C, "download-worker"], env=f.env_for(root, db), stderr=log)
                wait(blocked_pid, seconds=5)
                assert sql(claim) == "0", "normal claim preceded maintenance timeout"
                print(f"Observed {mode}: PG18 worker pid={pid} blocked in exhausted cleanup; normal job still queued",
                      flush=True)
                try:
                    wait(lambda: sql(claim) == "1", seconds=budget + 4)
                except AssertionError as exc:
                    raise AssertionError(("normal claim never happened while maintenance was stalled",
                                          sql(claim), sql("SELECT pid " + activity + blocked),
                                          log_path.read_text())) from exc
                elapsed = time.monotonic() - start
                assert sql(unchanged) == "t", "partially committed failed maintenance"
                assert sql("SELECT pid " + activity) == pid, "worker reconnected instead of reusing pool"
                output = log_path.read_text()
                assert f"exhausted cleanup deferred ({mode}," in output and "reconnecting" not in output, output
                print(f"PASS normal job claimed in {elapsed:.2f}s with {budget}s maintenance budget; "
                      f"{mode} deferred without reconnect or partial settlement", flush=True)
            wait(lambda: state(expired) == "failed")
            assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.failed_attempt'") == "1"
            print("PASS next round settled the deferred exhausted job exactly once", flush=True)
        finally:
            if proc is not None:
                proc.terminate()
                try:
                    assert proc.wait(timeout=5) == 0, log_path.read_text()
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
                    raise


def main():
    try:
        db = f.initialize()
        assert int(sql("SHOW server_version_num")) // 10000 == 18
        setting("workflow.global_pause", {"paused": False})
        with tempfile.TemporaryDirectory(prefix="vr-exhausted-db-budget-") as work:
            root = Path(work)
            media = root / "sample.mp4"
            subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=160x90:d=1",
                            "-threads", "1", "-c:v", "mpeg4", str(media)], check=True, timeout=20)
            check(root, db, media, "lock busy")
            check(root, db, media, "query canceled")
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
