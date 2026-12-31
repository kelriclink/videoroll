#!/usr/bin/env python3
"""Exercise only explicit DB-only subtitle commands on isolated synthetic PG18."""
import argparse
from pathlib import Path
import subprocess
import tempfile
import time

from bili_p2_reconcile_tick import race
from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from worker_maintenance_resident import wait_for


TICK = "bili-subtitle-reconcile-tick"
WORKER = "bili-subtitle-reconcile-worker"
GATE = "VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI"
SEED = """
CREATE FUNCTION seed(label text, sync text DEFAULT NULL, due bool DEFAULT false) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    t uuid := gen_random_uuid(); p uuid := gen_random_uuid(); w uuid := gen_random_uuid(); s uuid := gen_random_uuid();
    prefix text := 'v2/sub/'||t||'/'||s||'/';
BEGIN
    IF label='legacy' THEN prefix := 'sub/'||t||'/'; END IF;
    IF label='traversal' THEN prefix := prefix||'../'; END IF;
    IF label='foreign' THEN prefix := 'v2/sub/'||p||'/'||s||'/'; END IF;
    INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES(t,'local','own','published','rust');
    INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES(w,t,1,'succeeded','publish','{}');
    INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result,available_at,finished_at)
        VALUES(p,w,t,'publish',1,label,'succeeded',
            '{"confirmed":true,"native_bilibili":true,"aid":"10","bvid":"BVprivate","parts":2}',now(),now()),
            (s,w,t,'subtitle',1,label||':s','succeeded',
             jsonb_build_object('srt_key',prefix||'subtitle.srt','no_speech',label='silence'),now(),now());
    INSERT INTO storage_objects(storage_key,size_bytes,state,retain_until)
        VALUES(prefix||'subtitle.srt',1,'live',now()),(prefix||'segments.json',1,'live',now());
    INSERT INTO assets(id,task_id,kind,storage_key)
        VALUES(gen_random_uuid(),t,'subtitle_srt',prefix||'subtitle.srt'),
              (gen_random_uuid(),t,'segments_json',prefix||'segments.json');
    IF sync IS NOT NULL THEN
        UPDATE operation_inbox SET bili_sync_source_key=prefix||'subtitle.srt',bili_sync_aid=10,
            bili_sync_bvid='BVprivate',bili_sync_parts=2,bili_sync_state=sync,bili_sync_created_at=now(),
            bili_sync_submitted='{"41:en:checksum":true}',bili_sync_attempts=4,bili_sync_inflight_cid=78,
            bili_sync_inflight_lan='en',bili_sync_inflight_checksum='checksum',bili_sync_lease_token=gen_random_uuid(),
            bili_sync_lease_until=now()-interval '1 day',bili_sync_next_attempt_at=now()-interval '2 days',
            bili_sync_reference_deadline=now()+CASE WHEN due THEN -1 ELSE 1 END*interval '1 day' WHERE id=p;
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
            SELECT storage_key,'bilibili_subtitle',p,'native_srt' FROM assets WHERE task_id=t;
    END IF;
END $$;
CREATE VIEW refs AS SELECT operation_key,storage_key FROM storage_object_refs r JOIN operation_inbox i ON i.id=r.owner_id
    WHERE owner_type='bilibili_subtitle' AND role='native_srt';
CREATE FUNCTION snapshot() RETURNS text LANGUAGE sql AS $$
    SELECT md5(jsonb_build_array((SELECT jsonb_agg(to_jsonb(i) ORDER BY id) FROM operation_inbox i),
        (SELECT jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_id,owner_type,role) FROM storage_object_refs r))::text);
$$;
"""


def exercise(db, binary, minimal):
    sql = db.sql
    env = dict(db.env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(db.root / "no-storage"))

    def tick(*args, exe=binary, command=TICK, gate="true", rc=0, **extra):
        run = dict(env, **extra)
        if gate is not None:
            run[GATE] = gate
        p = subprocess.run([exe, command, *args], env=run, capture_output=True, text=True, timeout=18)
        assert p.returncode == rc, (p.stdout, p.stderr)
        assert not any(secret in p.stdout + p.stderr for secret in (db.token, db.password, "BVprivate"))
        return p

    sql(SEED + """
        SELECT seed('send','submitting',true); SELECT seed('prep','running'); SELECT seed('live','running');
        SELECT seed('null','submitting'); SELECT seed('queued','pending',true); SELECT seed('unknown','unknown',true);
        UPDATE operation_inbox SET bili_sync_lease_until=now()+interval '1 day' WHERE operation_key='live';
        UPDATE operation_inbox SET bili_sync_lease_until=NULL WHERE operation_key='null';
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
            SELECT bili_sync_source_key,'task',id,'native_srt' FROM operation_inbox WHERE operation_key='send' UNION ALL
            SELECT bili_sync_source_key,'bilibili_subtitle',id,'other' FROM operation_inbox WHERE operation_key='send';
        INSERT INTO app_settings(key,value_json) VALUES('bilibili.publish','{"subtitle_sync_enabled":false}'),
            ('workflow.global_pause','{"paused":true}');
        CREATE TABLE prior AS SELECT operation_key k,to_jsonb(i) body FROM operation_inbox i;
    """)
    before = sql("SELECT snapshot()")
    for command in (TICK, WORKER):
        assert "backend libraries" in tick(command=command, exe=minimal, rc=2).stderr
        tick("extra", command=command, rc=2)
        for gate in (None, "1", "TRUE", "false"):
            assert GATE in tick(command=command, gate=gate, rc=2).stderr
        for flag in ("0", "false"):
            assert GATE in tick(command=command, VIDEOROLL_V2_BILIBILI_SUBTITLES=flag, rc=2).stderr
    assert "disabled" in tick().stdout and before == sql("SELECT snapshot()")
    sql("DELETE FROM app_settings WHERE key='bilibili.publish'")
    # The switch may not exist yet. A settings writer can insert a new
    # disable row; the reader must see it before releasing references.
    disable = "INSERT INTO app_settings(key,value_json) VALUES('bilibili.publish','{\"subtitle_sync_enabled\":false}')"
    assert "disabled" in race(db, tick, "LOCK TABLE app_settings IN ROW EXCLUSIVE MODE", disable)[0]
    assert before == sql("SELECT snapshot()")
    sql("DELETE FROM app_settings WHERE key='bilibili.publish'")
    assert "unknown=1 retry=1 released=6 recovered=0" in tick().stdout
    assert sql("""
        WITH mask AS (SELECT ARRAY['bili_sync_state','bili_sync_last_error','bili_sync_lease_token','bili_sync_lease_until',
                   'updated_at','bili_sync_next_attempt_at'] cols)
        SELECT bool_and(CASE WHEN k IN ('send','prep') THEN (to_jsonb(i)-cols)=(body-cols)
          AND bili_sync_lease_token IS NULL AND bili_sync_lease_until IS NULL
          AND CASE WHEN k='send' THEN bili_sync_state='unknown'
            AND bili_sync_next_attempt_at=(body->>'bili_sync_next_attempt_at')::timestamptz
            AND bili_sync_last_error='subtitle draft preSave ownership expired; external status requires verification'
          ELSE bili_sync_state='retry' AND bili_sync_next_attempt_at=updated_at+interval '60 seconds'
            AND bili_sync_last_error='subtitle preparation ownership expired' END
          ELSE to_jsonb(i)=body END) FROM operation_inbox i JOIN prior ON operation_key=k,mask;
        SELECT count(*)=6 AND bool_and(operation_key IN ('live','prep','null')) FROM refs;
        SELECT count(*)=8 FROM storage_object_refs;
    """) == "t\nt\nt"
    print("PASS flags, no claim, timed-out send vs preparation, exact release and preserved evidence", flush=True)

    sql("""
        SELECT seed(label) FROM unnest(ARRAY['valid','no-timeline','legacy','traversal','foreign','silence','unknown-result',
            'invalid','local','missing','dirty','stale']) label;
        UPDATE operation_inbox SET result_json=result_json||'{"confirmed":false}' WHERE operation_key='unknown-result';
        UPDATE operation_inbox SET result_json=result_json||'{"aid":"9223372036854775808"}' WHERE operation_key='invalid';
        UPDATE operation_inbox SET result_json=result_json||'{"srt_key":"missing"}' WHERE operation_key='missing:s';
        UPDATE operation_inbox SET bili_sync_inflight_cid=51 WHERE operation_key='dirty';
        INSERT INTO app_settings(key,value_json) SELECT 'bilibili.subtitle_sync.'||id,'{"enabled":false}'
            FROM operation_inbox WHERE operation_key='local';
        UPDATE storage_objects SET state='deleting' WHERE storage_key IN (SELECT storage_key FROM assets JOIN vr2_jobs j
            USING(task_id) WHERE operation_key='no-timeline' AND kind::text='segments_json');
        INSERT INTO assets(id,task_id,kind,storage_key,created_at)
            SELECT gen_random_uuid(),task_id,'subtitle_srt','sub/'||task_id||'/legacy.srt',now()+interval '1 hour'
            FROM vr2_jobs WHERE operation_key='stale';
    """)
    assert "recovered=2 skipped=10" in tick().stdout
    assert sql("""
        SELECT count(*)=2 AND bool_and(bili_sync_state='pending' AND bili_sync_aid=10 AND bili_sync_bvid='BVprivate'
          AND bili_sync_parts=2 AND bili_sync_created_at=updated_at AND bili_sync_next_attempt_at=updated_at+interval '120 seconds'
          AND bili_sync_reference_deadline=updated_at+interval '7 days' AND bili_sync_attempts=0 AND bili_sync_lease_token IS NULL)
          FROM operation_inbox WHERE operation_key IN ('valid','no-timeline');
        SELECT count(*)=3 AND bool_and(operation_key='valid' OR storage_key LIKE '%/subtitle.srt') FROM refs
          WHERE operation_key IN ('valid','no-timeline');
    """) == "t\nt"
    before = sql("SELECT snapshot()")
    assert "recovered=0" in tick().stdout and before == sql("SELECT snapshot()")
    print("PASS v2-only eligibility, untrusted receipts, local disable, timeline pin and replay", flush=True)

    sql("""
        SELECT seed('renew','submitting'); SELECT seed('deadline','pending',true);
        SELECT seed('changed'); SELECT seed('winner'); SELECT seed('gc');
    """)
    lock = "SELECT 1 FROM operation_inbox WHERE operation_key='renew' FOR UPDATE"
    change = "UPDATE operation_inbox SET bili_sync_lease_until=now()+interval '1 day' WHERE operation_key='renew'"
    # Isolate discovery races from the preceding expiration pass.
    sql("UPDATE operation_inbox SET status='pending' WHERE operation_key IN ('changed','winner','gc')")
    assert "unknown=0 retry=0 released=2" in race(db, tick, lock, change)[0]
    sql("SELECT seed('renew-deadline','pending',true)")
    lock = "SELECT 1 FROM operation_inbox WHERE operation_key='renew-deadline' FOR UPDATE"
    change = "UPDATE operation_inbox SET bili_sync_reference_deadline=now()+interval '7 days' WHERE operation_key='renew-deadline'"
    assert "released=0" in race(db, tick, lock, change)[0]
    assert sql("SELECT count(*) FROM refs WHERE operation_key='renew-deadline'") == "2"
    sql("UPDATE operation_inbox SET status='succeeded' WHERE operation_key IN ('changed','winner','gc')")
    lock = "SELECT 1 FROM storage_objects WHERE storage_key LIKE '%/subtitle.srt' FOR UPDATE"
    change = """
        UPDATE operation_inbox SET result_json=result_json||'{"aid":52}' WHERE operation_key='changed';
        UPDATE storage_objects SET state='deleting' WHERE storage_key IN (SELECT storage_key FROM assets JOIN vr2_jobs
            USING(task_id) WHERE operation_key='gc' AND kind::text='subtitle_srt')
    """
    results = race(db, tick, lock, change, workers=2)
    assert "recovered=0" in results[0] and "recovered=1" in results[1], results
    assert sql("""
        SELECT count(*)=2 AND bool_and(operation_key='winner') FROM refs WHERE operation_key IN ('winner','gc','changed');
    """) == "t"
    assert "recovered=1" in tick().stdout
    assert sql("SELECT bili_sync_aid FROM operation_inbox WHERE operation_key='changed'") == "52"
    print("PASS lease and reference renewal, receipt change, GC race and concurrent recovery", flush=True)

    sql("""
        SELECT seed('fault'); CREATE SEQUENCE errors;
        CREATE FUNCTION fault() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
            PERFORM nextval('errors'); RAISE EXCEPTION 'BVprivate'; END $$;
        CREATE TRIGGER pin_fault BEFORE INSERT ON storage_object_refs FOR EACH ROW
            WHEN (NEW.storage_key LIKE '%/segments.json') EXECUTE FUNCTION fault();
    """)
    before = sql("SELECT snapshot()")
    assert "failed" in tick(rc=1).stderr and before == sql("SELECT snapshot()")
    sql("""
        DROP TRIGGER pin_fault ON storage_object_refs;
        CREATE FUNCTION disturb() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
            UPDATE operation_inbox SET result_json='{}' WHERE id=NEW.owner_id; RETURN NEW; END $$;
        CREATE TRIGGER disturb AFTER INSERT ON storage_object_refs FOR EACH ROW EXECUTE FUNCTION disturb();
    """)
    assert "failed" in tick(rc=1).stderr and before == sql("SELECT snapshot()")
    sql("""
        DROP TRIGGER disturb ON storage_object_refs;
        CREATE CONSTRAINT TRIGGER commit_fault AFTER UPDATE ON operation_inbox DEFERRABLE INITIALLY DEFERRED
            FOR EACH ROW WHEN (NEW.operation_key='fault') EXECUTE FUNCTION fault();
    """)
    assert "unconfirmed" in tick(command=WORKER, rc=1).stderr
    assert before == sql("SELECT snapshot()") and sql("SELECT last_value FROM errors") == "2"
    sql("""
        DROP TRIGGER commit_fault ON operation_inbox; SELECT seed('expired','running',true);
        CREATE CONSTRAINT TRIGGER release_fault AFTER DELETE ON storage_object_refs DEFERRABLE INITIALLY DEFERRED
            FOR EACH ROW EXECUTE FUNCTION fault();
    """)
    before = sql("SELECT snapshot()")
    assert "unconfirmed" in tick(rc=1).stderr
    assert before == sql("SELECT snapshot()") and sql("SELECT last_value FROM errors") == "3"
    sql("DROP TRIGGER release_fault ON storage_object_refs")
    print("PASS pin and evidence rollback; unconfirmed pin and release stop without replay", flush=True)

    log = db.root / "worker.log"
    start = time.monotonic()
    with log.open("wb") as stream, subprocess.Popen([binary, WORKER], env={**env, GATE: "true"},
            stdout=stream, stderr=stream) as process:
        try:
            wait_for(process, log, lambda: "retry=1 released=2 recovered=1" in log.read_text(), timeout=7)
            sql("SELECT seed('batch'||i) FROM generate_series(1,31) i")
            wait_for(process, log, lambda: "recovered=30" in log.read_text(), timeout=53)
            assert 44.5 <= time.monotonic()-start < 55
            process.terminate()
            assert process.wait(timeout=3) == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    assert "recovered=1" in tick().stdout
    assert not (db.root / "no-storage").exists()
    print("PASS 30-row rollover, immediate and actual 45s passes, idle SIGTERM, no storage access", flush=True)

    # Same timestamp, first 30 receipts fail locked validation. A new process
    # must resume after the last skipped UUID, then wrap back to repaired rows.
    sql("""SELECT seed('cursor-'||i) FROM generate_series(1,31) i;
        CREATE TABLE scan_order AS SELECT id,row_number() OVER (ORDER BY id) AS n
            FROM operation_inbox WHERE operation_key LIKE 'cursor-%' AND stage='publish';
        UPDATE operation_inbox i SET result_json=result_json||jsonb_build_object('confirmed',n=31)
            FROM scan_order s WHERE i.id=s.id""")
    assert "recovered=0 skipped=30" in tick().stdout
    sql("""UPDATE operation_inbox SET result_json=result_json||'{"confirmed":true}'::jsonb
            WHERE id=(SELECT id FROM scan_order WHERE n=1)""")
    assert "recovered=1" in tick().stdout
    assert sql("SELECT n FROM scan_order JOIN operation_inbox USING(id) WHERE bili_sync_state='pending'") == "31"
    assert "recovered=1" in tick().stdout
    assert sql("SELECT count(*) FROM scan_order JOIN operation_inbox USING(id) WHERE bili_sync_state='pending'") == "2"
    print("PASS subtitle cursor advances over 30 skipped receipts, breaks ties and wraps", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--c", type=Path, required=True)
    parser.add_argument("--minimal", type=Path, required=True)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-sub-reconcile-") as directory:
        env = {"PATH": PATH, "HOME": directory}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(Path(directory), env)
        try:
            fixture.init()
            exercise(fixture, args.c.resolve(strict=True), args.minimal.resolve(strict=True))
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
