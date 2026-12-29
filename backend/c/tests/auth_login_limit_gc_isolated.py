#!/usr/bin/env python3
"""Validate bounded authentication bucket GC against private PG18."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import select
import subprocess
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from worker_maintenance_resident import wait_for


def exercise(db, binary, env, full_cadence):
    env = dict(env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(db.root))

    def tick(expect_success=True):
        result = subprocess.run([str(binary), "auth-login-limit-gc-tick"], env=env,
                                text=True, capture_output=True, timeout=10)
        if expect_success:
            assert result.returncode == 0, result.stderr
            return int(result.stdout.removeprefix("expired authentication buckets removed: "))
        assert result.returncode == 1 and "expired authentication buckets:" in result.stderr

    db.sql("""INSERT INTO auth_login_limits(source_key,failures,window_started,blocked_until) VALUES
        ('active-block',5,now()-interval '10 days',now()+interval '10 min'),
        ('recent-block-expiry',5,now()-interval '10 days',now()-interval '59 min'),
        ('recent-window-expiry',2,now()-interval '60 min 30 sec',NULL),
        ('expired-block',5,now()-interval '10 days',now()-interval '61 min');
        INSERT INTO auth_login_limits(source_key,window_started)
        SELECT 'old-'||lpad(i::text,4,'0'),now()-interval '2 hours'
          FROM generate_series(0,1001) AS i;""")
    lock = db.docker("exec", "-i", db.container, "psql", "-U", "postgres", "-Atq",
                     "-v", "ON_ERROR_STOP=1")
    with subprocess.Popen(lock, env=db.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as holder:
        try:
            holder.stdin.write("BEGIN; SELECT source_key FROM auth_login_limits "
                               "WHERE source_key='old-0000' FOR UPDATE;\n")
            holder.stdin.flush()
            assert select.select([holder.stdout], [], [], 5)[0], "lock not acquired"
            assert holder.stdout.readline().strip() == "old-0000"
            assert tick() == 1000
            assert db.sql("SELECT source_key FROM auth_login_limits ORDER BY source_key").splitlines() == [
                "active-block", "expired-block", "old-0000", "old-1001",
                "recent-block-expiry", "recent-window-expiry"]
            holder.stdin.write("ROLLBACK;\n")
            holder.stdin.close()
            assert holder.wait(timeout=5) == 0
        finally:
            if holder.poll() is None:
                holder.kill()
                holder.wait(timeout=5)
    with ThreadPoolExecutor(max_workers=2) as executor:
        assert sum(executor.map(lambda _: tick(), range(2))) == 3
    assert tick() == 0
    assert db.sql("SELECT source_key||':'||failures FROM auth_login_limits ORDER BY source_key").splitlines() == [
        "active-block:5", "recent-block-expiry:5", "recent-window-expiry:2"]
    print("PASS grace, active blocks, oldest-first 1000 limit, locked row skip and concurrency", flush=True)

    db.sql("""INSERT INTO auth_login_limits(source_key,window_started)
        VALUES ('rollback-a',now()-interval '2h'), ('rollback-b',now()-interval '2h');
        CREATE FUNCTION reject_bucket() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
            IF OLD.source_key = 'rollback-b' THEN RAISE EXCEPTION 'fixture'; END IF; RETURN OLD;
        END $$;
        CREATE TRIGGER reject_bucket BEFORE DELETE ON auth_login_limits
        FOR EACH ROW EXECUTE FUNCTION reject_bucket();""")
    tick(False)
    assert db.sql("SELECT count(*) FROM auth_login_limits WHERE source_key LIKE 'rollback-%'") == "2"
    db.sql("DROP TRIGGER reject_bucket ON auth_login_limits; UPDATE auth_login_limits "
           "SET window_started=now(), blocked_until=NULL WHERE source_key LIKE 'recent-%'")
    print("PASS failed statement rolls back the whole deletion page", flush=True)

    log = db.root / "auth-limit-gc.log"
    with log.open("wb") as stream, subprocess.Popen([str(binary), "auth-login-limit-gc"],
            env=env, stdout=stream, stderr=stream) as process:
        try:
            wait_for(process, log, lambda: "removed: 2" in log.read_text())
            assert db.sql("SELECT count(*) FROM auth_login_limits WHERE source_key LIKE 'rollback-%'") == "0"
            print("PASS resident removes an eligible page on start", flush=True)
            if full_cadence:
                start = time.monotonic()
                db.sql("INSERT INTO auth_login_limits(source_key,window_started) "
                       "VALUES ('next-tick',now()-interval '2h')")
                wait_for(process, log, lambda: "removed: 1" in log.read_text(), timeout=315)
                assert time.monotonic() - start >= 290, "cleanup ran before the 5 min tick"
                assert db.sql("SELECT count(*) FROM auth_login_limits WHERE source_key='next-tick'") == "0"
                print("PASS real five-minute periodic cleanup", flush=True)
            process.terminate()
            assert process.wait(timeout=3) == 0
            print("PASS resident termination", flush=True)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--c", type=Path, required=True)
    parser.add_argument("--parent-netns", required=True)
    parser.add_argument("--full-cadence", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-auth-gc-") as directory:
        root = Path(directory)
        env = {"PATH": PATH, "HOME": str(root)}
        namespace_check(env, args.parent_netns)
        fixture = Fixture(root, env)
        try:
            fixture.init()
            exercise(fixture, args.c.resolve(strict=True), env, args.full_cadence)
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
