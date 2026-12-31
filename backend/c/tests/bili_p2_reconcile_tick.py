#!/usr/bin/env python3
"""Run the real P2 reconciliation CLI only against a disposable, private PG18."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import signal
import subprocess
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from worker_maintenance_resident import wait_for


COMMAND = "bili-p2-reconcile-tick"
GATE = "VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI"
SCHEMA = """
CREATE FUNCTION seed(label text, p2 text, sync text DEFAULT NULL,
                     age interval DEFAULT interval '31 minutes', finish int DEFAULT 0)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    t uuid := gen_random_uuid(); p uuid := gen_random_uuid(); d uuid := gen_random_uuid();
    w uuid := gen_random_uuid(); x uuid := gen_random_uuid();
    src text := label||'/subtitle.srt'; video text := label||'/dub.mp4';
BEGIN
    INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
    VALUES(t,'local','own','published','rust');
    INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
    VALUES(w,t,1,'succeeded','publish','{}'),(x,t,2,'succeeded','dubbing','{}');
    INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result,available_at)
    VALUES(p,w,t,'publish',1,label,'succeeded','{"parts":1,"aid":10}',now()),
          (d,x,t,'dubbing',2,label||':dub','succeeded','{}',now());
    INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid,response_json,meta_json)
    VALUES(p,t,'bilibili','published','10','BVfixture','{"parts":1}','{}');
    UPDATE operation_inbox SET dubbing_source_video_key='raw',dubbing_source_srt_key=src,
      dubbing_output_video_key=video,dubbing_model_job_id=gen_random_uuid(),dubbing_model_status='succeeded',
      dubbing_run_created_at=now() WHERE id=d;
    UPDATE operation_inbox SET p2_dubbing_job_id=d,p2_aid=10,p2_output_video_key=video,p2_title='fixture',
      p2_state=p2,p2_attempt=9,p2_uploaded_filename='private-file',p2_uploaded_cid=42,
      p2_last_error='prior',p2_operator_evidence='operator',p2_claimed_at=now()-age,
      p2_finished_at=now()+finish*interval '1 second',p2_created_at=now()-interval '1 day',
      bili_sync_source_key=src,bili_sync_aid=10,bili_sync_bvid='BVfixture',bili_sync_parts=1,
      bili_sync_submitted='{"41:en:checksum":true}',bili_sync_attempts=7,bili_sync_state=sync,
      bili_sync_inflight_cid=41,bili_sync_inflight_lan='en',bili_sync_inflight_checksum='checksum',
      bili_sync_lease_token=gen_random_uuid(),bili_sync_lease_until=now(),bili_sync_last_error='prior',
      updated_at=now()-interval '1 day' WHERE id=p;
    INSERT INTO storage_objects(storage_key,size_bytes,state,retain_until)
    VALUES(src,1,'live',now()),(video,1,'live',now()),(label||'/segments.json',1,'live',now());
    INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),t,'segments_json',label||'/segments.json');
    INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES(video,'native_bilibili_p2',p,'video');
END $$;
CREATE VIEW ops AS SELECT operation_key k, to_jsonb(i) body FROM operation_inbox i;
CREATE VIEW refs AS SELECT * FROM storage_object_refs WHERE owner_type='bilibili_subtitle';
CREATE FUNCTION snapshot() RETURNS text LANGUAGE sql AS $$
    SELECT md5(jsonb_build_array((SELECT jsonb_agg(body ORDER BY k) FROM ops),
        (SELECT jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_id) FROM storage_object_refs r),
        (SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM publish_jobs j))::text);
$$;
"""


def race(db, tick, before, during, workers=1):
    """Let the CLI block on real row locks, then commit a competing change."""
    assert db.inspect() == db.container
    cmd = db.docker("exec", "-i", db.container, "psql", "-U", "postgres", "-Atq", "-v", "ON_ERROR_STOP=1")
    with subprocess.Popen(cmd, env=db.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as owner:
        owner.stdin.write(f"BEGIN; {before} \\g /dev/null\nSELECT 'locked';\n")
        owner.stdin.flush()
        assert owner.stdout.readline().strip() == "locked"
        with ThreadPoolExecutor(workers) as pool:
            jobs = [pool.submit(tick) for _ in range(workers)]
            try:
                end = time.monotonic() + 7
                while db.sql("SELECT count(*) FROM pg_stat_activity WHERE application_name='videoroll-c-backend' "
                             "AND wait_event_type='Lock'") != str(workers):
                    assert time.monotonic() < end, "worker did not block on fixture lock"
                    time.sleep(.05)
                owner.communicate(f"{during}; COMMIT;\n", timeout=5)
                assert owner.returncode == 0
            finally:
                if owner.poll() is None:
                    owner.communicate("ROLLBACK;\n", timeout=5)
            return sorted(job.result().stdout.strip() for job in jobs)


def exercise(db, binary, minimal):
    env = dict(db.env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(db.root / "no-storage"))

    def tick(*args, exe=binary, gate="true", rc=0, **extra):
        run = dict(env, **extra)
        if gate is not None:
            run[GATE] = gate
        p = subprocess.run([exe, COMMAND, *args], env=run, capture_output=True, text=True, timeout=18)
        assert p.returncode == rc, (p.stdout, p.stderr)
        assert all(secret not in p.stdout + p.stderr for secret in (db.token, db.password, "private-file"))
        return p

    sql = db.sql
    sql(SCHEMA + """
        SELECT seed('old','uploading'); SELECT seed('edit','submitting','unknown');
        SELECT seed('recent','uploading',NULL,interval '29 minutes');
        SELECT seed('null','submitting',NULL,NULL);
        SELECT seed(s,s) FROM unnest(ARRAY['queued','uploaded','unknown','failed','published']) s;
        INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,request_json,
            p2_dubbing_job_id,p2_aid,p2_output_video_key,p2_title,p2_state,p2_attempt,p2_created_at,p2_claimed_at)
        SELECT h,'historical','rust-historical-p2-append',task_id,'completed',jsonb_build_object('publish_job_id',h),
            p2_dubbing_job_id,11,'hist','fixture','submitting',32,now(),now()-interval '1 hour'
        FROM operation_inbox,gen_random_uuid() h WHERE operation_key='edit';
        CREATE TABLE original AS SELECT * FROM ops;
        CREATE TABLE original_jobs AS SELECT * FROM publish_jobs;
        CREATE TABLE original_refs AS SELECT * FROM storage_object_refs;
    """)
    before = sql("SELECT snapshot()")
    assert "backend libraries" in tick(exe=minimal, rc=2).stderr
    tick("extra", rc=2)
    tick(rc=2, VIDEOROLL_V2_INTERNAL_TOKEN="short")
    assert "DATABASE_URL is required" in tick(rc=2, DATABASE_URL="").stderr
    for value in (None, "false", "TRUE", "1"):
        # Configuration now requires a DSN. A disabled gate must still stop before connecting.
        assert GATE in tick(gate=value, rc=2, DATABASE_URL="postgresql:///missing?host=/nonexistent").stderr
    assert sql("SELECT snapshot()") == before
    assert "stale=3 reopened=0" in tick().stdout
    assert sql("""
        SELECT bool_and(CASE WHEN k IN ('old','edit','historical') THEN
          (o.body-ARRAY['p2_state','p2_last_error','updated_at'])=(b.body-ARRAY['p2_state','p2_last_error','updated_at'])
          AND o.body->>'p2_state'='unknown' AND o.body->>'updated_at'<>b.body->>'updated_at'
          AND o.body->>'p2_last_error'='P2 worker stopped during external side effect; manual verification required'
          ELSE o.body=b.body END) FROM ops o JOIN original b USING(k);
        SELECT NOT EXISTS(TABLE original_jobs EXCEPT TABLE publish_jobs)
           AND NOT EXISTS(TABLE original_refs EXCEPT TABLE storage_object_refs);
    """) == "t\nt"
    print("PASS CLI gates, historical/native stale transitions and retained original evidence", flush=True)

    sql("""
        SELECT seed('part'||i,'published',CASE i%3 WHEN 0 THEN 'submitted' WHEN 1 THEN 'retry' ELSE 'pending' END,
                    interval '1 day',i) FROM generate_series(1,31) i;
        DELETE FROM assets WHERE storage_key='part2/segments.json';
        UPDATE storage_objects SET state='deleting' WHERE storage_key='part3/segments.json';
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
            SELECT bili_sync_source_key,'bilibili_subtitle',id,'native_srt' FROM operation_inbox WHERE operation_key='part1';
        SELECT seed('sync-'||s,'published',s) FROM unnest(ARRAY['unknown','running','submitting','failed']) s;
        CREATE TABLE prior AS SELECT * FROM ops;
    """)
    assert "stale=0 reopened=30" in tick().stdout
    assert sql("SELECT bili_sync_parts FROM operation_inbox WHERE operation_key='part31'") == "1"
    assert "stale=0 reopened=1" in tick().stdout
    assert sql("""
        WITH mask AS (SELECT ARRAY['bili_sync_parts','bili_sync_state','bili_sync_attempts','bili_sync_next_attempt_at',
             'bili_sync_lease_token','bili_sync_lease_until','bili_sync_reference_deadline','updated_at'] cols)
        SELECT bool_and(CASE WHEN k LIKE 'part%' AND stage='publish' THEN (o.body-cols)=(b.body-cols)
          AND bili_sync_parts=2 AND bili_sync_state=CASE WHEN b.body->>'bili_sync_state'='retry' THEN 'retry' ELSE 'pending' END
          AND bili_sync_attempts=0 AND bili_sync_lease_until IS NULL AND bili_sync_lease_token IS NULL
          AND bili_sync_next_attempt_at=updated_at AND bili_sync_reference_deadline=updated_at+interval '7 days'
          ELSE o.body=b.body END) FROM ops o JOIN prior b USING(k) JOIN operation_inbox i ON i.operation_key=k,mask;
        SELECT count(*)=60 AND bool_and(role='native_srt' AND storage_key IN (bili_sync_source_key,operation_key||'/segments.json'))
          FROM refs JOIN operation_inbox ON id=owner_id;
    """) == "t\nt"
    before = sql("SELECT snapshot()")
    assert "stale=0 reopened=0" in tick().stdout and sql("SELECT snapshot()") == before
    print("PASS 30-row rollover, P1 proofs, track state, exact live pins and no replay", flush=True)

    sql("SELECT seed('race','uploading'); SELECT seed('double','submitting')")
    lock = "SELECT 1 FROM operation_inbox WHERE operation_key IN ('race','double') FOR UPDATE"
    change = "UPDATE operation_inbox SET p2_claimed_at=now() WHERE operation_key='race'"
    assert race(db, tick, lock, change, workers=2) == ["P2 reconciliation: stale=0 reopened=0",
                                                     "P2 reconciliation: stale=1 reopened=0"]
    assert sql("SELECT p2_state FROM operation_inbox WHERE operation_key='race'") == "uploading"
    sql("SELECT seed('gc','published','submitted'); SELECT seed('moved','published','submitted'); "
        "SELECT seed('dub','published','submitted'); SELECT seed('winner','published','submitted')")
    lock = "SELECT 1 FROM storage_objects WHERE storage_key LIKE '%/subtitle.srt' FOR UPDATE"
    change = """
        UPDATE storage_objects SET state='deleting' WHERE storage_key='gc/subtitle.srt';
        UPDATE operation_inbox SET p2_state='unknown' WHERE operation_key='moved';
        UPDATE operation_inbox SET dubbing_source_srt_key='changed' WHERE operation_key='dub:dub'
    """
    assert race(db, tick, lock, change, workers=2) == ["P2 reconciliation: stale=0 reopened=0",
                                                     "P2 reconciliation: stale=0 reopened=1"]
    assert sql("SELECT count(*) FROM refs WHERE storage_key LIKE 'winner/%'") == "2"
    assert sql("SELECT count(*) FROM refs") == "62"
    print("PASS concurrent ticks, claim renewal, GC, changed P2 and dubbing evidence", flush=True)

    sql("""
        SELECT seed('rollback','published','submitted'); SELECT seed('sweep','uploading');
        CREATE SEQUENCE faults;
        CREATE FUNCTION fault() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
            PERFORM nextval('faults'); RAISE EXCEPTION 'private-file'; END $$;
        CREATE TRIGGER pin_fault BEFORE INSERT ON storage_object_refs FOR EACH ROW
            WHEN (NEW.storage_key='rollback/segments.json') EXECUTE FUNCTION fault();
    """)
    failure = tick(rc=1)
    assert "deferred" in failure.stderr and "stale=1 reopened=0" in failure.stdout
    assert sql("SELECT count(*) FROM refs WHERE storage_key LIKE 'rollback/%'") == "0"
    sql("""
        DROP TRIGGER pin_fault ON storage_object_refs;
        CREATE FUNCTION disturb() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
            UPDATE operation_inbox SET result_json='{}' WHERE id=NEW.owner_id;
            RETURN NEW; END $$;
        CREATE TRIGGER disturb AFTER INSERT ON storage_object_refs FOR EACH ROW
            WHEN (NEW.storage_key='rollback/segments.json') EXECUTE FUNCTION disturb();
    """)
    before = sql("SELECT snapshot()")
    assert "deferred" in tick(rc=1).stderr and sql("SELECT snapshot()") == before
    sql("""
        DROP TRIGGER disturb ON storage_object_refs;
        SELECT seed('hold','uploading');
        CREATE CONSTRAINT TRIGGER commit_fault AFTER UPDATE ON operation_inbox DEFERRABLE INITIALLY DEFERRED
            FOR EACH ROW WHEN (NEW.operation_key='rollback') EXECUTE FUNCTION fault();
    """)
    before = sql("SELECT snapshot()")
    assert "subtitle extension unconfirmed" in tick(rc=1).stderr
    assert sql("SELECT snapshot()") == before and sql("SELECT last_value FROM faults") == "2"
    sql("""
        DROP TRIGGER commit_fault ON operation_inbox;
        CREATE CONSTRAINT TRIGGER commit_fault AFTER UPDATE ON operation_inbox DEFERRABLE INITIALLY DEFERRED
            FOR EACH ROW WHEN (NEW.operation_key='hold') EXECUTE FUNCTION fault();
    """)
    failure = tick(rc=1)
    assert "stale sweep unconfirmed" in failure.stderr and "confirmed reopened=1" in failure.stderr
    assert sql("SELECT p2_state FROM operation_inbox WHERE operation_key='hold'") == "uploading"
    assert sql("SELECT last_value FROM faults") == "3"
    assert not (db.root / "no-storage").exists()
    print("PASS atomic pin rollback, independent expiry, unconfirmed commit stops without replay", flush=True)

    # Keep the injected deferred COMMIT failure. The resident must exit
    # without trying the ambiguous write again, even on first startup.
    role = "bili-p2-reconcile-worker"
    for exe, gate in ((minimal, "true"), (binary, "1"), (binary, "TRUE"), (binary, "false")):
        assert subprocess.run([exe, role], env={**env, GATE: gate}, capture_output=True, timeout=4).returncode == 2
    enabled = {**env, GATE: "true"}
    failed = subprocess.run([binary, role], env=enabled, capture_output=True, text=True, timeout=6)
    assert failed.returncode == 1 and "unconfirmed" in failed.stderr
    assert sql("SELECT last_value FROM faults") == "4"
    sql("DROP TRIGGER commit_fault ON operation_inbox")
    log = db.root / "resident.log"
    start = time.monotonic()
    with log.open("wb") as stream, subprocess.Popen([binary, role], env=enabled,
            stdout=stream, stderr=stream) as process:
        try:
            wait_for(process, log, lambda: "stale=1 reopened=0" in log.read_text(), timeout=6)
            sql("SELECT seed('second-pass','published','submitted')")
            wait_for(process, log, lambda: "stale=0 reopened=1" in log.read_text(), timeout=21)
            assert 14.5 <= time.monotonic()-start < 22
            process.terminate()
            assert process.wait(timeout=3) == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    assert sql("SELECT count(*) FROM refs WHERE storage_key LIKE 'second-pass/%'") == "2"
    print("PASS resident fail-stop on COMMIT error, immediate and actual 15s passes, idle SIGTERM", flush=True)

    sql("""SELECT seed('drain','published','submitted',finish=>-20);
        SELECT seed('unstarted','published','submitted'); SELECT seed('no-sweep','uploading');
        CREATE FUNCTION drain_pass() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN PERFORM pg_sleep(2); RETURN NEW; END $$;
        CREATE CONSTRAINT TRIGGER drain_pass AFTER UPDATE ON operation_inbox DEFERRABLE INITIALLY DEFERRED
            FOR EACH ROW WHEN (NEW.operation_key='drain') EXECUTE FUNCTION drain_pass()""")
    with log.open("wb") as stream, subprocess.Popen([binary, role], env=enabled,
            stdout=stream, stderr=stream) as process:
        try:
            wait_for(process, log, lambda: sql("SELECT pid FROM pg_stat_activity WHERE application_name="
                     "'videoroll-c-backend' AND query='COMMIT' AND wait_event='PgSleep'"))
            process.send_signal(signal.SIGINT)
            assert process.wait(timeout=5) == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    assert sql("SELECT count(*) FROM refs WHERE storage_key LIKE 'drain/%'") == "2"
    assert sql("SELECT bili_sync_parts FROM operation_inbox WHERE operation_key='unstarted'") == "1"
    assert sql("SELECT p2_state FROM operation_inbox WHERE operation_key='no-sweep'") == "uploading"
    assert not (db.root / "no-storage").exists()
    print("PASS SIGINT drains current COMMIT only; next subtitle and stale sweep untouched", flush=True)

    sql("""INSERT INTO app_settings(key,value_json) VALUES('maintenance.scan.bili_p2','{"stamp":"invalid","id":"bad"}');
        SELECT seed('cursor-'||i,'published','submitted',finish=>-86400) FROM generate_series(1,31) i;
        CREATE TABLE scan_order AS SELECT id,p2_dubbing_job_id,row_number() OVER (ORDER BY id) AS n
            FROM operation_inbox WHERE operation_key LIKE 'cursor-%' AND stage='publish';
        UPDATE operation_inbox d SET dubbing_source_srt_key='mismatched'
            FROM scan_order s WHERE d.id=s.p2_dubbing_job_id AND n<=30""")
    assert "reopened=0" in tick().stdout
    sql("""UPDATE operation_inbox d SET dubbing_source_srt_key=p.bili_sync_source_key
            FROM scan_order s JOIN operation_inbox p USING(id) WHERE d.id=s.p2_dubbing_job_id AND s.n=1""")
    tick()
    assert sql("SELECT n FROM scan_order JOIN operation_inbox USING(id) WHERE bili_sync_parts=2") == "31"
    assert "reopened=1" in tick().stdout
    assert sql("SELECT count(*) FROM scan_order JOIN operation_inbox USING(id) WHERE bili_sync_parts=2") == "2"
    print("PASS P2 cursor advances over 30 mismatched assets, breaks ties and wraps", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--c", type=Path, required=True)
    parser.add_argument("--minimal", type=Path, required=True)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-p2-") as directory:
        root = Path(directory)
        env = {"PATH": PATH, "HOME": directory}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(root, env)
        try:
            fixture.init()
            exercise(fixture, args.c.resolve(strict=True), args.minimal.resolve(strict=True))
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
