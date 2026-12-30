#!/usr/bin/env python3
"""Test the C notification transaction on a fresh, private PostgreSQL socket."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta
import json
import os
from pathlib import Path
import secrets
import select
import subprocess
import sys
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


RECONCILE = "existing operation requires reconciliation"
ENVELOPE = "batch event envelope does not match original record"


def ident():
    return str(uuid4())


def snapshot(f):
    tables = {"events": ("outbox_events", "id"), "receipts": ("operation_inbox", "operation_key"),
              "notices": ("workflow_events", "id"), "tasks": ("tasks", "id"),
              "batches": ("publish_batches", "id"), "jobs": ("publish_jobs", "id"),
              "flows": ("vr2_workflows", "id"), "runs": ("pipeline_runs", "id")}
    fields = [f"'{name}',(SELECT COALESCE(jsonb_object_agg({key},to_jsonb(r)),'{{}}') FROM {table} r)"
              for name, (table, key) in tables.items()]
    return json.loads(f.sql("SELECT jsonb_build_object(" + ",".join(fields) + ")"))


def seed(f, state="partial_failed", recorded="partial_failed", owner="rust", flow=None, change=""):
    t, b, e, j, w = (ident() for _ in range(5))
    key = f"workflow-publish-finished:{b}:{recorded}"
    args = json.dumps({"args": [b, recorded, t]})
    sql = f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count)
        VALUES('{t}','local','own','canceled','{owner}',0,0);
        INSERT INTO publish_batches(id,task_id,state) VALUES('{b}','{t}','{state}');
        INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status)
        VALUES('{e}','workflow.publish.finished','publish_batch','{b}','rust.publish.batch_finished',
               '{args}','{key}','native_pending');"""
    if flow:
        config = {"bilibili_direct_v1": {"publish_job_id": j}, "bilibili_auto_job_id": ident()} if flow == "direct" else {"bilibili_auto_job_id": j}
        sql += f"""INSERT INTO publish_jobs(id,task_id,batch_id,platform,state)
            VALUES('{j}','{t}','{b}','bilibili','failed');
            INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) VALUES
            ('{ident()}','{t}',1,'failed','publish','{json.dumps({"bilibili_auto_job_id": j})}'),
            ('{w}','{t}',2,'canceled','publish','{json.dumps(config)}'),
            ('{ident()}','{t}',3,'running','publish','{json.dumps({"bilibili_auto_job_id": ident()})}');"""
    if change:
        sql += f"UPDATE outbox_events SET {change} WHERE id='{e}';"
    f.sql(sql)
    return e, key, b, t, w if flow else None


def insert_prior(f, key, engine, status, completed="now()", lease="NULL"):
    f.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,completed_at,lease_token)
        VALUES(gen_random_uuid(),'{key}','{engine}','{status}',{completed},{lease})""")


def verify(f, exe):
    marker = secrets.token_hex(16)
    f.sql(f"CREATE TABLE vr_batch_finished_fixture(marker text PRIMARY KEY);"
          f"INSERT INTO vr_batch_finished_fixture VALUES('{marker}')")

    def run(event, mode="true"):
        env = dict(f.env, FIXTURE_DB=f.db, FIXTURE_MARKER=marker, VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=mode)
        return subprocess.check_output([exe, event], env=env, text=True, timeout=8).strip()

    original = seed(f, flow="direct", change="""args_json=args_json||'{"kwargs": {}, "ignored": 1}',last_error='old delay'""")
    event, key, *_ = original
    dup = ident()
    f.sql(f"""INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status,last_error)
        SELECT '{dup}',event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status,'duplicate history'
        FROM outbox_events WHERE id='{event}'""")
    auto = seed(f, state="succeeded", recorded="succeeded", flow="auto")
    stale = seed(f, state="active", flow="auto")
    stale_terminal = seed(f, state="succeeded", recorded="failed", flow="direct")
    noflow = seed(f, state="failed", recorded="failed")
    old = seed(f)
    f.sql(f"INSERT INTO pipeline_runs(id,task_id,engine,workflow_name,state) "
          f"VALUES('{ident()}','{old[3]}','hatchet','fixture','running');"
          f"INSERT INTO pipeline_runs(id,task_id,engine,workflow_name,state) "
          f"VALUES('{ident()}','{auto[3]}','hatchet','fixture','completed')")
    deferred = {old[0]: "historical workflow still active", seed(f, owner="python")[0]: "task is not Rust-owned",
                seed(f, state="unknown")[0]: RECONCILE, seed(f, recorded="unknown")[0]: ENVELOPE}
    changes = {
        """args_json=args_json||'{"kwargs":{"unexpected":true}}'""": ENVELOPE,
        """args_json=args_json||'{"kwargs":null}'""": ENVELOPE,
        "args_json=jsonb_set(args_json,'{args}',args_json->'args'||'1')": ENVELOPE,
        "args_json=jsonb_set(args_json,'{args,2}',to_jsonb(gen_random_uuid()))": ENVELOPE,
        "args_json=jsonb_set(args_json,'{args,0}',to_jsonb(gen_random_uuid()))": ENVELOPE,
        "aggregate_type='task'": ENVELOPE, "event_type='publish.cleanup'": ENVELOPE,
        "operation_key=operation_key||':malformed'": ENVELOPE,
        "attempt_count=1": RECONCILE, "lease_owner='legacy'": RECONCILE,
        "lease_until=now()-interval '1 day'": RECONCILE, "heartbeat_at=now()": RECONCILE,
        "delivered_at=now()": RECONCILE, "available_at='-infinity'": RECONCILE,
    }
    for change, reason in changes.items():
        deferred[seed(f, change=change)[0]] = reason
    for engine, status, completed, lease in [
        ("python", "completed", "now()", "NULL"), ("rust-publish-batch", "unknown", "now()", "NULL"),
        ("rust-publish-batch", "completed", "NULL", "NULL"),
        ("rust-publish-batch", "completed", "now()", "gen_random_uuid()"),
        ("rust-publish-batch", "completed", "'infinity'", "NULL"),
    ]:
        e, k, *_ = seed(f, flow="direct")
        insert_prior(f, k, engine, status, completed, lease)
        deferred[e] = RECONCILE
    prior_clean = seed(f, owner="python", flow="direct", change="last_error='historical diagnostics'")
    insert_prior(f, prior_clean[1], "rust-publish-batch", "completed")
    untouched = [seed(f, change=x)[0] for x in ["available_at=now()+interval '1 day'",
        "task_name='rust.publish.cleanup'", "status='pending',task_name='subtitle_service.push_publish_workflow_event'",
        "status='dispatched',attempt_count=1", "aggregate_id='not-a-uuid'", "aggregate_id=gen_random_uuid()::text"]]
    race = seed(f, flow="direct")
    before = snapshot(f)
    assert run(event, "false") == "conflict" and run(ident()) == "skip"

    # Unlike an immediate CHECK, this fires at COMMIT after receipt, notice, and ACK were staged.
    # The sequence advances only after confirming the staged effects and survives rollback.
    f.sql(f"""CREATE SEQUENCE fixture_commit_observed;
        CREATE FUNCTION fixture_reject_commit() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
        IF NOT EXISTS(SELECT 1 FROM operation_inbox WHERE operation_key='{key}') OR
           NOT EXISTS(SELECT 1 FROM workflow_events WHERE details->>'operation_key'='{key}') THEN
            RAISE EXCEPTION 'fixture observed incomplete writes'; END IF;
        PERFORM nextval('fixture_commit_observed');
        RAISE EXCEPTION 'fixture forced commit failure'; END $$;
        CREATE CONSTRAINT TRIGGER fixture_reject_commit AFTER UPDATE ON outbox_events
        DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
        WHEN (NEW.id='{event}' AND NEW.status='native_completed') EXECUTE FUNCTION fixture_reject_commit()""")
    assert run(event) == "commit-rollback" and snapshot(f) == before
    assert f.sql("SELECT is_called FROM fixture_commit_observed") == "t"
    f.sql("DROP TRIGGER fixture_reject_commit ON outbox_events; DROP FUNCTION fixture_reject_commit();"
          "DROP SEQUENCE fixture_commit_observed")

    # Two distinct event IDs, one operation key, concurrent with a same-ID replay.
    with ThreadPoolExecutor(max_workers=3) as workers:
        outcomes = sorted(workers.map(run, [event, event, dup]))
    assert outcomes == ["ack", "ack", "skip"], outcomes
    for item in (auto, stale, stale_terminal, noflow, prior_clean):
        assert run(item[0]) == "ack"
    for e in untouched + list(deferred):
        assert run(e) == "skip", e

    # Independently-written same-key receipt wins between SELECT FOR UPDATE
    # (no row yet) and INSERT. The advisory rendezvous is fixture-only.
    e, rkey, *_ = race
    f.sql(f"""CREATE FUNCTION fixture_race() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
        PERFORM pg_advisory_xact_lock(91307); RETURN NEW; END $$;
        CREATE TRIGGER fixture_race BEFORE INSERT ON operation_inbox FOR EACH ROW
        WHEN (NEW.operation_key='{rkey}' AND NEW.runtime_engine='rust-publish-batch') EXECUTE FUNCTION fixture_race()""")
    with subprocess.Popen(f.docker("exec", "-i", f.container, "psql", "-U", "postgres", "-Atq",
                                   "-v", "ON_ERROR_STOP=1"), env=f.env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as writer:
        try:
            writer.stdin.write("BEGIN; SELECT pg_advisory_xact_lock(91307); SELECT 'locked';\n")
            writer.stdin.flush()
            assert select.select([writer.stdout], [], [], 5)[0]
            assert writer.stdout.readline().strip() == "" and writer.stdout.readline().strip() == "locked"
            writer.stdin.write(f"""DO $$ BEGIN FOR n IN 1..500 LOOP
                IF EXISTS (SELECT 1 FROM pg_locks WHERE locktype='advisory' AND objid=91307 AND NOT granted)
                    THEN INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,completed_at)
                         VALUES(gen_random_uuid(),'{rkey}','python','completed',now()); RETURN; END IF;
                PERFORM pg_sleep(0.005); END LOOP; RAISE EXCEPTION 'handler never reached insert'; END $$;
                COMMIT;\n""")
            writer.stdin.flush()
            assert run(e) == "conflict"
            writer.stdin.close()
            assert writer.wait(timeout=5) == 0
        finally:
            if writer.poll() is None:
                writer.kill()
    collided = snapshot(f)
    assert before["events"][e] == collided["events"][e]
    assert collided["receipts"][rkey]["runtime_engine"] == "python"
    assert not any(n["details"]["operation_key"] == rkey for n in collided["notices"].values())
    assert run(e) == "skip"
    deferred[e] = RECONCILE

    after = snapshot(f)
    for field in ("tasks", "jobs", "batches", "flows", "runs"):
        assert before[field] == after[field]
    for e in untouched:
        assert before["events"][e] == after["events"][e]
    for e, reason in deferred.items():
        row = after["events"][e]
        assert row["last_error"] == reason, row
        until, updated = map(datetime.fromisoformat, (row["available_at"], row["updated_at"]))
        assert timedelta(minutes=29) < until - updated < timedelta(minutes=31)
        assert {k: v for k, v in row.items() if k not in ("last_error", "available_at", "updated_at")} == {
            k: v for k, v in before["events"][e].items() if k not in ("last_error", "available_at", "updated_at")}
    receipts = after["receipts"]
    assert len(receipts) == len(before["receipts"]) + 6 and before["receipts"].items() <= receipts.items()
    assert collided["receipts"][rkey] == receipts[rkey]
    winner = receipts[key]["request_json"]["outbox_event_id"]
    assert winner in (event, dup)
    for e in (event, dup, auto[0], stale[0], stale_terminal[0], noflow[0], prior_clean[0]):
        row = after["events"][e]
        did_insert = e in (winner, auto[0], stale[0], stale_terminal[0], noflow[0])
        assert row["status"] == "native_completed" and row["delivered_at"] and row["attempt_count"] == did_insert
        assert row["last_error"] == (None if did_insert else before["events"][e]["last_error"])
    for item, status, request in [(original, "partial_failed", winner), (auto, "succeeded", auto[0]),
                                  (noflow, "failed", noflow[0])]:
        _, k, b, t, w = item
        assert receipts[k]["request_json"] == {"outbox_event_id": request}
        assert receipts[k]["result_json"] == dict(status="ok", task_id=t, publish_batch_id=b,
                                                   publish_status=status, workflow_id=w)
    for item in (stale, stale_terminal):
        assert receipts[item[1]]["result_json"] == dict(status="superseded", publish_batch_id=item[2])
    notices = {n["details"]["operation_key"]: n for n in after["notices"].values()}
    assert len(after["notices"]) == 2 and set(notices) == {key, auto[1]}
    for item, status in [(original, "partial_failed"), (auto, "succeeded")]:
        _, k, b, t, w = item
        assert notices[k]["workflow_id"] == w and notices[k]["kind"] == "publish.batch.finished"
        assert notices[k]["details"] == dict(task_id=t, publish_batch_id=b, status=status, operation_key=k)
    assert run(event) == run(old[0]) == "skip" and snapshot(f) == after
    print(f"PASS 7 ACKs, 5 new native receipts, 2 notifications, {len(deferred)} deferred, "
          f"{len(untouched)} untouched; concurrent duplicates, inbox race and COMMIT rollback")


def main():
    if not __debug__:
        raise RuntimeError("assertions required")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("driver", type=Path)
    parser.add_argument("--parent-ns", help=argparse.SUPPRESS)
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    env = {"PATH": PATH}
    if not args.parent_ns:
        os.execvpe("unshare", ["unshare", "-mn", "--", sys.executable, "-B", __file__, str(driver),
                               "--parent-ns", os.readlink("/proc/self/ns/net")], env)
    namespace_check(env, args.parent_ns)
    with tempfile.TemporaryDirectory(prefix="vr-batch-event-", dir="/tmp") as tmp:
        env.update(HOME=tmp, TMPDIR=tmp)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            verify(f, driver)
        finally:
            f.close()


if __name__ == "__main__":
    main()
