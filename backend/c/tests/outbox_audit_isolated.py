#!/usr/bin/env python3
"""Outbox audit parity on a fresh, network-disabled PostgreSQL 18 fixture."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


CATALOG = [
    "bilibili_publisher.process_job", "bilibili_publisher.auto_dub_p2",
    "social_publisher.process_job", "subtitle_service.push_publish_workflow_event",
    "subtitle_service.cleanup_task", "subtitle_service.push_render_workflow_event",
    "subtitle_service.push_dubbing_workflow_event", "subtitle_service.after_render_publish",
    "subtitle_service.cancel_workflow_run",
]
NOTE = ("delivery ledger only; does not certify broker shutdown, historical workflow "
        "migration, SAU availability, or platform receipts")
BLOCKED = "unresolved outbox delivery rows block cutover"
RECONCILE = "requires_reconciliation"
SAU = "native_sau_queue"
BATCH_ACK = {"rust.publish.batch_finished": "rust-publish-batch",
             "rust.publish.cleanup": "rust-publish-batch",
             "rust.render.dubbing_failed": "rust-render-events",
             CATALOG[2]: "rust-sau-publish"}


def lit(value):
    return "'" + str(value).replace("'", "''") + "'"


def seed(f, expected):
    statements = []

    def record(table, **fields):
        statements.append(f"INSERT INTO {table} ({','.join(fields)}) VALUES ({','.join(fields.values())})")

    def event(handler, status, disposition=RECONCILE, key=None, aggregate="fixture",
              event_type="fixture", aggregate_type="fixture", args=None, **fields):
        key = key or str(uuid4())
        record("outbox_events", id="gen_random_uuid()", event_type=lit(event_type),
               aggregate_type=lit(aggregate_type), aggregate_id=lit(aggregate), task_name=lit(handler),
               args_json=lit(json.dumps(args or {})), operation_key=lit(key), status=lit(status), **fields)
        expected[handler, status, disposition] += 1
        return key

    def inbox(key, engine, status, **fields):
        record("operation_inbox", id="gen_random_uuid()", operation_key=lit(key),
               runtime_engine=lit(engine), status=lit(status), **fields)

    rust, foreign = uuid4(), uuid4()
    for task, owner in ((rust, "rust"), (foreign, "python")):
        record("tasks", id=lit(task), source_type=lit("local"), source_license=lit("own"),
               status=lit("failed"), runtime_owner=lit(owner))
        for handler in list(BATCH_ACK)[:2]:
            batch = uuid4()
            record("publish_batches", id=lit(batch), task_id=lit(task), state=lit("failed"))
            cleanup = handler == 'rust.publish.cleanup'
            event(handler, "native_pending", "native_batch_queue" if owner == "rust" else RECONCILE,
                  aggregate=batch, aggregate_type='publish_batch',
                  event_type='publish.cleanup' if cleanup else 'workflow.publish.finished',
                  key=f'publish-cleanup:{batch}' if cleanup else f'workflow-publish-finished:{batch}:failed',
                  args={'args': [str(task), str(batch)] if cleanup else [str(batch), 'failed', str(task)]})

    # All four engine-specific native acknowledgments, including failed receipts.
    for handler, engine in BATCH_ACK.items():
        key = event(handler, "native_completed", "native_acknowledged")
        inbox(key, engine, "completed", result_json=lit('{"status":"failed"}'))
        inbox(event(handler, "native_completed"), "python", "completed")
        inbox(event(handler, "native_completed"), engine, "processing")
        event(handler, "native_completed")

    # All nine legacy handlers and all legacy/unknown ledger statuses.
    for handler in CATALOG:
        event(handler, "pending", "legacy_unattempted")
        inbox(event(handler, "dispatched", "legacy_acknowledged", attempt_count="1"), "python", "completed")
    event(CATALOG[0], "pending", "legacy_unattempted")  # grouped count > 1
    event(CATALOG[0], "pending", attempt_count="1")
    event(CATALOG[0], "pending", lease_owner=lit("old-worker"))
    event(CATALOG[0], "pending", lease_until="now()")
    event(CATALOG[0], "pending", delivered_at="now()")
    inbox(event(CATALOG[0], "pending"), "python", "pending")
    inbox(event(CATALOG[0], "dispatched"), "rust-publish-batch", "completed")
    inbox(event(CATALOG[0], "dispatched"), "python", "processing")
    event(CATALOG[0], "dispatched")
    for status in ("dispatching", "failed", "discarded", "future_status"):
        event(CATALOG[0], status)
    unknown = r'plugin."陌生"\handler'
    for status in ("native_pending", "native_running", "native_completed", "pending", "dispatched"):
        key = event(unknown, status)
        if status in ("native_completed", "dispatched"):
            inbox(key, "python", "completed")

    def sau(status, disposition=SAU, job_state="submitting", platform="douyin", owner=rust,
            event_changes=None, inbox_changes=None, job_changes=None, duplicate=False,
            args_changes=None, inbox_engine="rust-sau-publish"):
        job = str(uuid4())
        key = "publish-job:" + job
        running = status == "native_running"
        job_fields = dict(id=lit(job), task_id=lit(owner), platform=lit(platform),
                          operation_key=lit(key), state=lit(job_state))
        out_fields = dict(available_at="now()+interval '1 day'")
        in_fields = dict(request_json=lit(json.dumps({"job_id": job})),
                         available_at="now()+interval '1 day'", retry_after="now()+interval '1 day'")
        if job_state != "submitting":
            job_fields["finished_at"] = "now()"
        if running:
            # Even expired non-NULL leases count as queued, not replayable.
            leases = dict(lease_owner=lit("rust-sau-publish:fixture"),
                          lease_until="now()-interval '1 day'")
            job_fields.update(leases)
            out_fields.update(leases)
            in_fields.update(leases)
        job_fields.update(job_changes or {})
        out_fields.update(event_changes or {})
        in_fields.update(inbox_changes or {})
        record("publish_jobs", **job_fields)
        event(CATALOG[2], status, disposition, key, job, "publish.dispatch", "publish_job",
              {"args": [job], **(args_changes or {})}, **out_fields)
        if inbox_engine is not None:
            inbox(key, inbox_engine, "processing" if running else "pending", **in_fields)
        if duplicate:
            # A historical status is outside the native uniqueness index, but still fences the row.
            event(CATALOG[2], "failed", key=key, aggregate=job)

    for platform, state in (("douyin", "submitting"), ("kuaishou", "failed"),
                            ("xiaohongshu", "unknown"), ("douyin", "published"), ("douyin", "submitted")):
        sau("native_pending", job_state=state, platform=platform)
    sau("native_pending", RECONCILE, platform="bilibili")
    sau("native_pending", RECONCILE, owner=foreign)
    sau("native_pending", RECONCILE, inbox_engine=None)
    sau("native_pending", RECONCILE, inbox_engine="python")
    sau("native_pending", RECONCILE, args_changes={"kwargs": {"extra": True}})
    sau("native_pending", RECONCILE, args_changes={"args": []})
    sau("native_pending", RECONCILE, event_changes={"attempt_count": "1"})
    sau("native_pending", RECONCILE, inbox_changes={"result_json": "'null'::jsonb"})
    sau("native_pending", RECONCILE, job_changes={"upload_active": "true"})
    sau("native_pending", RECONCILE, job_state="failed", job_changes={"finished_at": "NULL"})
    sau("native_pending", RECONCILE, duplicate=True)
    sau("native_running")
    sau("native_running", RECONCILE, inbox_changes={"lease_token": "gen_random_uuid()"})
    sau("native_running", RECONCILE, job_changes={"lease_owner": lit("wrong-worker")})
    sau("native_running", RECONCILE, job_state="unknown")
    sau("native_running", RECONCILE, duplicate=True)
    try:
        f.sql(";\n".join(statements))
    except subprocess.CalledProcessError as exc:
        raise RuntimeError(f"synthetic outbox seed failed: {exc.stderr}") from None


def snapshot(f):
    fields = [f"(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM {table} t)"
              for table in ("outbox_events", "operation_inbox", "tasks", "publish_batches", "publish_jobs")]
    return f.sql("SELECT jsonb_build_array(" + ",".join(fields) + ")")


def verify(f, c_exe, rust_exe):
    assert int(f.sql("SHOW server_version_num")) // 10000 == 18
    f.sql(f"CREATE ROLE outbox_audit_reader LOGIN PASSWORD {lit(f.password)}; "
          "GRANT SELECT ON outbox_events,operation_inbox,tasks,publish_batches,publish_jobs,app_settings,pipeline_runs TO outbox_audit_reader")
    dsn = f.db.replace(f"postgres:{f.password}@", f"outbox_audit_reader:{f.password}@")
    assert dsn != f.db
    env = dict(f.env, DATABASE_URL=dsn, PGOPTIONS="-c default_transaction_read_only=off",
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root), VIDEOROLL_V2_INTERNAL_TOKEN=f.token)
    env_only_db = {**f.env, "DATABASE_URL": dsn, "PGOPTIONS": env["PGOPTIONS"]}

    def run(exe, *args, overrides=None):
        proc = subprocess.run([exe, "outbox-audit", *args], text=True, capture_output=True,
                              timeout=8, env=overrides or env)
        return proc.returncode, proc.stdout, proc.stderr

    def check(expected, report_ready):
        blockers = sum(v for (_, _, d), v in expected.items() if d in (RECONCILE, "legacy_unattempted"))
        groups = [dict(handler=h, status=s, disposition=d, count=n) for (h, s, d), n in sorted(expected.items())]
        report = dict(groups=groups, legacy_handler_catalog=CATALOG, note=NOTE,
                      unresolved_delivery_rows=blockers, delivery_ledger_ready=report_ready)
        for option in ((), ("--require-ready",)):
            expected_rc = int(bool(option) and not report_ready)
            for exe in (c_exe, rust_exe):
                rc, output, err = run(exe, *option)
                actual = json.loads(output)
                if exe == c_exe:
                    for group in actual['groups']:
                        unsupported = group['status'] == 'native_pending' and group['handler'] not in (
                            'rust.publish.cleanup', 'rust.publish.batch_finished', 'social_publisher.process_job')
                        assert group.pop('eligibility') == {RECONCILE: 'UNSUPPORTED' if unsupported else 'RECONCILE_REQUIRED',
                            'native_batch_queue': 'CONSUMABLE', SAU: 'DEFERRED',
                            'legacy_unattempted': 'UNSUPPORTED'}.get(group['disposition'], 'COMPLETED')
                assert rc == expected_rc and actual == report, (exe, rc, output, err)
                assert err.strip() == (f"Error: {BLOCKED}" if expected_rc else ""), err
        return blockers

    expected = Counter()
    check(expected, True)
    f.sql("""INSERT INTO outbox_events (id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status)
        VALUES (gen_random_uuid(),'fixture','fixture','fixture','subtitle_service.cleanup_task','{}','ready','dispatched');
        INSERT INTO operation_inbox (id,operation_key,runtime_engine,status)
        VALUES (gen_random_uuid(),'ready','python','completed')""")
    expected["subtitle_service.cleanup_task", "dispatched", "legacy_acknowledged"] = 1
    ready_snapshot = snapshot(f)
    check(expected, True)
    assert snapshot(f) == ready_snapshot
    seed(f, expected)
    before = snapshot(f)
    blockers = check(expected, False)
    assert snapshot(f) == before
    assert run(c_exe, overrides=env_only_db)[0] == 0  # no service/storage setup required
    assert run(c_exe, "--bogus")[0] == 2
    rc, report, err = run(c_exe, overrides=f.env)
    assert rc == 1 and not report and "DATABASE_URL" in err
    assert snapshot(f) == before

    # Held ACCESS EXCLUSIVE lock tests the server lock timeout against a live session.
    with subprocess.Popen(f.docker("exec", "-i", f.container, "psql", "-U", "postgres", "-Atq",
                                  "-v", "ON_ERROR_STOP=1"), env=f.env, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as holder:
        try:
            holder.stdin.write("BEGIN; LOCK outbox_events IN ACCESS EXCLUSIVE MODE; SELECT 'locked';\n")
            holder.stdin.flush()
            assert select.select([holder.stdout], [], [], 5)[0] and holder.stdout.readline().strip() == "locked"
            start = time.monotonic()
            rc, report, err = run(c_exe, "--require-ready")
            assert 0.35 < time.monotonic() - start < 2.5
            assert rc == 1 and not report and BLOCKED not in err and "PostgreSQL" in err, (rc, report, err)
        finally:
            if holder.poll() is None:
                holder.stdin.close()
                holder.wait(timeout=5)
    assert snapshot(f) == before

    # A fixture-only barrier view checks the server settings as seen by the real query.
    f.sql("""ALTER TABLE outbox_events RENAME TO audit_fixture_events;
        CREATE FUNCTION audit_fixture_guard() RETURNS boolean LANGUAGE plpgsql VOLATILE AS $$
        BEGIN
            IF current_setting('transaction_read_only') <> 'on' OR
               current_setting('statement_timeout') <> '3s' OR current_setting('lock_timeout') <> '500ms'
            THEN RAISE EXCEPTION 'missing audit transaction guards'; END IF;
            RETURN true;
        END $$;
        CREATE VIEW outbox_events AS SELECT * FROM audit_fixture_events WHERE audit_fixture_guard();
        GRANT SELECT ON outbox_events TO outbox_audit_reader""")
    rc, report, err = run(c_exe)
    assert rc == 0 and not err and json.loads(report)["unresolved_delivery_rows"] == blockers
    f.sql("""CREATE OR REPLACE FUNCTION audit_fixture_guard() RETURNS boolean LANGUAGE plpgsql VOLATILE AS $$
        BEGIN PERFORM pg_sleep(10); RETURN true; END $$""")
    start = time.monotonic()
    rc, report, err = run(c_exe)
    assert 2.5 < time.monotonic() - start < 6 and rc == 1 and not report and "PostgreSQL" in err, (rc, report, err)
    f.sql("DROP VIEW outbox_events")
    for exe in (c_exe, rust_exe):
        rc, report, err = run(exe, "--require-ready")
        assert rc == 1 and not report and err and BLOCKED not in err, (rc, report, err)
    f.sql("ALTER TABLE audit_fixture_events RENAME TO outbox_events")
    assert snapshot(f) == before
    check(expected, False)
    print(f"PASS PG18 C/Rust audit: {sum(expected.values())} rows, {len(expected)} groups, {blockers} blockers; "
          "ledger unchanged, read-only/lock/statement/schema errors verified")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--c", required=True, type=Path)
    parser.add_argument("--rust", required=True, type=Path)
    parser.add_argument("--parent-netns", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError("assertions required")
    env = {"PATH": PATH, "LC_ALL": "C"}
    c_exe, rust_exe = args.c.resolve(strict=True), args.rust.resolve(strict=True)
    if not args.parent_netns:
        os.execvpe("unshare", ["unshare", "-mn", "--", sys.executable, "-B", __file__,
                              "--c", str(c_exe), "--rust", str(rust_exe),
                              "--parent-netns", os.readlink("/proc/self/ns/net")], env)
    namespace_check(env, args.parent_netns)
    with tempfile.TemporaryDirectory(prefix="vr-outbox-audit-", dir="/tmp") as tmp:
        env.update(HOME=tmp, TMPDIR=tmp)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            verify(f, c_exe, rust_exe)
        finally:
            f.close()


if __name__ == "__main__":
    main()
