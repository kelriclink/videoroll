#!/usr/bin/env python3
"""Exercise the C timeout service on fresh socket-only PG18 with real migrations.

Build vr_publish_timeout_fixture, then pass its absolute path as the sole argument.
Requires the cached pgvector/pgvector:pg18 image, and does not start any app worker.
"""
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH

OLD = "now()-interval '72 hours'"
FLOW_GATE = "videoroll:v2:publish-timeout-scan"


def q(s):
    return "'" + str(s).replace("'", "''") + "'"


def js(value):
    return q(json.dumps(value)) + "::jsonb"


def cases(f, binary, env):
    sql = f.sql

    def run(*args, **overrides):
        p = subprocess.run([binary, *args], check=True, text=True, capture_output=True,
                           env=dict(env, **overrides), timeout=60)
        return p.stdout.strip()

    def tick(**overrides):
        return [tuple(map(int, line.split())) for line in run("tick", **overrides).splitlines()]

    def task(age=72, owner="rust"):
        return sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
            VALUES(gen_random_uuid(),'local','own','publishing',{q(owner)},now()-{int(age)}*interval '1 hour') RETURNING id""")

    def state(t):
        return sql(f"SELECT status::text,coalesce(error_code,'') FROM tasks WHERE id={q(t)}")

    def job(t, state="submitting", platform="bilibili", batch=None, receipt=None, response=None):
        j = str(uuid4())
        sql(f"""INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,operation_key,external_id,response_json,updated_at)
            VALUES({q(j)},{q(t)},{q(batch) if batch else 'NULL'},{q(platform)},{q(state)},{q("publish-job:"+j)},
                   {q(receipt) if receipt else 'NULL'},{js(response if response is not None else {"evidence": 17})},{OLD})""")
        return j

    def receipt(j):
        return json.loads(sql(f"SELECT to_jsonb(j) FROM publish_jobs j WHERE id={q(j)}"))

    for envval, expected in [("+7", "7"), (" 7", "48"), ("-90", "1"),
                             ("87601", "87600"), ("9223372036854775808", "48")]:
        assert run("hours", PUBLISHING_TASK_TIMEOUT_HOURS=envval) == expected
    assert run("hours") == "48"

    gate_task = task()
    assert run("stopped") == "0 0 0 0 0"
    assert state(gate_task) == "publishing|"
    # Interactive psql retains the same session after dispatching each SQL command.
    client = [*f.docker("exec", "-i", f.container, "psql", "-XAtq", "-U", "postgres", "-v", "ON_ERROR_STOP=1")]

    def locked(query, check):
        with subprocess.Popen(client, env=f.env, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True) as p:
            try:
                p.stdin.write(query + ";\nSELECT 'ready';\n")
                p.stdin.flush()
                assert any(line.rstrip() == "ready" for line in iter(p.stdout.readline, ""))
                check()
            finally:
                p.stdin.write("\\q\n")
                p.stdin.flush()
                assert p.wait(timeout=10) == 0

    def gate_blocked():
        assert tick() == [(0, 0, 0, 0, 1)]
        assert state(gate_task) == "publishing|"

    locked(f"SELECT pg_advisory_lock(hashtextextended({q(FLOW_GATE)},0))", gate_blocked)
    assert tick() == [(1, 1, 0, 0, 0)]
    assert state(gate_task) == "failed|PUBLISHING_TIMEOUT"
    assert sql(f"SELECT pg_try_advisory_lock(hashtextextended({q(FLOW_GATE)},0))") == "t"

    standalone = task(); orphan = job(standalone)
    unknown_task = task(); unknown = job(unknown_task, "unknown")
    prior_unknown = receipt(unknown)
    safe_task = task(); failed = job(safe_task, "failed"); prior_failed = receipt(failed)
    published_task = task(); pub = job(published_task, "published", receipt="BV-fixture")
    prior_pub = receipt(pub)
    recent, foreign, heartbeat, busy = task(24), task(owner="python"), task(), task()
    heartbeat_job = job(heartbeat); busy_job = job(busy)
    sql(f"UPDATE publish_jobs SET heartbeat_at=now() WHERE id={q(heartbeat_job)};"
        f"INSERT INTO operation_inbox(id,operation_key,status,request_json)"
        f" VALUES(gen_random_uuid(),{q('publish-job:'+busy_job)},'processing','{{}}')")
    row_locked = task()

    def row_blocked():
        assert tick() == [(7, 3, 4, 0, 0)]
        assert state(row_locked) == "publishing|"

    locked(f"BEGIN; SELECT id FROM tasks WHERE id={q(row_locked)} FOR UPDATE", row_blocked)
    assert state(standalone) == state(unknown_task) == "failed|PUBLISH_OUTCOME_UNKNOWN"
    assert state(safe_task) == "failed|PUBLISHING_TIMEOUT"
    body = receipt(orphan)
    assert body["state"] == "unknown" and body["response_json"] == {
        "evidence": 17, "timeout_recovery": "unknown", "verify_platform_before_retry": True}
    assert receipt(unknown) == prior_unknown and receipt(failed) == prior_failed and receipt(pub) == prior_pub
    assert run("fence", standalone) == run("fence", published_task) == "true"
    assert run("fence", safe_task) == "false"

    def ledger_blocked():
        assert tick() == [(4, 0, 4, 0, 0)]

    locked("BEGIN; LOCK TABLE publish_jobs IN ROW EXCLUSIVE MODE", ledger_blocked)
    assert tick(PUBLISHING_TASK_TIMEOUT_HOURS="12") == [(5, 2, 3, 0, 0)]
    assert state(row_locked) == state(recent) == "failed|PUBLISHING_TIMEOUT"
    assert all(state(t) == "publishing|" for t in (foreign, heartbeat, busy, published_task))
    assert sql("SELECT count(*) FROM outbox_events") == "0"

    def batch(states, auto=False, terminal=None):
        t, b = task(), str(uuid4())
        flow, waiter = str(uuid4()), str(uuid4())
        request = {"runtime": "rust-mixed-v1"}
        if auto:
            request["auto_parent"] = {"workflow_id": flow, "job_id": waiter, "generation": 3}
            sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,updated_at)"
                f" VALUES({q(flow)},{q(t)},3,'running','publish',{OLD});"
                f"INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,external_ticket,updated_at)"
                f" VALUES({q(waiter)},{q(flow)},{q(t)},'publish',3,{q(f'vr2:{flow}:publish:3')},'awaiting',"
                f" {q('native-batch:'+b)},{OLD})")
        targets = [{"platform": p, "key": p+":default"} for p in ("bilibili", "douyin")]
        sql(f"INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,updated_at)"
            f" VALUES({q(b)},{q(t)},'active',{js(targets)},{js(request)},{OLD});"
            f"UPDATE tasks SET active_publish_batch_id={q(b)} WHERE id={q(t)}")
        jobs = []
        for p, s in zip(("bilibili", "douyin"), states):
            flag = False if s == "unverified" else "false" if s == "false-string" else None
            response = {"evidence": 17, "runtime": "rust", "receipt_verified": flag} if flag is not None else None
            jobs.append(job(t, "submitted" if flag is not None else s, p, b,
                            f"{p}-fixture" if s == "published" else None, response))
        if terminal:
            task_status, code = {"succeeded": ("published", "NULL"),
                                 "partial_failed": ("publishing", "'PUBLISH_PARTIAL_FAILURE'")}[terminal]
            sql(f"UPDATE tasks SET status={q(task_status)},error_code={code} WHERE id={q(t)};"
                f"UPDATE publish_batches SET state={q(terminal)},finished_at=now()-interval '73 hours' WHERE id={q(b)};"
                f"UPDATE publish_jobs SET finished_at=now()-interval '74 hours' WHERE batch_id={q(b)}")
        return t, b, jobs, flow, waiter

    def parent(b):
        return sql(f"SELECT state,status FROM pipeline_runs w JOIN operation_inbox i ON i.workflow_id=w.id "
                   f"WHERE w.id={q(b[3])} AND i.id={q(b[4])}")

    def event(b, source="native_pending", correct=True):
        t, batch_id = b[:2]
        key = "workflow-publish-finished:" + batch_id + ":succeeded"
        args = {"args": [batch_id, "succeeded", t if correct else str(uuid4())]}
        sql(f"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status)"
            f" VALUES(gen_random_uuid(),'workflow.publish.finished','publish_batch',{q(batch_id)},'rust.publish.batch_finished',"
            f" {js(args)},{q(key)},{q(source)})")

    def snapshot(b):
        t, batch_id = map(q, b[:2])
        return sql(f"SELECT jsonb_build_array((SELECT to_jsonb(t) FROM tasks t WHERE id={t}),"
                   f" (SELECT to_jsonb(b) FROM publish_batches b WHERE id={batch_id}),"
                   f" (SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM publish_jobs j WHERE batch_id={batch_id}),"
                   f" (SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM outbox_events e WHERE aggregate_id={batch_id}))")

    success = batch(["published", "published"], auto=True)
    partial = batch(["published", "submitting"], auto=True)
    unverified = batch(["published", "unverified"])
    held = batch(["published", "submitting"], auto=True)
    missing = batch(["published"])
    mistyped = batch(["published", "false-string"])
    delivery = batch(["published", "submitting"])
    sql(f"UPDATE operation_inbox SET lease_token=gen_random_uuid() WHERE id={q(held[4])};"
        f"INSERT INTO operation_inbox(id,operation_key,status,request_json)"
        f" VALUES(gen_random_uuid(),{q('publish-job:'+delivery[2][1])},'completed','{{}}')")
    terminal = batch(["published", "published"], auto=True, terminal="succeeded")
    terminal_partial = batch(["published", "unverified"], auto=True, terminal="partial_failed")
    mismatch = batch(["published", "unknown"], auto=True, terminal="succeeded")
    invalid_event = batch(["published", "published"], auto=True, terminal="succeeded")
    event(terminal); event(invalid_event, correct=False)
    preserve = (held, missing, mistyped, delivery, terminal, terminal_partial, mismatch, invalid_event)
    before = [snapshot(b) for b in preserve]
    assert tick() == [(14, 5, 9, 0, 0)]
    assert state(success[0]) == "published|" and parent(success) == "succeeded|succeeded"
    assert state(partial[0]) == state(unverified[0]) == "publishing|PUBLISH_PARTIAL_FAILURE"
    assert parent(partial) == "unknown|unknown" and receipt(partial[2][1])["state"] == "unknown"
    assert receipt(unverified[2][1])["state"] == "submitted"
    assert parent(terminal) == "succeeded|succeeded" and parent(terminal_partial) == "unknown|unknown"
    assert all(parent(b) == "running|awaiting" for b in (held, mismatch, invalid_event))
    assert before == [snapshot(b) for b in preserve]
    assert sql(f"SELECT event_type,status,available_at>=now()+interval '23 hours' FROM outbox_events"
               f" WHERE aggregate_id={q(success[1])} ORDER BY event_type") == (
        "publish.cleanup|native_pending|t\nworkflow.publish.finished|native_pending|f")
    assert sql("SELECT count(*) FROM outbox_events WHERE event_type='publish.dispatch'") == "0"
    assert sql("SELECT count(*) FROM workflow_events") == "4"
    assert sum(x[1] for x in tick()) == 0
    assert before == [snapshot(b) for b in preserve]

    rollback = batch(["published", "submitting"], auto=True)
    rollback_before = snapshot(rollback)
    sql("ALTER TABLE workflow_events ADD CONSTRAINT vr_fixture_reject_unknown CHECK(kind<>'job.unknown') NOT VALID")
    assert sum(x[3] for x in tick()) == 1
    assert snapshot(rollback) == rollback_before and parent(rollback) == "running|awaiting"
    sql("ALTER TABLE workflow_events DROP CONSTRAINT vr_fixture_reject_unknown")
    assert sum(x[1] for x in tick()) == 1

    # A hundred permanently blocked rows at a tied timestamp cannot starve a later row.
    sql("INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at,stopped_status)"
        " SELECT gen_random_uuid(),'local','own','publishing','rust',now()-interval '181 hours','publishing'"
        " FROM generate_series(1,100)")
    later = task(168)
    pages = tick()
    assert pages[0] == (100, 0, 100, 0, 0) and len(pages) == 2 and pages[1][1] == 1, pages
    assert state(later) == "failed|PUBLISHING_TIMEOUT"
    assert sql("SELECT count(*) FROM outbox_events WHERE event_type='publish.dispatch'") == "0"
    print("PASS: advisory gate, locks, standalone evidence/fence, native active and terminal parents, rollback, 100-row keyset scan, no dispatch")


def main():
    if not __debug__:
        raise RuntimeError("fixture requires assertions")
    binary = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="vr-publish-timeout-test-", dir="/tmp") as tmp:
        root = Path(tmp)
        # Lowercase socket names are also enforced by the C fixture runner.
        fixture = Fixture(root, {"PATH": PATH, "HOME": str(root)})
        marker = secrets.token_hex(16)
        try:
            fixture.init()
            assert fixture.sql("SELECT current_setting('server_version_num')::int/10000") == "18"
            fixture.sql("CREATE TABLE vr_publish_timeout_fixture(marker text PRIMARY KEY); "
                        f"INSERT INTO vr_publish_timeout_fixture VALUES({q(marker)})")
            cases(fixture, binary, dict(fixture.env, VR_PUBLISH_TIMEOUT_FIXTURE_SOCKET=str(fixture.sock),
                                       VR_PUBLISH_TIMEOUT_FIXTURE_MARKER=marker))
        finally:
            fixture.close()


if __name__ == "__main__":
    main()
