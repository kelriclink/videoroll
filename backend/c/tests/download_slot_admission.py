#!/usr/bin/env python3
"""Only claim synthetic rows. No ordinary executor, downloader, or live database."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
from pathlib import Path
import select
import subprocess
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


@contextmanager
def held(f, statement):
    # Acquire a test lock before starting the competing process. Closing
    # stdin rolls back this still-open transaction even if an assertion fails.
    with subprocess.Popen(f.docker("exec", "-i", f.container, "psql", "-XAtq", "-U", "postgres",
                                   "-v", "ON_ERROR_STOP=1"), env=f.env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, bufsize=0) as p:
        try:
            p.stdin.write(f"BEGIN; {statement}; SELECT 'ready';\n".encode())
            assert select.select([p.stdout], [], [], 5)[0] and p.stdout.readline() == b"ready\n"
            yield
        finally:
            p.stdin.close()
            assert p.wait(timeout=6) == 0


def exercise(f, driver):
    sql = f.sql
    assert sql("SHOW server_version_num").startswith("18")
    env = dict(f.env, PGOPTIONS="-c default_transaction_isolation=repeatable\\ read")
    # A trigger sees the actual session and the transaction settings of each
    # successful claim, not just the fixture connection.
    sql("""CREATE FUNCTION verify_admission() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN
          IF current_setting('default_transaction_isolation') <> 'repeatable read' OR
             current_setting('transaction_isolation') <> 'read committed' OR
             current_setting('row_security') <> 'off' OR
             current_setting('statement_timeout') NOT IN ('5s','900ms') OR
             NOT EXISTS (SELECT 1 FROM pg_locks WHERE pid=pg_backend_pid() AND granted
                 AND relation='app_settings'::regclass AND mode='ShareLock') THEN
            RAISE EXCEPTION 'missing admission fence';
          END IF;
          RETURN NEW;
        END $$;
        CREATE TRIGGER verify_admission BEFORE INSERT ON workflow_events
            FOR EACH ROW WHEN (NEW.kind='job.claimed') EXECUTE FUNCTION verify_admission();
        INSERT INTO operation_inbox(id,operation_key,status,lease_until)
            VALUES(gen_random_uuid(),'youtube-download:live','processing',now()+interval '1 day'),
                  (gen_random_uuid(),'youtube-download:expired','processing',now()-interval '1 day'),
                  (gen_random_uuid(),'youtube-download:other','pending',now()+interval '1 day');
        DO $$ DECLARE t uuid; w uuid; BEGIN FOR i IN 1..48 LOOP
          t=gen_random_uuid(); w=gen_random_uuid();
          INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
            VALUES(t,'local','own','created','rust',100-i);
          INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
            VALUES(w,t,3,'running','download','{}');
          INSERT INTO operation_inbox(id,operation_key,status,workflow_id,task_id,stage,generation,
                                      max_attempts,runtime_engine)
            VALUES(gen_random_uuid(),'vr2:'||w||':download:3','pending',w,t,'download',3,3,'rust-v2');
        END LOOP; END $$""")

    def command(db=None):
        return [driver, "claim-ordinary-next", db or f.db, "180"]

    def claim(*, db=None, fail=False, short=False):
        settings = dict(env)
        if short:
            settings["PGOPTIONS"] += " -c statement_timeout=900"
        p = subprocess.run(command(db), env=settings, cwd=f.root, timeout=8, capture_output=True, text=True)
        if fail:
            assert p.returncode == 1 and not p.stdout, (p.returncode, p.stdout)
            return None
        assert p.returncode == 0, p.stderr
        return json.loads(p.stdout)

    def quota(value):
        data = json.dumps({"max_concurrent": value})
        sql(f"INSERT INTO app_settings(key,value_json) VALUES ('workflow.youtube_download_concurrency','{data}') "
            "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")

    def snapshot():
        return sql("""SELECT md5(jsonb_build_array(
            (SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j),
            (SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM workflow_events e))::text)""")

    idle = {"claimed": False}
    before = snapshot()
    for query in ("INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{\"paused\":true}')",
                  "DO $$ BEGIN PERFORM pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim')); END $$"):
        with held(f, query):
            start = time.monotonic()
            assert claim() == idle and time.monotonic() - start < 2
    sql("""INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{"paused":true}')""")
    assert claim() == idle
    sql("DELETE FROM app_settings")
    for value in (1, 0, -1, "-9223372036854775808", "+" + "0" * 5000 + "1"):
        quota(value)
        assert claim() == idle, value
    quota(3)
    with held(f, "UPDATE app_settings SET value_json='{\"max_concurrent\":1}'"):
        assert claim() == idle
    assert snapshot() == before
    print("PASS absent and existing setting races, shared lock contention, pause, lower clamp and long digits", flush=True)

    sql(f"CREATE ROLE slot_reader LOGIN PASSWORD '{f.password}'; "
        "GRANT SELECT,INSERT,UPDATE ON ALL TABLES IN SCHEMA public TO slot_reader")
    restricted = f.db.replace("//postgres:", "//slot_reader:")
    assert restricted != f.db
    for table in ("app_settings", "operation_inbox", "tasks"):
        sql(f"ALTER TABLE {table} ENABLE ROW LEVEL SECURITY")
        claim(db=restricted, fail=True)
        sql(f"ALTER TABLE {table} DISABLE ROW LEVEL SECURITY")
    sql("""CREATE FUNCTION suppress_claim() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RETURN NULL; END $$;
        CREATE TRIGGER skip_claim BEFORE INSERT ON workflow_events
            FOR EACH ROW EXECUTE FUNCTION suppress_claim()""")
    claim(fail=True)
    sql("DROP TRIGGER skip_claim ON workflow_events")
    assert snapshot() == before
    print("PASS incomplete settings, legacy leases or owner visibility and missing event roll back", flush=True)

    sql("DELETE FROM app_settings")
    first = claim(short=True)
    assert first["claimed"] and first["attempts"] == 1
    assert claim() == idle  # default two slots: live legacy plus one native
    for value in (" 16", "\t9", "4 ", "3.0", 4.5, True, None, "9223372036854775808", 2**63):
        quota(value)
        assert claim() == idle, value
    quota("+" + "0" * 100 + "3")
    second = claim()
    assert second["claimed"] and second["job_id"] != first["job_id"] and claim() == idle
    sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 day' WHERE id='{first['job_id']}'")
    renewed = claim()
    assert renewed["job_id"] == first["job_id"] and renewed["attempts"] == 2
    assert renewed["lease_token"] != first["lease_token"] and claim() == idle
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{first['job_id']}' "
               "AND details->>'previous_state'='running' AND details->>'previous_lease_until' IS NOT NULL") == "1"
    print("PASS malformed limits, shared native/legacy quota, shorter timeout and expired lease replacement", flush=True)

    def fill(quota_value, free):
        quota(quota_value)
        with ThreadPoolExecutor(max_workers=12) as executor:
            results = list(executor.map(lambda _: claim(), range(32)))
        wins = [r["job_id"] for r in results if r["claimed"]]
        # Advisory try-lock contention may legitimately skip a cycle.
        assert len(wins) <= free
        for _ in range(free - len(wins)):
            wins.append(claim()["job_id"])
        assert len(set(wins)) == free and claim() == idle
        return wins

    a = fill(5, 2)
    b = fill(99, 11)
    assert not set(a).intersection(b)
    assert sql("""SELECT count(*) FROM vr2_jobs j JOIN workflow_events e ON e.job_id=j.id
               WHERE j.operation_key='vr2:'||j.workflow_id||':download:3' AND j.state='running'
                 AND e.kind='job.claimed' AND e.details->>'lease_token'=j.lease_token::text""") == "15"
    before = snapshot()
    quota(1)
    assert claim() == idle and snapshot() == before  # no preemption
    print("PASS 64 competing polls, dynamic capacity, upper clamp, exact operation keys and receipts", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--driver", type=Path, required=True)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-slots-") as tmp:
        env = {"PATH": PATH, "HOME": tmp}
        namespace_check(env, args.parent_netns)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            exercise(f, args.driver.resolve(strict=True))
        finally:
            f.close()


if __name__ == "__main__":
    main()
