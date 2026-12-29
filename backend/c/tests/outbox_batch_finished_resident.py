#!/usr/bin/env python3
"""Real publish-batch-finished CLI with no external network or DB."""
from pathlib import Path
import signal
import subprocess

import outbox_publish_cleanup_resident as isolated
from outbox_batch_finished_isolated import ident, seed, snapshot
from worker_maintenance_resident import wait_for


def exercise(f, binary, env):
    env = dict(env, DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root), VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true")
    tick = [binary, "publish-batch-finished-tick"]
    worker = [binary, "publish-batch-finished-worker"]
    for command in (tick, worker):
        result = subprocess.run(command, env=dict(env, DATABASE_URL="invalid",
                                VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="TRUE"),
                                text=True, capture_output=True, timeout=4)
        assert result.returncode == 2 and "requires native-only" in result.stderr, result

    first = seed(f, flow="direct")
    held = seed(f, change="attempt_count=1")
    cleanup = seed(f, change="task_name='rust.publish.cleanup'")
    scheduled = seed(f, change="available_at=now()+interval '1 day'")
    broken = seed(f, change="aggregate_id='not-a-uuid'")
    before = snapshot(f)
    result = subprocess.run(tick, env=env, text=True, capture_output=True, timeout=8)
    assert result.returncode == 0 and result.stdout == "publish batch finished events acknowledged: 1\n", result
    after = snapshot(f)
    assert after["events"][first[0]]["status"] == "native_completed"
    assert after["events"][held[0]]["last_error"] == "existing operation requires reconciliation"
    for event in (cleanup, scheduled, broken):
        assert after["events"][event[0]] == before["events"][event[0]]
    assert after["tasks"] == before["tasks"] and after["flows"] == before["flows"]
    assert len(after["notices"]) == 1 and first[1] in after["receipts"]
    print("PASS exact native-only gate, one-shot selection, and no workflow transition", flush=True)

    failed = seed(f, flow="auto")
    f.sql(f"""CREATE FUNCTION reject_batch() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
           RAISE EXCEPTION 'test deferred COMMIT refusal'; END $$;
           CREATE CONSTRAINT TRIGGER reject_batch AFTER UPDATE ON outbox_events
           DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
           WHEN (NEW.id='{failed[0]}' AND NEW.status='native_completed') EXECUTE FUNCTION reject_batch()""")
    good = seed(f)
    log = Path(f.root) / "batch-worker.log"
    with log.open("w") as output:
        proc = subprocess.Popen(worker, stdin=subprocess.DEVNULL, stdout=output, stderr=output, env=env)
        try:
            wait_for(proc, log, lambda: "events acknowledged: 1" in log.read_text())
            current = snapshot(f)
            assert current["events"][good[0]]["status"] == "native_completed"
            assert current["events"][failed[0]]["status"] == "native_pending"
            assert failed[1] not in current["receipts"]
            assert "unable to commit PostgreSQL transaction" in log.read_text()
            f.sql("DROP TRIGGER reject_batch ON outbox_events; DROP FUNCTION reject_batch()")
            late = seed(f, flow="direct")
            wait_for(proc, log, lambda: "events acknowledged: 2" in log.read_text(), timeout=10)
            proc.send_signal(signal.SIGTERM)
            assert proc.wait(timeout=4) == 0, log.read_text()
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    current = snapshot(f)
    for record in (good, failed, late):
        assert current["events"][record[0]]["status"] == "native_completed"
        assert current["events"][record[0]]["attempt_count"] == 1
        assert record[1] in current["receipts"]
    assert len(current["notices"]) == 3
    print("PASS real five-second retry of original event, atomic receipts, and SIGTERM", flush=True)


if __name__ == "__main__":
    isolated.main(exercise, prefix="vr-batch-worker-")
