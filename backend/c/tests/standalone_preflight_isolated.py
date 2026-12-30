#!/usr/bin/env python3
"""Standalone read-only admission; synthetic SQLx ledger on private PG18 only."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, ROOT, namespace_check
from outbox_audit_isolated import snapshot, lit


def exercise(f, c, minimal, rust):
    files = sorted((ROOT / "rust/migrations").glob("*.sql"))
    versions = [int(p.name.split("_")[0]) for p in files]
    assert f.sql("SHOW server_version_num").startswith("18")
    f.sql(f"CREATE ROLE preflight_reader LOGIN PASSWORD {lit(f.password)}")
    dsn = f.db.replace("//postgres:", "//preflight_reader:")
    assert dsn != f.db
    env = dict(f.env, VIDEOROLL_V2_INTERNAL_TOKEN=f.token, INTERNAL_API_SECRET=f.secret, DATABASE_URL=dsn,
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root), VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true",
               VIDEOROLL_V2_STANDALONE="true", TOKIO_WORKER_THREADS="2")

    def run(exe, *options, **changes):
        p = subprocess.run([exe, "standalone-preflight", *options], env={**env, **changes},
                           text=True, capture_output=True, timeout=15, cwd=f.root)
        for value in (f.token, f.secret, f.password):
            assert value not in p.stderr + p.stdout
        return p

    def compare(ready, startup=False, **changes):
        args = ["--startup"] if startup else []
        a, b = (run(exe, *args, **changes) for exe in (rust, c))
        for p in (a, b):
            assert p.returncode == int(not ready) and p.stdout, (p.args, p.returncode, p.stderr, p.stdout[:1500])
            assert json.loads(p.stdout)["ready"] is ready
        assert a.stdout == b.stdout and a.stderr == b.stderr, (a.stdout[:1600], b.stdout[:1600], a.stderr, b.stderr)
        return json.loads(b.stdout)

    for exe in (rust, c):
        for change in ({"VIDEOROLL_V2_STANDALONE": "1"}, {"VIDEOROLL_V2_NATIVE_OUTBOX_ONLY": "True"},
                       {"VIDEOROLL_V2_COMPAT_URL": "x"}, {"VIDEOROLL_V2_WORKER_GATEWAY": "x"},
                       {"VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH": "true"}, {"VIDEOROLL_V2_ENABLE_SAU_PUBLISH": "true"},
                       {"VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX": "true"}):
            p = run(exe, **change)
            assert p.returncode == 1 and not p.stdout
        assert run(exe, "--startup", "--startup").returncode == 2
    assert run(minimal).returncode == 2
    assert compare(False)["missing_migrations"] == versions
    f.sql("CREATE TABLE public._sqlx_migrations(version bigint PRIMARY KEY,success boolean,checksum bytea);"
          "GRANT SELECT ON public._sqlx_migrations TO preflight_reader")
    values = ",".join(f"({v},true,decode('{hashlib.sha384(p.read_bytes()).hexdigest()}','hex'))"
                      for p, v in zip(files, versions))
    f.sql(f"INSERT INTO public._sqlx_migrations VALUES {values};"
          f"UPDATE public._sqlx_migrations SET success=false WHERE version={versions[1]};"
          f"UPDATE public._sqlx_migrations SET checksum='bad' WHERE version={versions[-1]};"
          f"DELETE FROM public._sqlx_migrations WHERE version={versions[2]};"
          "INSERT INTO public._sqlx_migrations VALUES (17,true,'extra')")
    report = compare(False, True)
    assert report["missing_migrations"] == [versions[2]]
    assert report["invalid_migrations"] == [versions[1], versions[-1], 17]
    print(f"PASS exact config, {len(files)} migration versions and raw checksums, missing/failed/unknown", flush=True)
    f.sql(f"TRUNCATE public._sqlx_migrations; INSERT INTO public._sqlx_migrations VALUES {values};"
          "GRANT SELECT ON tasks,pipeline_runs,publish_batches,publish_jobs,operation_inbox,outbox_events,"
          "render_executions TO preflight_reader")
    before = snapshot(f)
    compare(True)
    compare(True, True)
    for secret in ("", "a" * 15, "　" + "a" * 15 + "　", "　VIDEOROLL-development-INTERNAL-secret "):
        assert not compare(False, INTERNAL_API_SECRET=secret)["internal_secret_configured"]
    for root in (".", str(f.root / "absent")):
        assert not compare(False, VIDEOROLL_V2_STORAGE_ROOT=root)["storage_directory_exists"]
    social = dict(VIDEOROLL_V2_SOCIAL_PUBLISHER_URL="http://127.0.0.1:18087", VIDEOROLL_V2_ENABLE_SAU_PUBLISH="true")
    native = dict(VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH="true", VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK="true")
    compare(False, **social)
    compare(True, **social, **native)
    assert snapshot(f) == before
    print("PASS empty cutover/startup, Unicode secret, storage and SAU config", flush=True)

    task, job, legacy, render, worker, direct = (str(uuid4()) for _ in range(6))
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES ('{task}','local','own','failed','rust');
        INSERT INTO publish_jobs(id,task_id,platform,operation_key,state)
        VALUES ('{job}','{task}','douyin','publish-job:{job}','submitting');
        INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status)
        VALUES (gen_random_uuid(),'publish.dispatch','publish_job','{job}','social_publisher.process_job',
            jsonb_build_object('args',jsonb_build_array('{job}'::text)),'publish-job:{job}','native_pending');
        INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json)
        VALUES (gen_random_uuid(),'publish-job:{job}','rust-sau-publish','pending',jsonb_build_object('job_id','{job}'::text))""")
    assert not compare(False)["native_sau_configured_if_required"]
    compare(True, **native)
    f.sql(f"""UPDATE publish_jobs SET state='unknown' WHERE id='{job}';
        INSERT INTO publish_jobs(id,task_id,platform,state,operation_key)
            VALUES('{direct}','{task}','bilibili','submitted','direct');
        INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,lease_owner)
            VALUES(gen_random_uuid(),'direct','python','processing','rust-v2');
        INSERT INTO pipeline_runs(id,task_id,workflow_name,state,engine,generation,current_stage,request_json)
            VALUES(gen_random_uuid(),'{task}','videoroll.rust.pipeline','running','rust-v2',1,'publish',
              jsonb_build_object('bilibili_direct_v1',jsonb_build_object('publish_job_id','{direct}'::text)))""")
    assert compare(False)["historical_blockers"]["uncertain_publications"] == 2
    compare(True, True)  # native quarantine allowed only at startup
    f.sql("UPDATE outbox_events SET status='failed'")
    compare(False, True)
    f.sql(f"""UPDATE outbox_events SET status='native_pending';
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
            VALUES('{legacy}','local','own','created','python');
        INSERT INTO pipeline_runs(id,task_id,workflow_name,state)
            VALUES(gen_random_uuid(),'{legacy}','fixture','running');
        INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,lease_until)
            VALUES(gen_random_uuid(),'old','python','completed',now());
        INSERT INTO render_jobs(id,task_id,status) VALUES('{render}','{legacy}','queued');
        INSERT INTO render_workers(id,worker_key,name,platform) VALUES('{worker}','fixture','fixture','fixture');
        INSERT INTO render_executions(id,render_job_id,worker_id,state,finished_at) VALUES
            (gen_random_uuid(),'{render}','{worker}','succeeded',NULL),
            (gen_random_uuid(),'{render}','{worker}','succeeded',now())""")
    before = snapshot(f)
    assert compare(False, True)["historical_blockers"] == dict(legacy_tasks=1, legacy_workflows=1,
        legacy_operations=1, legacy_render_executions=1, uncertain_publications=2)
    compare(False)
    print("PASS direct publish exemption, native SAU detection, quarantine and five historical counts", flush=True)
    f.sql("ALTER TABLE tasks ENABLE ROW LEVEL SECURITY")
    p = run(c)
    assert p.returncode == 1 and not p.stdout
    f.sql("""ALTER TABLE tasks DISABLE ROW LEVEL SECURITY; CREATE SCHEMA guard;
        CREATE VIEW guard.tasks AS SELECT * FROM public.tasks
        WHERE current_setting('transaction_read_only')='on' AND current_setting('transaction_isolation')='repeatable read';
        GRANT USAGE ON SCHEMA guard TO preflight_reader; GRANT SELECT ON guard.tasks TO preflight_reader;
        ALTER ROLE preflight_reader SET search_path=guard,public""")
    assert json.loads(run(c).stdout)["historical_blockers"]["legacy_tasks"] == 1
    assert snapshot(f) == before
    print("PASS SELECT-only reader, read-only repeatable read, hidden rows rejected, unchanged ledger", flush=True)


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("assertions required")
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("--c", "--minimal", "--rust"):
        parser.add_argument(name, required=True, type=Path)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    env = {"PATH": PATH, "LC_ALL": "C"}
    namespace_check(env, args.parent_netns)
    with tempfile.TemporaryDirectory(prefix="vr-preflight-") as root:
        env.update(HOME=root, TMPDIR=root)
        db = Fixture(Path(root), env)
        try:
            db.init()
            exercise(db, args.c.resolve(strict=True), args.minimal.resolve(strict=True), args.rust.resolve(strict=True))
        finally:
            db.close()
