#!/usr/bin/env python3
"""Compare standalone admission using only a disposable local database."""
import hashlib
import json
import subprocess
import tempfile
from pathlib import Path

import source_recovery_differential as fixture


def report(binary, env, startup):
    argv = [str(binary), "standalone-preflight"]
    if startup:
        argv.append("--startup")
    result = subprocess.run(argv, env=env, capture_output=True, text=True, timeout=20)
    try:
        body = json.loads(result.stdout)
    except ValueError as exc:
        raise AssertionError((argv, result.returncode, result.stdout, result.stderr)) from exc
    assert result.returncode == (0 if body["ready"] else 1), (argv, result, body)
    return body


def snapshot():
    return fixture.sql("SELECT md5(jsonb_build_array("
        "(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),"
        "(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM outbox_events e),"
        "(SELECT jsonb_agg(to_jsonb(i) ORDER BY id) FROM operation_inbox i),"
        "(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM publish_jobs j)"
        ")::text)")


def main():
    assert __debug__
    db = fixture.initialize()
    calls = 0
    with tempfile.TemporaryDirectory(prefix="videoroll-preflight-") as tmp:
        env = fixture.env_for(Path(tmp), db)
        env.update(VIDEOROLL_V2_STANDALONE="true", VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true",
                   INTERNAL_API_SECRET=fixture.TOKEN)

        def check(name, ready=False, startup=False, override=None):
            nonlocal calls
            before = snapshot()
            config = env | (override or {})
            reference = report(fixture.RUST, config, startup) if fixture.RUST.is_file() else None
            native = report(fixture.C, config, startup)
            for group in native['outbox']['groups']:
                assert group.pop('eligibility') in {'COMPLETED','CONSUMABLE','DEFERRED','UNSUPPORTED','RECONCILE_REQUIRED'}
            if reference is not None:
                assert reference == native, (name, reference, native)
            assert native["ready"] is ready, (name, native)
            assert snapshot() == before, (name, "preflight changed data")
            calls += 1
            return native

        migrations = sorted((fixture.ROOT / "migrations/sql").glob("*.sql"))
        versions = [int(file.name.split("_", 1)[0]) for file in migrations]
        assert check("no migration ledger")["missing_migrations"] == versions
        fixture.sql("CREATE TABLE _sqlx_migrations(version bigint PRIMARY KEY, success boolean, checksum bytea)")
        values = [f"({v},true,decode('{hashlib.sha384(file.read_bytes()).hexdigest()}','hex'))"
                  for v, file in zip(versions, migrations)]
        fixture.sql("INSERT INTO _sqlx_migrations VALUES " + ",".join(values[:-1]))
        assert check("missing migration")["missing_migrations"] == versions[-1:]
        fixture.sql("INSERT INTO _sqlx_migrations VALUES " + values[-1])
        fixture.sql(f"UPDATE _sqlx_migrations SET success=false WHERE version={versions[0]};"
                    f"UPDATE _sqlx_migrations SET checksum=''::bytea WHERE version={versions[1]};"
                    "INSERT INTO _sqlx_migrations VALUES (99999999999999,true,''::bytea)")
        assert check("invalid migrations")["invalid_migrations"] == versions[:2] + [99999999999999]
        fixture.sql(f"DELETE FROM _sqlx_migrations WHERE version IN ({versions[0]},{versions[1]},99999999999999);"
                    "INSERT INTO _sqlx_migrations VALUES " + ",".join(values[:2]))
        check("complete migrations", True)
        check("complete migrations at startup", True, startup=True)
        check("development secret", override={"INTERNAL_API_SECRET": "videoroll-development-internal-secret"})
        check("missing storage", override={"VIDEOROLL_V2_STORAGE_ROOT": str(Path(tmp) / "absent")})

        legacy = "10000000-0000-0000-0000-000000000001"
        fixture.sql("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) "
                    f"VALUES('{legacy}','local','own','downloaded','python')")
        assert check("legacy task")["historical_blockers"]["legacy_tasks"] == 1
        fixture.sql(f"UPDATE tasks SET runtime_owner='rust' WHERE id='{legacy}'")

        fixture.sql("INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,status) VALUES "
                    "(gen_random_uuid(),'fixture','task','1','subtitle_service.cleanup_task','legacy-ack','dispatched'),"
                    "(gen_random_uuid(),'fixture','task','2','subtitle_service.cleanup_task','legacy-queued','pending'),"
                    "(gen_random_uuid(),'fixture','task','3','rust.render.dubbing_failed','native-ack','native_completed'),"
                    "(gen_random_uuid(),'fixture','task','4','rust.render.dubbing_failed','native-unresolved','native_pending');"
                    "INSERT INTO operation_inbox(id,operation_key,runtime_engine,status) VALUES "
                    "(gen_random_uuid(),'legacy-ack','python','completed'),"
                    "(gen_random_uuid(),'native-ack','rust-render-events','completed')")
        groups = check("legacy and native deliveries")["outbox"]["groups"]
        assert {g["disposition"] for g in groups} == {
            "legacy_acknowledged", "legacy_unattempted", "native_acknowledged", "requires_reconciliation"}
        check("legacy backlog blocks startup", startup=True)
        fixture.sql("DELETE FROM outbox_events WHERE operation_key='legacy-queued'")
        check("native backlog allowed at startup", True, startup=True)
        check("native unresolved blocks cutover")
        fixture.sql("DELETE FROM outbox_events WHERE operation_key='native-unresolved'")

        job = "20000000-0000-0000-0000-000000000001"
        batch = "30000000-0000-0000-0000-000000000001"
        operation = "publish-job:" + job
        fixture.sql(f"INSERT INTO publish_jobs(id,task_id,platform,state,operation_key) VALUES"
                    f"('{job}','{legacy}','douyin','submitting','{operation}');"
                    f"INSERT INTO publish_batches(id,task_id) VALUES('{batch}','{legacy}');"
                    "INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,status,args_json) VALUES "
                    f"(gen_random_uuid(),'publish.dispatch','publish_job','{job}','social_publisher.process_job','{operation}',"
                    f"'native_pending',jsonb_build_object('args',jsonb_build_array('{job}'))),"
                    f"(gen_random_uuid(),'publish.cleanup','publish_batch','{batch}','rust.publish.cleanup','publish-cleanup:{batch}',"
                    f"'native_pending',jsonb_build_object('args',jsonb_build_array('{legacy}','{batch}')));"
                    "INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) VALUES "
                    f"(gen_random_uuid(),'{operation}','rust-sau-publish','pending',jsonb_build_object('job_id','{job}'))")
        groups = check("queued native SAU requires features")["outbox"]["groups"]
        assert {"native_batch_queue", "native_sau_queue"} <= {g["disposition"] for g in groups}
        env.update(VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH="true", VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK="true")
        check("queued SAU enabled", True)
        fixture.sql(f"UPDATE publish_jobs SET state='unknown',finished_at=now() WHERE id='{job}'")
        assert check("uncertain publication")["historical_blockers"]["uncertain_publications"] == 1
        check("uncertain publication allowed at startup", True, startup=True)
        fixture.sql(f"UPDATE outbox_events SET args_json='{{}}' WHERE operation_key='{operation}'")
        check("malformed native delivery")
        print(f"standalone preflight: {calls} Rust/C comparisons passed")


if __name__ == "__main__":
    try:
        main()
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER], check=True, stdout=subprocess.DEVNULL)
