#!/usr/bin/env python3
"""Private PG18, real C processes; no file collector or external endpoints."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from outbox_publish_cleanup_isolated import register, target_batch, SHA
from worker_maintenance_resident import wait_for


def exercise(f, binary):
    sql = f.sql
    storage = f.root / "not-created"
    env = dict(f.env, DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(storage))
    assert sql("SELECT inet_server_addr() IS NULL") == "t"

    def tick(hours="48", rc=0):
        p = subprocess.run([binary, "storage-retention-tick"], text=True, timeout=15,
                           env=dict(env, FAILED_TASK_RESOURCE_RETENTION_HOURS=hours), capture_output=True)
        assert p.returncode == rc and not storage.exists(), p
        if rc:
            assert not p.stdout and p.stderr, p
            return
        assert not p.stderr, p
        return tuple(int(pair.split("=")[1]) for pair in p.stdout.split()[1:])

    def seed(status="failed", age="3 days", state=None):
        t, w = str(uuid4()), str(uuid4())
        state = state or ("succeeded" if status == "published" else status)
        sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
            VALUES('{t}','local','own','{status}','rust',now()-interval '{age}');
            INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
            VALUES('{w}','{t}',1,'{state}','cleanup','{{}}')""")
        return t, w

    def policy(value):
        sql(f"""INSERT INTO app_settings(key,value_json) VALUES('storage.retention','{{"asset_ttl_days":{value}}}')
            ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json""")

    def event(w):
        data = sql(f"SELECT details FROM workflow_events WHERE workflow_id='{w}' AND kind='storage.cleanup_scheduled'")
        return json.loads(data) if data else None

    assert tick() == (0, 0, 0)
    t, w = seed()
    other, recent = seed(age="2 hours")
    _, canceled = seed("canceled")
    paused, saved = seed("canceled")
    sql(f"UPDATE tasks SET stopped_status='downloaded',updated_at=now()-interval '4 days' WHERE id='{paused}'")
    p, published = seed("published")
    register(f, p, f"v2/raw/{p}/video.mp4", "video_raw")
    key = f"v2/raw/{t}/input.mp4"
    register(f, t, key, "video_raw", hold="now()+interval '3 days'")
    register(f, t, f"work/{t}/audio_{SHA[:16]}_123456789abc.wav", "audio_wav")
    register(f, t, f"work/{t}/audio_{SHA[:16]}_123456789def.wav", "audio_wav", digest="b"*64)
    register(f, t, f"v2/raw/{other}/foreign.mp4", "video_raw")
    sql(f"""INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES
        ('{key}','workflow','{w}','input'),('{key}','task','{other}','shared')""")
    assert tick(" 1") == (1, 0, 0)
    assert event(w) == {"task_id": t, "grace_seconds": 3600, "released_refs": 3, "unverified_keys_retained": 2}
    assert sql(f"SELECT count(*) FROM storage_workdirs WHERE task_id='{t}' AND state='retained' AND due_at>now()+interval '59 minutes'") == "4"
    assert sql(f"SELECT retain_until>=manual_hold_until FROM storage_objects WHERE storage_key='{key}'") == "t"
    assert sql(f"SELECT owner_id FROM storage_object_refs WHERE storage_key='{key}'") == other
    assert tick() == (0, 0, 0) and not event(recent)
    for days in (0, -1, 1.0, '"1"', "true", 2**63, 5000):
        policy(days)
        assert tick() == (0, 0, 0), days
    policy(1)
    assert tick("0") == (2, 1, 0)
    assert event(recent) and event(canceled) and event(published) and not event(saved)
    print("PASS typed retention, default hours, stopped checkpoint, native/legacy refs, manual hold, replay", flush=True)

    guarded, live = seed()
    sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state) VALUES(gen_random_uuid(),'{guarded}',2,'paused')")
    pending, pending_w = seed()
    sql(f"UPDATE vr2_workflows SET configuration=jsonb_build_object('post_publish_p2',gen_random_uuid()::text) WHERE id='{pending_w}'")
    q, waiting = seed("published")
    register(f, q, f"v2/raw/{q}/in.mp4", "video_raw")
    b = target_batch(f, q, finish="now()-interval '23 hours'")
    assert tick() == (0, 0, 2)
    sql(f"UPDATE publish_batches SET finished_at=now()-interval '25 hours' WHERE id='{b}'")
    assert tick() == (0, 1, 1) and event(waiting)
    assert not event(live) and not event(pending_w)
    sql(f"UPDATE vr2_workflows SET configuration='{{}}' WHERE id='{pending_w}'")
    with ThreadPoolExecutor(max_workers=4) as pool:
        assert sum(v[0] for v in pool.map(lambda _: tick(), range(4))) == 1
    assert event(pending_w)
    print("PASS competing flow, unresolved P2, current batch 24h, concurrent single receipt", flush=True)

    task, wf = seed()
    register(f, task, f"v2/raw/{task}/retry.mp4", "video_raw")
    sql("""CREATE FUNCTION deny_cleanup() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RAISE EXCEPTION 'fixture rejection'; END $$;
        CREATE CONSTRAINT TRIGGER reject_commit AFTER INSERT ON workflow_events
        DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION deny_cleanup()""")
    tick(rc=1)
    assert not event(wf)
    assert sql(f"SELECT count(*) FROM storage_workdirs WHERE task_id='{task}'") == "0"
    assert sql(f"SELECT count(*) FROM storage_object_refs WHERE owner_id='{task}'") == "1"
    sql("DROP TRIGGER reject_commit ON workflow_events")
    assert tick() == (1, 0, 0) and event(wf)["released_refs"] == 1
    print("PASS failed COMMIT rolls back references, workdir and event; next discovery settles once", flush=True)

    # A competing transaction changing child evidence must not be read as
    # the last committed success even when its parent task is unlocked.
    pt, pw = seed("published")
    register(f, pt, f"v2/raw/{pt}/lock.mp4", "video_raw")
    batch = target_batch(f, pt)
    lock = f.docker("exec", "-i", f.container, "psql", "-U", "postgres", "-XAtq", "-v", "ON_ERROR_STOP=1")
    with subprocess.Popen(lock, env=f.env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as owner:
        owner.stdin.write(f"BEGIN; UPDATE publish_batches SET state='failed' WHERE id='{batch}'; SELECT 1;\n")
        owner.stdin.flush()
        assert owner.stdout.readline().strip() == "1"
        assert tick() == (0, 0, 1) and not event(pw)
        owner.communicate("ROLLBACK;\n", timeout=5)
        assert owner.returncode == 0
    assert tick() == (0, 1, 0) and event(pw)
    print("PASS locked publication evidence defers only that workflow", flush=True)

    # Drop the client after COMMIT was sent. Let the private server finish
    # and verify a later scan discovers the receipt instead of replaying it.
    lost, lost_w = seed()
    register(f, lost, f"v2/raw/{lost}/lost.mp4", "video_raw")
    sql("""CREATE FUNCTION hold_commit() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN PERFORM pg_sleep(1.8); RETURN NEW; END $$;
        CREATE CONSTRAINT TRIGGER delay_commit AFTER INSERT ON workflow_events
        DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION hold_commit()""")
    log = f.root / "lost.log"
    with log.open("wb") as stream, subprocess.Popen([binary, "storage-retention-tick"], env=env,
            stdout=stream, stderr=stream) as proc:
        try:
            wait_for(proc, log, lambda: sql("SELECT pid FROM pg_stat_activity WHERE application_name="
                     "'videoroll-c-backend' AND query='COMMIT' AND wait_event='PgSleep'"))
        finally:
            proc.kill()
            proc.wait(timeout=3)
    sql("DROP TRIGGER delay_commit ON workflow_events")  # waits for the in-flight transaction
    assert event(lost_w)["released_refs"] == 1 and tick() == (0, 0, 0)
    assert sql(f"SELECT count(*) FROM workflow_events WHERE workflow_id='{lost_w}'") == "1"
    print("PASS server committed after client exit; next pass left the original receipt intact", flush=True)

    sql("""WITH seeded AS (INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
        SELECT gen_random_uuid(),'local','own','failed','rust',now()-interval '10 days' FROM generate_series(1,51) RETURNING id)
        INSERT INTO vr2_workflows(id,task_id,generation,state,updated_at)
        SELECT gen_random_uuid(),id,1,'failed',now()-interval '10 days' FROM seeded""")
    last, last_w = seed()
    assert tick() == (50, 0, 0) and not event(last_w)
    log = f.root / "resident.log"
    with log.open("wb") as stream, subprocess.Popen([binary, "storage-retention-worker"], env=env,
            stdout=stream, stderr=stream) as proc:
        try:
            wait_for(proc, log, lambda: "terminal=2 published=0 deferred=0" in log.read_text())
            assert event(last_w)
            proc.terminate()
            assert proc.wait(timeout=3) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=3)
    assert tick() == (0, 0, 0) and not storage.exists()
    print("PASS 50 oldest first, immediate resident tick and SIGTERM; no filesystem access", flush=True)

    # Both queues have tied timestamps and 50 workflow guards that only the
    # locked release check sees. Their cursors must progress independently.
    sql("""CREATE TABLE scan_order AS
        SELECT *,row_number() OVER (PARTITION BY published ORDER BY w) AS n FROM
        (SELECT gen_random_uuid() t,gen_random_uuid() w,i>51 published FROM generate_series(1,102) i) ids;
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
            SELECT t,'local','own','failed','rust',now()-interval '5 days' FROM scan_order WHERE NOT published;
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
            SELECT t,'local','own','published','rust',now()-interval '4 days' FROM scan_order WHERE published;
        INSERT INTO vr2_workflows(id,task_id,generation,state,updated_at,configuration)
            SELECT w,t,1,CASE WHEN published THEN 'succeeded' ELSE 'failed' END,now()-interval '5 days',
                CASE WHEN n<=50 THEN jsonb_build_object('post_publish_p2',gen_random_uuid()::text) ELSE '{}' END
            FROM scan_order;
        INSERT INTO storage_objects(storage_key,size_bytes,state,retain_until)
            SELECT 'v2/raw/'||t||'/video.mp4',1,'live',now() FROM scan_order WHERE published;
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
            SELECT 'v2/raw/'||t||'/video.mp4','task',t,'video' FROM scan_order WHERE published""")
    assert tick() == (0, 0, 100)
    sql("UPDATE vr2_workflows SET configuration='{}' WHERE id IN (SELECT w FROM scan_order WHERE n=1)")
    assert tick() == (1, 1, 0)
    assert sql("SELECT count(*) FROM workflow_events JOIN scan_order ON workflow_id=w "
               "WHERE kind='storage.cleanup_scheduled' AND n=51") == "2"
    assert tick() == (1, 1, 98)
    print("PASS independent retention cursors bypass 50 deferrals per queue and wrap", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--c", required=True, type=Path)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-retention-") as directory:
        root = Path(directory)
        env = {"PATH": PATH, "HOME": str(root)}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(root, env)
        try:
            fixture.init()
            exercise(fixture, args.c.resolve(strict=True))
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
