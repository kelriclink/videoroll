#!/usr/bin/env python3
"""No ambient DB or Docker context. All rows synthetic; no filesystem GC."""
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import time
from uuid import uuid4

ROOT = Path(__file__).resolve().parents[3]
IMAGE = "pgvector/pgvector:pg18"
DOCKER = ["docker", "--host", "unix:///var/run/docker.sock"]
ENV = {"PATH": os.defpath, "LC_ALL": "C"}


def run(argv, **kwargs):
    return subprocess.run(argv, env=kwargs.pop("env", ENV), cwd=ROOT, timeout=25,
                          check=kwargs.pop("check", True), capture_output=True, text=True, **kwargs)


def main(root):
    prefix = "backend/c/tests/recovery_ownership_native_cleanup"
    binary = root / "fixture"
    pq = shlex.split(run(["pkg-config", "--cflags", "--libs", "libpq"]).stdout)
    run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread",
         "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-Ibackend/c/include",
         prefix + ".c", prefix + "_driver.c", "backend/c/src/app/error.c",
         "backend/c/src/infra/db/postgres.c", *pq, "-o", str(binary)])
    sock = root / "socket"
    sock.mkdir(mode=0o777)
    sock.chmod(0o777)  # outer directory is private to the test user
    container = run([*DOCKER, "run", "-d", "--pull=never", "--network", "none",
                     "--mount", f"type=bind,src={sock},dst=/var/run/postgresql",
                     "-e", f"POSTGRES_PASSWORD={uuid4().hex}", "-e",
                     "POSTGRES_DB=vr_cleanup_fixture", IMAGE,
                     "-c", "listen_addresses=", "-c", "unix_socket_directories=/var/run/postgresql"]).stdout.strip()
    assert len(container) == 64 and all(c in "0123456789abcdef" for c in container)
    psql = [*DOCKER, "exec", "-i", container, "psql", "-X", "-h", "/var/run/postgresql", "-U",
            "postgres", "-d", "vr_cleanup_fixture", "-Atq", "-v", "ON_ERROR_STOP=1"]
    try:
        def sql(query):
            result = run(psql, input=query, check=False)
            if result.returncode:
                raise AssertionError(result.stderr)
            return result.stdout.strip()

        end = time.monotonic() + 25
        while True:
            ready = run(psql, input="SELECT 1;", check=False)
            try:
                final_postmaster = (sock / ".s.PGSQL.5432.lock").read_text().startswith("1\n")
            except FileNotFoundError:
                final_postmaster = False
            if ready.returncode == 0 and final_postmaster:
                break
            if time.monotonic() > end:
                logs = run([*DOCKER, "logs", container], check=False)
                raise AssertionError((ready.stderr, logs.stdout, logs.stderr))
            time.sleep(0.15)
        migrations = [ROOT / "backend/c/tests/bootstrap_legacy_for_integration.sql",
                      *sorted((ROOT / "migrations/sql").glob("*.sql"))]
        for migration in migrations:
            try:
                sql(migration.read_text())
            except AssertionError as exc:
                raise AssertionError(migration.name, str(exc)) from exc
        sql("INSERT INTO app_settings(key,value_json) VALUES ('storage.retention','{\"asset_ttl_days\":1}') "
            "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json;")

        env = dict(ENV, PGHOST=str(sock))
        def call(item, expected, generation="1", cancel="live"):
            proc = run([str(binary), *item[:4], generation, cancel], env=env, check=False)
            assert (proc.returncode, proc.stdout.strip()) == (int(expected in (0, 3)), str(expected)), proc

        def seed():
            t,w,j,k,p = (str(uuid4()) for _ in range(5))
            sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)"
                f" VALUES('{t}','youtube','authorized','published','rust',100);"
                f" INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
                f" VALUES('{w}','{t}',1,'running','cleanup','{{}}');"
                " INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,"
                " generation,attempt_count,max_attempts,lease_token,lease_until,runtime_engine,result_json)"
                f" VALUES('{j}','fixture:{j}','running','{{}}','{w}','{t}','cleanup',1,1,3,'{k}',"
                f" now()+interval '5 minutes','rust-v2',NULL),('{p}','fixture:{p}','succeeded','{{}}','{w}','{t}',"
                " 'publish',1,1,3,NULL,NULL,'rust-v2','{\"confirmed\":true,\"bvid\":\"BVsynthetic\"}');"
                f" INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES(gen_random_uuid(),'{w}','{j}',"
                f" 'job.claimed',jsonb_build_object('stage','cleanup','attempts',1,'lease_token','{k}'::text));")
            return t,w,j,k,p

        def asset(item, suffix, *, protection=None):
            t,w,*_ = item
            content = f"synthetic media {suffix}".encode()
            digest = hashlib.sha256(content).hexdigest()
            aid = uuid4()
            key = f"work/{t}/audio_{digest[:16]}_{suffix:012x}.wav"
            kind = "video_final" if protection == "final" else "audio_wav"
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)"
                f" VALUES('{aid}','{t}','{kind}','{key}','{digest}',{len(content)});"
                " INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,retain_until,manual_hold_until)"
                f" VALUES('{key}','{digest}',{len(content)},now()-interval '1 hour',"
                f" {"now()+interval '1 day'" if protection == "hold" else "NULL"});"
                " INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
                f" VALUES('{key}','workflow','{w}','audio_wav');")
            if protection == "shared":
                sql(f"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
                    f" VALUES('{key}','task','{t}','audio_wav');")
            return key

        def refs(key):
            return int(sql(f"SELECT count(*) FROM storage_object_refs WHERE storage_key='{key}';"))

        def state(item):
            return sql(f"SELECT state FROM vr2_jobs WHERE id='{item[2]}';")

        item = seed()
        key = asset(item,1)
        protected = [asset(item,2,protection="shared"), asset(item,3,protection="hold"),
                     asset(item,4,protection="final")]
        call(item,0,generation="2")
        call(item,0,cancel="cancelled")
        call((*item[:3],str(uuid4()),item[4]),0)
        assert refs(key) == 1 and state(item) == "running"
        call(item,1)
        assert refs(key) == 0 and [refs(k) for k in protected] == [2,1,1]
        assert state(item) == "succeeded"
        assert sql(f"SELECT retain_until>now()+interval '23 hours' FROM storage_objects WHERE storage_key='{key}';") == "t"
        assert sql(f"SELECT count(*) FROM assets WHERE storage_key='{key}';") == "1"
        call(item,2)
        call((*item[:3],str(uuid4()),item[4]),0)
        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{item[2]}';") == "4"

        for change in ("bad_receipt", "expired", "no_retention", "p2", "batch", "owner", "ambiguous_claim"):
            item = seed()
            key = asset(item,1)
            if change == "bad_receipt":
                sql(f"UPDATE vr2_jobs SET result='{{\"confirmed\":true,\"bvid\":null,\"external_id\":\"fallback\"}}'"
                    f" WHERE id='{item[4]}';")
            elif change == "expired":
                sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{item[2]}';")
            elif change == "no_retention":
                sql("UPDATE app_settings SET value_json='{\"asset_ttl_days\":0}' WHERE key='storage.retention';")
            elif change == "p2":
                sql(f"UPDATE vr2_workflows SET configuration='{{\"post_publish_p2\":\"unknown\"}}' WHERE id='{item[1]}';")
            elif change == "batch":
                sql(f"INSERT INTO publish_batches(id,task_id) VALUES (gen_random_uuid(),'{item[0]}');")
            elif change == "owner":
                sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{item[0]}';")
            else:
                sql("INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
                    " SELECT gen_random_uuid(),workflow_id,job_id,kind,"
                    " details||jsonb_build_object('lease_token',gen_random_uuid()) FROM workflow_events"
                    f" WHERE job_id='{item[2]}' AND kind='job.claimed';")
            call(item,0)
            assert refs(key) == 1 and state(item) == "running", change
            if change == "no_retention":
                sql("UPDATE app_settings SET value_json='{\"asset_ttl_days\":1}' WHERE key='storage.retention';")

        item = seed()
        key = asset(item,1)
        sql("CREATE FUNCTION fixture_abort() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN"
            " RAISE EXCEPTION 'synthetic failure after reference release'; END; $$;"
            " CREATE TRIGGER fixture_abort BEFORE INSERT ON workflow_events FOR EACH ROW"
            " WHEN (NEW.kind='storage.native_cleanup_fixture_scheduled') EXECUTE FUNCTION fixture_abort();")
        call(item,0)
        assert refs(key) == 1 and state(item) == "running"
        assert sql(f"SELECT retain_until<now() FROM storage_objects WHERE storage_key='{key}';") == "t"
        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{item[2]}';") == "1"
        sql("DROP TRIGGER fixture_abort ON workflow_events;")
        sql("CREATE CONSTRAINT TRIGGER fixture_abort AFTER INSERT ON workflow_events"
            " DEFERRABLE INITIALLY DEFERRED FOR EACH ROW"
            " WHEN (NEW.kind='storage.native_cleanup_fixture_scheduled') EXECUTE FUNCTION fixture_abort();")
        call(item,3)
        assert refs(key) == 1 and state(item) == "running"
        sql("DROP TRIGGER fixture_abort ON workflow_events;")
        call(item,1)
        assert refs(key) == 0

        item = seed()
        key = asset(item,1)
        lock = subprocess.Popen(psql, env=ENV, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        try:
            lock.stdin.write("BEGIN; LOCK TABLE storage_object_refs IN ROW EXCLUSIVE MODE; SELECT 1;\n")
            lock.stdin.flush()
            assert lock.stdout.readline().strip() == "1"
            call(item,0)
            assert refs(key) == 1 and state(item) == "running"
        finally:
            _,err = lock.communicate("ROLLBACK;\n",timeout=5)
            assert lock.returncode == 0, err
        call(item,1)
        print("PASS isolated PostgreSQL: confirmed release, protected assets, exact replay, guards, lock and rollback")
    finally:
        run([*DOCKER, "rm", "-f", "-v", container])


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="vr-nc-", dir="/tmp") as directory:
        main(Path(directory))
