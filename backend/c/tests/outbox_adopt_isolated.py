#!/usr/bin/env python3
"""Offline adoption and Rust differential. Only a fresh networkless PG18."""
import argparse
import json
import os
from pathlib import Path
import select
import subprocess
import tempfile
import time
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from outbox_audit_isolated import CATALOG, lit, snapshot

GATE = "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY"
ALL = ("--sau-ready", "--quiesced")


def seed(f):
    data = []
    accepted = {}

    def insert(table, **fields):
        data.append(f"INSERT INTO {table} ({','.join(fields)}) VALUES ({','.join(fields.values())})")

    def case(kind, valid=False, state="succeeded", owner="rust", workflow=None, license="own",
             task_state="published", platform="douyin", job_changes=None, event_changes=None,
             prior=False, inbox=False, duplicate=False, invalid_args=False, kwargs=None):
        task, obj, event, account = (str(uuid4()) for _ in range(4))
        insert("tasks", id=lit(task), status=lit(task_state), source_license=lit(license),
               runtime_owner=lit(owner), source_type=lit("local"))
        if workflow:
            insert("pipeline_runs", id="gen_random_uuid()", task_id=lit(task), workflow_name=lit("fixture"),
                   state=lit(workflow), engine=lit("hatchet"))
        if kind == "sau":
            handler, ev, objtype = CATALOG[2], "publish.dispatch", "publish_job"
            key, args = "publish-job:" + obj, [obj]
            fields = dict(id=lit(obj), task_id=lit(task), account_id=lit(account), platform=lit(platform),
                          operation_key=lit(key), state=lit("submitting"))
            if prior:
                insert("publish_jobs", **dict(fields, id="gen_random_uuid()", operation_key="NULL", state=lit("unknown")))
            insert("publish_jobs", **{**fields, **(job_changes or {})})
        else:
            insert("publish_batches", id=lit(obj), task_id=lit(task), state=lit(state))
            objtype = "publish_batch"
            if kind == "cleanup":
                handler, ev = CATALOG[4], "publish.cleanup"
                key, args = "publish-cleanup:" + obj, [task, obj]
            else:
                handler, ev = CATALOG[3], "workflow.publish.finished"
                key, args = f"workflow-publish-finished:{obj}:{state}", [obj, state, task]
        payload = dict(args=[] if invalid_args else args, queue="fixture")
        if kwargs is not None:
            payload["kwargs"] = kwargs
        fields = dict(id=lit(event), task_name=lit(handler), event_type=lit(ev), aggregate_type=lit(objtype),
                      aggregate_id=lit(obj), operation_key=lit(key), args_json=lit(json.dumps(payload)),
                      available_at="now()+interval '1 day'")
        insert("outbox_events", **{**fields, **(event_changes or {})})
        if valid:
            accepted[event] = (kind, key, obj)
        if duplicate:
            insert("outbox_events", **dict(fields, id="gen_random_uuid()", status=lit("failed")))
        if inbox:
            insert("operation_inbox", id="gen_random_uuid()", operation_key=lit(key),
                   runtime_engine=lit("python"), status=lit("completed"))

    case("cleanup", True, workflow="completed")
    for state in ("succeeded", "partial_failed", "failed"):
        case("batch_finished", True, state, kwargs={})
    for platform in ("douyin", "kuaishou", "xiaohongshu"):
        case("sau", True, platform=platform)
    case("batch_finished", state="active")
    case("cleanup", state="failed")
    for kind in ("batch_finished", "cleanup", "sau"):
        case(kind, owner="python")
        case(kind, workflow="running")
        case(kind, invalid_args=True)
        case(kind, kwargs={"extra": 1})
        case(kind, duplicate=True)
        case(kind, inbox=True)
        for k, v in dict(attempt_count="1", lease_owner=lit("old"), lease_until="now()", delivered_at="now()",
                         operation_key=lit(uuid4()), event_type=lit("other"), status=lit("failed")).items():
            case(kind, event_changes={k: v})
    case("sau", license="unknown")
    case("sau", task_state="canceled")
    case("sau", platform="bilibili")
    case("sau", prior=True)
    for k, v in dict(started_at="now()", finished_at="now()", upload_progress="10", upload_active="true",
                     response_json="'{}'", meta_json=lit(json.dumps({"retry_of_job_id": None})),
                     external_id=lit(""), external_url=lit("url"), state=lit("unknown"), account_id="NULL",
                     lease_owner=lit("legacy"), lease_until="now()", operation_key=lit(uuid4())).items():
        case("sau", job_changes={k: v})
    try:
        f.sql(";".join(data))
    except subprocess.CalledProcessError as exc:
        raise RuntimeError(exc.stderr) from None
    return accepted


def verify(f, binary, minimal, rust):
    env = dict(f.env, VIDEOROLL_V2_C_OUTBOX_ADOPT="true", DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root / "not-opened"), **{GATE: "true"})
    assert f.sql("SHOW server_version_num").startswith("18")
    valid = seed(f)
    initial = snapshot(f)
    f.sql("CREATE TABLE originals AS SELECT * FROM outbox_events")

    def restore():
        f.sql("""DELETE FROM operation_inbox WHERE runtime_engine='rust-sau-publish';
            UPDATE outbox_events e SET task_name=o.task_name,status=o.status,updated_at=o.updated_at
            FROM originals o WHERE o.id=e.id AND e.status<>o.status""")
        assert snapshot(f) == initial

    def run(*args, exe=binary, rc=0, **extra):
        p = subprocess.run([exe, "outbox-adopt", *args], env={**env, **extra}, capture_output=True,
                           text=True, timeout=10)
        assert f.password not in p.stderr and f.token not in p.stderr
        assert p.returncode == rc and (rc == 0 or not p.stdout), (rc, p.returncode, p.stdout, p.stderr)
        return p

    run(*ALL, rc=1, VIDEOROLL_V2_C_OUTBOX_ADOPT="TRUE")
    for exe in (binary, rust):
        run(rc=1, exe=exe)
        run("--sau-ready", rc=1, exe=exe)
        for gate in ("1", "TRUE", "false"):
            run(*ALL, exe=exe, rc=1, **{GATE: gate})
        run(*ALL, exe=exe, rc=1, VIDEOROLL_V2_COMPAT_WRITE="true")
        run(*ALL, exe=exe, rc=1, VIDEOROLL_V2_STANDALONE="true", VIDEOROLL_V2_WORKER_GATEWAY="x")
    run(*ALL, exe=minimal, rc=2)
    run(*ALL, rc=1, VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX="true")
    run(*ALL, "--quiesced", rc=2)
    run(*ALL, "--bad", rc=2)
    assert snapshot(f) == initial
    print("PASS exact native, quiescence, compatibility, standalone, CLI and minimal gates", flush=True)

    def verify_state(sau):
        events, inbox, *rest = json.loads(snapshot(f))
        expected, original_inbox, *prior = json.loads(initial)
        assert rest == prior
        for e, old in zip(events, expected, strict=True):
            if old["id"] in valid:
                kind, key, _ = valid[old["id"]]
                if kind != "sau" or sau:
                    assert e["operation_key"] == key
                    old.update(status="native_pending", updated_at=e["updated_at"])
                    if kind != "sau":
                        old["task_name"] = "rust.publish." + kind
            assert e == old, (e, old)
        assert [i for i in inbox if i["runtime_engine"] == "python"] == original_inbox
        fresh = [i for i in inbox if i["runtime_engine"] != "python"]
        assert len(fresh) == (3 if sau else 0)
        assert all(i["runtime_engine"] == "rust-sau-publish" and i["status"] == "pending" and
                   not i["attempt_count"] and not i["lease_owner"] and not i["result_json"] for i in fresh)
        if sau:
            assert {i["operation_key"]: i["request_json"] for i in fresh} == {
                key: {"job_id": obj} for kind, key, obj in valid.values() if kind == "sau"}

    for args in (("--quiesced",), ALL):
        ref = run(*args, exe=rust)
        verify_state(args == ALL)
        restore()
        out = run(*args)
        assert ref.stdout == out.stdout and not out.stderr
        verify_state(args == ALL)
        report = json.loads(out.stdout)
        assert report["adopted_batch_events"] == 4 and report["adopted_sau_events"] == (3 if args == ALL else 0)
        assert not report["audit"]["delivery_ledger_ready"]
        settled = snapshot(f)
        replay = json.loads(run(*args).stdout)
        assert replay == dict(report, adopted_batch_events=0, adopted_sau_events=0) and snapshot(f) == settled
        restore()
    print("PASS Rust/C exact reports, original keys, 4 batches, 3 SAU, blockers and replay", flush=True)

    with subprocess.Popen(f.docker("exec", "-i", f.container, "psql", "-U", "postgres", "-XAtq",
                                  "-v", "ON_ERROR_STOP=1"), env=f.env, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as locker:
        try:
            for table in ("tasks", "pipeline_runs", "publish_batches", "publish_jobs", "operation_inbox", "outbox_events"):
                locker.stdin.write(f"BEGIN; LOCK {table} IN ROW EXCLUSIVE MODE; SELECT 1;\n")
                locker.stdin.flush()
                assert select.select([locker.stdout], [], [], 5)[0] and locker.stdout.readline().strip() == "1"
                assert "rolled back" in run(*ALL, rc=1).stderr
                locker.stdin.write("ROLLBACK;\n")
        finally:
            locker.stdin.close()
            assert locker.wait(timeout=5) == 0
    assert snapshot(f) == initial
    f.sql("""CREATE FUNCTION interfere() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NULL; END $$;
             CREATE TRIGGER skip_row BEFORE INSERT ON operation_inbox FOR EACH ROW EXECUTE FUNCTION interfere()""")
    assert "rolled back" in run(*ALL, rc=1).stderr and snapshot(f) == initial
    f.sql("""DROP TRIGGER skip_row ON operation_inbox;
        CREATE OR REPLACE FUNCTION interfere() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RAISE EXCEPTION 'fixture'; END $$;
        CREATE CONSTRAINT TRIGGER rejected AFTER INSERT ON operation_inbox
        DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION interfere()""")
    assert "COMMIT unconfirmed" in run(*ALL, rc=1).stderr and snapshot(f) == initial
    print("PASS six NOWAIT conflicts, missing inbox and deferred COMMIT rollback", flush=True)

    f.sql("""CREATE OR REPLACE FUNCTION interfere() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN PERFORM pg_sleep(0.7); RETURN NEW; END $$""")
    with subprocess.Popen([binary, "outbox-adopt", *ALL], env=env, stdout=subprocess.PIPE) as p:
        try:
            end = time.monotonic() + 6
            while not f.sql("SELECT pid FROM pg_stat_activity WHERE application_name='videoroll-c-backend'"
                            " AND wait_event='PgSleep' AND query='COMMIT'"):
                assert time.monotonic() < end and p.poll() is None
                time.sleep(.05)
        finally:
            p.kill()
            p.wait(timeout=5)
    f.sql("DROP TRIGGER rejected ON operation_inbox")  # waits for server COMMIT
    verify_state(True)
    sealed = snapshot(f)
    assert json.loads(run(*ALL).stdout)["adopted_sau_events"] == 0 and snapshot(f) == sealed
    restore()
    with open("/dev/full", "wb") as full:
        p = subprocess.run([binary, "outbox-adopt", *ALL], env=env, text=True, stdout=full,
                           stderr=subprocess.PIPE, timeout=8)
        assert p.returncode == 1 and "committed (batch=4 sau=3); report failed" in p.stderr
    verify_state(True)
    restore()
    print("PASS server commits despite client loss, no replay, report failure after commit", flush=True)

    # RLS must not hide a live legacy pipeline or duplicate receipt from
    # the write transaction. PostgreSQL row_security=off errors, not bypasses.
    f.sql(f"""CREATE ROLE fixture_adopter LOGIN PASSWORD {lit(f.password)};
        GRANT SELECT,INSERT,UPDATE,DELETE ON tasks,pipeline_runs,publish_batches,publish_jobs,
            operation_inbox,outbox_events TO fixture_adopter;
        ALTER TABLE pipeline_runs ENABLE ROW LEVEL SECURITY""")
    scoped = f.db.replace("postgres:", "fixture_adopter:", 1)
    assert scoped != f.db and "rolled back" in run(*ALL, rc=1, DATABASE_URL=scoped).stderr
    assert snapshot(f) == initial
    f.sql("""ALTER TABLE pipeline_runs DISABLE ROW LEVEL SECURITY;
        CREATE FUNCTION block_report() RETURNS trigger LANGUAGE plpgsql SECURITY DEFINER AS $$
        BEGIN REVOKE SELECT ON publish_jobs FROM fixture_adopter; RETURN NEW; END $$;
        CREATE CONSTRAINT TRIGGER lose_read AFTER INSERT ON operation_inbox
        DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION block_report()""")
    assert "committed (batch=4 sau=3); report failed" in run(*ALL, rc=1, DATABASE_URL=scoped).stderr
    verify_state(True)
    f.sql("DROP TRIGGER lose_read ON operation_inbox")
    restore()
    print("PASS incomplete visibility rejected and post-COMMIT audit failure distinguished", flush=True)

    # Additional C exclusions beyond Rust adopt: old execution traces and
    # platform IDs rejected by the Rust consumer's own pending fence.
    f.sql("""UPDATE outbox_events SET heartbeat_at=now() WHERE task_name='subtitle_service.cleanup_task';
        UPDATE outbox_events SET last_error='legacy' WHERE task_name='subtitle_service.push_publish_workflow_event';
        UPDATE publish_jobs SET aid='1' WHERE platform='douyin';
        UPDATE publish_jobs SET bvid='receipt' WHERE platform='kuaishou';
        UPDATE publish_jobs SET heartbeat_at=now() WHERE platform='xiaohongshu'""")
    before = snapshot(f)
    out = json.loads(run(*ALL).stdout)
    assert not out["adopted_sau_events"] and not out["adopted_batch_events"] and before == snapshot(f)
    print("PASS historical heartbeats, errors and platform IDs retained", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("--c", "--minimal", "--rust"):
        parser.add_argument(name, required=True, type=Path)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError("assertions required")
    env = {"PATH": PATH, "LC_ALL": "C"}
    namespace_check(env, args.parent_netns)
    with tempfile.TemporaryDirectory(prefix="vr-adopt-") as root:
        env.update(HOME=root, TMPDIR=root)
        db = Fixture(Path(root), env)
        try:
            db.init()
            verify(db, args.c.resolve(strict=True), args.minimal.resolve(strict=True), args.rust.resolve(strict=True))
        finally:
            db.close()
