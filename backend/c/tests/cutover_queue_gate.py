#!/usr/bin/env python3
"""Exercise queue ownership on a disposable PostgreSQL 18 delivery ledger."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/nonexistent/no-rust-needed")
import source_recovery_differential as fixture


def exercise(env):
    gate = fixture.ROOT / "backend/c/tools/cutover-queue-gate.py"
    batch_role = ("--batch-finished", "outbox-worker")
    cleanup_role = ("--cleanup", "publish-cleanup-worker")
    complete = batch_role + cleanup_role

    def check(ready, *roles, **flags):
        result = subprocess.run([sys.executable, str(gate), str(fixture.C), *roles],
                                env=env | flags, text=True, capture_output=True, timeout=35)
        body = json.loads(result.stdout)
        assert result.returncode == int(not ready) and body["ready"] is ready, (result, body)
        return body

    assert not check(False)["blockers"]  # Empty queues still require a plan for future producers.
    check(True, *complete)
    check(True, *complete, "--capabilities-only", DATABASE_URL="not-a-db")
    for flag in ("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY", "VIDEOROLL_V2_C_PUBLISH_CLEANUP"):
        disabled = {flag: "false", "DATABASE_URL": "not-a-db", "VIDEOROLL_C_ENABLE_WORKER_GROUP": "true"}
        check(False, *complete, "--capabilities-only", **disabled)
        for args in (("publish-cleanup-worker",), ("publish-cleanup-tick",),
                     ("worker-group", "publish-cleanup-worker")):
            rejected = subprocess.run([fixture.C, *args], env=env | disabled,
                                      text=True, capture_output=True, timeout=5)
            assert rejected.returncode == 2 and "requires" in rejected.stderr, rejected
    check(False, *batch_role, "--capabilities-only", DATABASE_URL="not-a-db")
    fixture.sql("""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES ('10000000-0000-0000-0000-000000000001','local','own','published','rust');
        INSERT INTO publish_batches(id,task_id,state,expected_targets,finished_at)
        VALUES ('20000000-0000-0000-0000-000000000001','10000000-0000-0000-0000-000000000001',
                'succeeded','[{"platform":"bilibili","key":"bilibili:default"}]',now()-interval '30 hours');
        INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,status,available_at,args_json)
        VALUES (gen_random_uuid(),'publish.cleanup','publish_batch','20000000-0000-0000-0000-000000000001',
                'rust.publish.cleanup','publish-cleanup:20000000-0000-0000-0000-000000000001','native_pending',now()+interval '1 day',
                '{"args":["10000000-0000-0000-0000-000000000001","20000000-0000-0000-0000-000000000001"]}'),
               (gen_random_uuid(),'workflow.publish.finished','publish_batch','20000000-0000-0000-0000-000000000001',
                'rust.publish.batch_finished','workflow-publish-finished:20000000-0000-0000-0000-000000000001:succeeded',
                'native_pending',now(),'{"args":["20000000-0000-0000-0000-000000000001","succeeded","10000000-0000-0000-0000-000000000001"]}');
    """)
    before = fixture.sql("SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM outbox_events e")
    result = subprocess.run([str(fixture.C), "standalone-preflight"], env=env,
                            text=True, capture_output=True, check=True, timeout=20)
    assert json.loads(result.stdout)["ready"] is True
    body = check(False, *batch_role)
    assert body["delivery_ledger_ready"] is True and len(body["blockers"]) == 1, body
    blocker = body["blockers"][0]
    assert (blocker["handler"], blocker["reason"], blocker["count"]) == (
        "rust.publish.cleanup", "no_declared_consumer", 1), body
    body = check(False, *complete, VIDEOROLL_V2_C_PUBLISH_CLEANUP="false")
    assert body["blockers"][0]["reason"] == "consumer_flags_disabled", body
    body = check(False, *cleanup_role)
    assert body["blockers"][0]["handler"] == "rust.publish.batch_finished", body
    check(False, *complete, VIDEOROLL_V2_C_OUTBOX_WORKER="false")
    check(True, *complete)
    check(True, "--batch-finished", "publish-batch-finished-worker", *cleanup_role,
          VIDEOROLL_V2_C_OUTBOX_WORKER="false")
    assert fixture.sql("SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM outbox_events e") == before
    fixture.sql("UPDATE outbox_events SET task_name='rust.unknown' WHERE task_name='rust.publish.batch_finished'")
    body = check(False, *complete)
    assert body["delivery_ledger_ready"] is False and body["blockers"][0]["handler"] == "rust.unknown", body
    assert body["blockers"][0]["eligibility"] == "UNSUPPORTED"
    fixture.sql("DELETE FROM outbox_events WHERE task_name='rust.unknown';"
                "UPDATE outbox_events SET available_at=now() WHERE task_name='rust.publish.cleanup'")
    subprocess.run([str(fixture.C), "publish-cleanup-tick"], env=env, check=True, timeout=20)
    assert fixture.sql("SELECT status FROM outbox_events") == "native_completed"
    assert fixture.sql("SELECT status||':'||(result_json->>'status') FROM operation_inbox") == "completed:scheduled"
    assert fixture.sql("SELECT cleanup_delivery_version FROM publish_batches") == "2"
    check(True, *complete)
    print("PASS PG18: green preflight and delivery ledger do not authorize Cleanup handoff; "
          "future backlog, role declarations, flags, unknown event, read-only check and C Cleanup receipt")


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("assertions required")
    try:
        db = fixture.initialize()
        assert 180000 <= int(fixture.sql("SHOW server_version_num")) < 190000
        files = sorted((fixture.ROOT / "rust/migrations").glob("*.sql"))
        entries = ",".join(f"({int(p.name.split('_', 1)[0])},true,"
                           f"decode('{hashlib.sha384(p.read_bytes()).hexdigest()}','hex'))" for p in files)
        fixture.sql("CREATE TABLE public._sqlx_migrations(version bigint PRIMARY KEY,success boolean,checksum bytea);"
                    "INSERT INTO public._sqlx_migrations VALUES " + entries)
        with tempfile.TemporaryDirectory(prefix="vr-cutover-queue-") as root:
            exercise(dict(fixture.env_for(Path(root), db), VIDEOROLL_V2_STANDALONE="true",
                          VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true", INTERNAL_API_SECRET=fixture.TOKEN,
                          VIDEOROLL_V2_C_OUTBOX_WORKER="true", VIDEOROLL_V2_C_PUBLISH_CLEANUP="true"))
    finally:
        if fixture.created:
            fixture.sh("docker", "rm", "-f", "-v", fixture.CONTAINER)
