#!/usr/bin/env python3
"""DB-only social reconciliation: real CLI, synthetic isolated PG18, no sidecar."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from worker_maintenance_resident import wait_for

TICK = "social-reconcile-tick"
WORKER = "social-reconcile-worker"
GATE = "VIDEOROLL_V2_ENABLE_SAU_PUBLISH"


def invoke(binary, env, *args, code=0):
    run = subprocess.run([binary, *args], env=env, capture_output=True, text=True, timeout=10)
    assert run.returncode == code, (args, run.returncode, run.stdout, run.stderr)
    assert "private-data" not in run.stdout + run.stderr
    return run.stdout + run.stderr


def seed(db, names):
    db.sql(f"""
        CREATE TEMP TABLE fresh AS SELECT name, gen_random_uuid() id, gen_random_uuid() task,
          gen_random_uuid() account, gen_random_uuid() job FROM ({names}) n(name);
        INSERT INTO cases SELECT * FROM fresh;
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
          SELECT task,'local','own','rendered','rust' FROM fresh;
        INSERT INTO publish_jobs(id,task_id,account_id,platform,state,external_id,response_json)
          SELECT job,task,account,'douyin','published','  id  ','{{"fixture":"private-data"}}' FROM fresh;
        INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,task_id,stage,generation,
          request_json,attempt_count,max_attempts,sau_platform,sau_account_id,sau_video_key,
          sau_fingerprint,sau_job_id,sau_external_url,updated_at)
          SELECT id,'v2:sau:intent:'||id,'accepted','rust-v2',task,'sau_publish',0,'{{}}',2,1,
            'douyin',account,'video','fingerprint',job,'old',now()-interval '1 hour' FROM fresh;
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
          SELECT k,'v2_sau_publish',id,k FROM fresh CROSS JOIN (VALUES('video'),('cover')) keys(k)
          UNION ALL SELECT 'video','other',id,'video' FROM fresh;
    """)


def status(db):
    return json.loads(db.sql("""SELECT jsonb_object_agg(name,jsonb_build_array(state,
        external_id,external_url,last_error,finished_at IS NOT NULL,
        (SELECT count(*) FROM storage_object_refs WHERE owner_type='v2_sau_publish' AND owner_id=i.id)))
        FROM vr2_social_publish_intents i JOIN cases USING(id)"""))


def snapshot(db, tables):
    return db.sql("SELECT " + ",".join(
        f"(SELECT md5(jsonb_agg(to_jsonb(t) ORDER BY to_jsonb(t))::text) FROM {table} t)"
        for table in tables))


def exercise(db, binary, minimal, env):
    db.sql("""CREATE TABLE cases(name text PRIMARY KEY,id uuid,task uuid,account uuid,job uuid);
        INSERT INTO storage_objects(storage_key,size_bytes,retain_until)
          VALUES ('video',1,now()),('cover',1,now());""")
    seed(db, """VALUES ('queued'),('stale'),('recent'),('missing-time'),('stale-proof'),('unknown'),
         ('unverified'),('string'),('blank'),('url'),('failed'),('submitted'),('unproven'),('published'),
         ('same'),('account'),('task'),('platform'),('job'),('terminal'),('large'),('invalid')""")
    db.sql("""
        UPDATE vr2_social_publish_intents i SET state='dispatching',
          dispatched_at=CASE WHEN name='recent' THEN now() WHEN name<>'missing-time' THEN now()-interval '121 seconds' END,
          sau_job_id=CASE WHEN name<>'stale' THEN job END FROM cases c WHERE i.id=c.id
          AND name IN ('recent','missing-time','stale','stale-proof');
        UPDATE vr2_social_publish_intents i SET state=CASE name WHEN 'queued' THEN 'queued'
          WHEN 'terminal' THEN 'submitted' ELSE 'unknown' END,last_error='earlier' FROM cases c
          WHERE i.id=c.id AND name IN ('queued','terminal','same','failed');
        UPDATE vr2_social_publish_intents SET sau_job_id=gen_random_uuid() WHERE id=(SELECT id FROM cases WHERE name='job');
        UPDATE vr2_social_publish_intents SET last_error='keep' WHERE id=(SELECT id FROM cases WHERE name='unknown');
        UPDATE vr2_social_publish_intents SET metadata='{"n":1e309}' WHERE id=(SELECT id FROM cases WHERE name='invalid');
        UPDATE publish_jobs j SET state=CASE WHEN name IN ('unknown','same') THEN 'unknown' WHEN name='failed' THEN 'failed'
          WHEN name IN ('submitted','url','string','unverified','unproven') THEN 'submitted' ELSE state END,
          external_id=CASE WHEN name IN ('blank','url','unverified') THEN E'\t　 '
          WHEN name NOT IN ('failed','string','unproven') THEN external_id END,
          external_url=CASE WHEN name='url' THEN ' url ' ELSE '' END,
          response_json=CASE WHEN name IN ('unverified','submitted','blank') THEN '{"runtime":"rust","receipt_verified":false}'::jsonb
          WHEN name='string' THEN '{"runtime":"rust","receipt_verified":"false"}'::jsonb
          WHEN name='large' THEN to_jsonb(repeat('x',262145)) ELSE response_json END,
          account_id=CASE WHEN name='account' THEN gen_random_uuid() ELSE account END,
          platform=CASE WHEN name='platform' THEN 'kuaishou' ELSE platform END,
          task_id=CASE WHEN name='task' THEN (SELECT task FROM cases WHERE name='job') ELSE task END
          FROM cases c WHERE j.id=c.job;
    """)
    immutable = ["tasks", "publish_jobs", "storage_objects"]
    all_tables = [*immutable, "operation_inbox", "storage_object_refs"]
    before = snapshot(db, all_tables)
    for mode in (WORKER, TICK):
        assert mode in invoke(binary, env, "--help")
        assert "backend libraries" in invoke(minimal, env, mode, code=2)
        assert "invalid arguments" in invoke(binary, env, mode, "extra", code=2)
        for gate in (None, "false", "TRUE", "1", "true "):
            disabled = env.copy()
            if gate is None:
                del disabled[GATE]
            else:
                disabled[GATE] = gate
            assert GATE in invoke(binary, disabled, mode, code=2)
    assert before == snapshot(db, all_tables)
    print("PASS minimal and full CLI gates, no writes", flush=True)
    untouched = snapshot(db, immutable)
    assert "stale=2 receipts=7" in invoke(binary, env, TICK)
    assert untouched == snapshot(db, immutable)
    rows = status(db)
    assert rows["stale"] == ["unknown", None, "old",
        "SAU handoff may have reached the browser worker; verify before retry", False, 2]
    assert rows["unknown"] == ["unknown", "  id  ", None, "keep", True, 2]
    assert rows["unverified"] == ["unknown", None, None,
        "SAU platform receipt not independently verified; check platform before retry", True, 2]
    for name in ("stale-proof", "published", "submitted"):
        assert rows[name] == ["submitted" if name == "submitted" else "published", "  id  ", None, None, True, 0]
    assert rows["url"] == ["submitted", None, " url ", None, True, 0]
    assert rows["failed"] == ["failed", None, None, None, True, 0]
    for name in ("string", "blank", "unproven", "account", "task", "platform", "job", "large", "invalid"):
        assert rows[name] == ["accepted", None, "old", None, False, 2], name
    for name, state in (("recent", "dispatching"), ("missing-time", "dispatching"), ("queued", "queued"),
                        ("same", "unknown"), ("terminal", "submitted")):
        assert rows[name][0] == state and rows[name][4:] == [False, 2]
    assert int(db.sql("SELECT count(*) FROM storage_object_refs WHERE owner_type='other'")) == len(rows)
    settled = snapshot(db, all_tables)
    assert "stale=0 receipts=0" in invoke(binary, env, TICK)
    assert settled == snapshot(db, all_tables)
    print("PASS stale, evidence, exact refs, immutable jobs, unknown retention and no replay", flush=True)
    db.sql("UPDATE publish_jobs SET state='published' WHERE id=(SELECT job FROM cases WHERE name='unknown')")
    assert "receipts=1" in invoke(binary, env, TICK)
    assert status(db)["unknown"] == ["published", "  id  ", None, None, True, 0]
    seed(db, "SELECT 'page'||n FROM generate_series(1,101) n")
    db.sql("UPDATE vr2_social_publish_intents SET updated_at=now()-interval '2 days' "
           "WHERE id IN (SELECT id FROM cases WHERE name LIKE 'page%')")
    assert "receipts=100" in invoke(binary, env, TICK)
    assert "receipts=1" in invoke(binary, env, TICK)
    print("PASS late proof and page rollover", flush=True)


def concurrent(db, binary, env):
    seed(db, "VALUES ('first'),('lost'),('retarget'),('locked'),('another')")
    db.sql("UPDATE vr2_social_publish_intents SET updated_at=now()-interval '5 days' "
           "WHERE id=(SELECT id FROM cases WHERE name='first')")
    log = db.root / "ticks.log"
    # Hold a ref, not the first intent or its job. Pause between UPDATE and
    # DELETE so evidence can change on other rows from the very same page.
    args = db.docker("exec", "-i", db.container, "psql", "-U", "postgres", "-Atq", "-v", "ON_ERROR_STOP=1")
    with log.open("wb") as stream, subprocess.Popen(args, stdin=subprocess.PIPE, env=db.env,
            stdout=stream, stderr=stream, text=True) as locker:
        locker.stdin.write("""SET application_name='fixture-lock'; BEGIN;
            SELECT 1 FROM publish_jobs WHERE id=(SELECT job FROM cases WHERE name='locked') FOR UPDATE;
            SELECT 1 FROM storage_object_refs WHERE owner_id=(SELECT id FROM cases WHERE name='first')
              AND owner_type='v2_sau_publish' FOR UPDATE;
            """)
        locker.stdin.flush()
        wait_for(locker, log, lambda: db.sql("SELECT 1 FROM pg_stat_activity WHERE application_name='fixture-lock' "
                                             "AND state='idle in transaction' AND query LIKE '%storage_object_refs%'"))
        with subprocess.Popen([binary, TICK], env=env, stdout=stream, stderr=stream) as tick:
            try:
                wait_for(tick, log, lambda: db.sql("SELECT 1 FROM pg_stat_activity WHERE "
                    "application_name='videoroll-c-backend' AND wait_event_type='Lock' AND query LIKE 'WITH locked%'"))
                assert status(db)["first"][0] == "accepted"
                assert not db.sql("SELECT 1 FROM publish_jobs WHERE id=(SELECT job FROM cases WHERE name='first') "
                                  "FOR NO KEY UPDATE SKIP LOCKED")
                db.sql("""UPDATE publish_jobs SET external_id=NULL WHERE id=(SELECT job FROM cases WHERE name='lost');
                    UPDATE vr2_social_publish_intents SET sau_job_id=gen_random_uuid()
                      WHERE id=(SELECT id FROM cases WHERE name='retarget');""")
                assert "receipts=1" in invoke(binary, env, TICK)  # another; first and locked are busy
                rows = status(db)
                assert rows["another"][0] == "published" and rows["locked"][0] == "accepted"
            finally:
                locker.communicate("ROLLBACK;\n", timeout=5)
                assert locker.returncode == 0, log.read_text()
            assert tick.wait(timeout=8) == 0, log.read_text()
    rows = status(db)
    assert "receipts=2" in log.read_text() and rows["first"][0] == rows["locked"][0] == "published"
    for name in ("lost", "retarget"):
        assert rows[name] == ["accepted", None, "old", None, False, 2]
    print("PASS competing ticks, held locks, post-scan evidence and identity rechecks", flush=True)


def resident(db, binary, env):
    seed(db, "VALUES ('rollback')")
    db.sql("""
        CREATE SEQUENCE attempts;
        CREATE FUNCTION reject_release() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
            PERFORM nextval('attempts'); RAISE EXCEPTION 'private-data'; END $$;
        CREATE TRIGGER refuse BEFORE DELETE ON storage_object_refs FOR EACH ROW EXECUTE FUNCTION reject_release();
    """)
    log = db.root / "resident.log"
    start = time.monotonic()
    with log.open("wb") as stream, subprocess.Popen([binary, WORKER], env=env, stdout=stream, stderr=stream) as process:
        try:
            wait_for(process, log, lambda: "social receipt reconciliation failed" in log.read_text(), timeout=6)
            assert status(db)["rollback"] == ["accepted", None, "old", None, False, 2]
            db.sql("DROP TRIGGER refuse ON storage_object_refs")
            wait_for(process, log, lambda: "receipts=1" in log.read_text(), timeout=22)
            assert time.monotonic() - start >= 14.5 and db.sql("SELECT last_value FROM attempts") == "1"
            assert status(db)["rollback"] == ["published", "  id  ", None, None, True, 0]
            assert "private-data" not in log.read_text()
            process.terminate()
            assert process.wait(timeout=3) == 0, log.read_text()
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    print("PASS atomic rollback, next 15s tick without immediate replay, SIGTERM", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--c", required=True, type=Path)
    parser.add_argument("--minimal", required=True, type=Path)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-social-") as directory:
        root = Path(directory)
        env = {"PATH": PATH, "HOME": str(root)}
        namespace_check(env, args.parent_netns)
        db = Fixture(root, env)
        try:
            db.init()
            env = dict(env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
                       VIDEOROLL_V2_STORAGE_ROOT=str(root), VIDEOROLL_V2_ENABLE_SAU_PUBLISH="true")
            binary = args.c.resolve(strict=True)
            exercise(db, binary, args.minimal.resolve(strict=True), env)
            concurrent(db, binary, env)
            resident(db, binary, env)
        finally:
            db.close()


if __name__ == "__main__":
    main()
