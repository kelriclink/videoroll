#!/usr/bin/env python3
"""Real C publish-cleanup CLI in a private network namespace and PG18."""
import argparse
from pathlib import Path
import signal
import subprocess
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from outbox_publish_cleanup_isolated import event, ident, scenario, snapshot
from worker_maintenance_resident import wait_for


def exercise(f, binary, env):
    env = dict(env, DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root), VIDEOROLL_V2_C_PUBLISH_CLEANUP="true", VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true")

    def tick(overrides=None):
        return subprocess.run([binary, "publish-cleanup-tick"], text=True, capture_output=True,
                              env=dict(env, **(overrides or {})), timeout=8)

    # Just one due candidate; other statuses, task names and aggregate IDs must
    # not be read as candidates or interfered with by the cleanup handler.
    task, batch, ready = scenario(f)
    foreign, malformed, missing, done = (event(f, task, batch) for _ in range(4))
    future = event(f, task, batch, available="now()+interval '1 day'")
    f.sql(f"""UPDATE outbox_events SET task_name='rust.publish.batch_finished' WHERE id='{foreign}';
           UPDATE outbox_events SET aggregate_id='not-a-uuid' WHERE id='{malformed}';
           UPDATE outbox_events SET aggregate_id='{ident()}' WHERE id='{missing}';
           UPDATE outbox_events SET status='native_completed' WHERE id='{done}';""")
    before = snapshot(f)
    result = tick({"DATABASE_URL": "not-a-valid-connection-string",
                   "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY": "TRUE"})
    assert result.returncode == 2 and "native-only outbox mode" in result.stderr, result
    assert snapshot(f) == before
    result = tick()
    assert result.returncode == 0 and result.stdout.strip().endswith(": 1"), result
    after = snapshot(f)
    assert after["events"][ready]["status"] == "native_completed"
    for eid in (foreign, malformed, missing, done, future):
        assert before["events"][eid] == after["events"][eid]
    print("PASS native-only pre-connection gate and exact due-event selection", flush=True)

    # Poison the entire first page with a deferred COMMIT error. All rows
    # tie on available_at and created_at; the UUID tie-break must advance.
    _, bad_batch, bad = scenario(f)
    _, good_batch, good = scenario(f)
    bad_key = "publish-cleanup:" + bad_batch
    good_key = "publish-cleanup:" + good_batch
    f.sql(f"""UPDATE outbox_events SET available_at=now()-interval '1 hour',
       created_at=now()-interval '1 hour' WHERE id='{bad}';
       INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,
          operation_key,status,available_at,created_at)
       SELECT gen_random_uuid(),event_type,aggregate_type,aggregate_id,task_name,args_json,
          operation_key,status,available_at,created_at FROM outbox_events
          CROSS JOIN generate_series(1,31) WHERE id='{bad}';
       CREATE FUNCTION reject_cleanup_selector_commit() RETURNS trigger LANGUAGE plpgsql AS $$
       BEGIN RAISE EXCEPTION 'fixture rejects cleanup commit'; END $$;
       CREATE CONSTRAINT TRIGGER reject_cleanup_selector_commit AFTER UPDATE ON outbox_events
       DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
       WHEN (NEW.operation_key='{bad_key}' AND NEW.status='native_completed')
       EXECUTE FUNCTION reject_cleanup_selector_commit();""")
    log = f.root / "cleanup.log"
    started = time.monotonic()
    with log.open("wb") as stream, subprocess.Popen([binary, "publish-cleanup-worker"],
            env=env, stdout=stream, stderr=stream) as process:
        try:
            wait_for(process, log, lambda: "publish cleanup incomplete:" in log.read_text(), timeout=4)
            assert f.sql(f"SELECT status FROM outbox_events WHERE id='{good}'") == "native_pending"
            _, late_batch, late = scenario(f)
            # Even a backdated event inserted after the first read must wait
            # for the next sweep instead of extending the current one.
            f.sql(f"UPDATE outbox_events SET available_at=now()-interval '1 minute' WHERE id='{late}'")
            wait_for(process, log, lambda: f.sql(f"SELECT status='native_completed' FROM outbox_events "
                                                  f"WHERE id='{good}'") == "t")
            assert time.monotonic() - started >= 4.5
            after = snapshot(f)
            assert good_key in after["receipts"] and bad_key not in after["receipts"]
            assert after["events"][late]["status"] == "native_pending"
            rows = [r for r in after["events"].values() if r["operation_key"] == bad_key]
            assert len(rows) == 32 and all(r["status"] == "native_pending" and
                                           r["attempt_count"] == 0 for r in rows)
            f.sql("DROP TRIGGER reject_cleanup_selector_commit ON outbox_events")
            wait_for(process, log, lambda: f.sql(f"SELECT count(*) FROM outbox_events "
                f"WHERE operation_key='{bad_key}' AND status='native_completed'") == "32")
            wait_for(process, log, lambda: f.sql(f"SELECT status FROM outbox_events WHERE id='{late}'")
                     == "native_completed")
            after = snapshot(f)
            assert sum(r["attempt_count"] for r in after["events"].values() if r["operation_key"] == bad_key) == 1
            assert after["receipts"][bad_key]["status"] == "completed"
            assert after["receipts"]["publish-cleanup:" + late_batch]["status"] == "completed"
            print("PASS five-second ticks, UUID keyset, sweep cutoff, rollback and durable replay", flush=True)
            process.send_signal(signal.SIGTERM)
            assert process.wait(timeout=4) == 0, log.read_text()
            print("PASS stopped cleanly after a confirmed transaction", flush=True)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def main(run=exercise, prefix="vr-cleanup-worker-"):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent-netns", required=True)
    parser.add_argument("--c", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix=prefix, dir="/tmp") as tmp:
        root = Path(tmp)
        env = {"PATH": PATH, "HOME": tmp, "LC_ALL": "C", "TMPDIR": tmp}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(root, env)
        try:
            fixture.init()
            run(fixture, args.c.resolve(strict=True), env)
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
