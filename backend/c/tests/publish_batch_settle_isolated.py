#!/usr/bin/env python3
"""Exercise mixed settlement using migrated schema and synthetic native receipts."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from itertools import count
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from resident_cutover_drill import App, wait

ROOT = Path(__file__).resolve().parents[1]


def js(value):
    return "'" + json.dumps(value).replace("'", "''") + "'::jsonb"


def verify(f, run, on_locked=None, on_seed=None):
    def snapshot():
        tables = ("tasks", "publish_batches", "publish_jobs", "pipeline_runs",
                  "operation_inbox", "workflow_events", "outbox_events")
        expr = ",".join(f"'{table}',(SELECT jsonb_object_agg(id,to_jsonb(r)) FROM {table} r)" for table in tables)
        return json.loads(f.sql(f"SELECT jsonb_build_object({expr})"))

    def seed(children, automatic=False, fault=None):
        t, b, w, stage = (str(uuid4()) for _ in range(4))
        parent = dict(workflow_id=w, job_id=stage, generation=3) if automatic else None
        target_specs = []
        rows = []
        job_ids = []
        for platform, kind in children:
            j, account = (str(uuid4()) for _ in range(2))
            job_ids.append(j)
            key = f"{platform}:{account}"
            target_specs.append(dict(platform=platform, account_id=account, key=key))
            if platform == "bilibili":
                ext = "BVSynthetic"
                receipt = dict(bvid=ext, native_bilibili=True, confirmed=(kind == "published"))
                state, result, engine = "published", receipt, "python"
                args, starts, request = f"'{ext}'", "NULL", {}
                rows.append(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
                    VALUES('{uuid4()}','{t}',4,'succeeded','publish',
                      {js(dict(bilibili_direct_v1=dict(publish_job_id=j)))});""")
            else:
                request = dict(job_id=j)
                ext = f"mock-{j}"
                state, engine, args = kind, "rust-sau-publish", "NULL"
                starts = "NULL" if kind == "failed" else "now()-interval '2 hours'"
                receipt = dict(driver="sau", runtime="rust", receipt_verified=False, started=(kind != "failed"))
                if kind in ("published", "id_only"):
                    state = "published"
                    if kind == "published":
                        receipt.update(operator_confirmed_at="2026-01-01T00:00:00Z", operator_receipt=dict(
                            source="operator_creator_center", platform=platform, account_id=account,
                            external_id=ext, confirmed_in_creator_center=True, evidence="fictional fixture evidence"))
                else:
                    ext = None
                result = dict(job_id=j, status="submitted" if state == "published" else state)
                payload = js(dict(args=[j], queue="publish"))
                rows.append(f"""INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,
                    args_json,operation_key,status,attempt_count,delivered_at)
                    VALUES('{uuid4()}','publish.dispatch','publish_job','{j}','social_publisher.process_job',
                    {payload},'publish-job:{j}','native_completed',1,now());""")
            external = f"'{ext}'" if ext else "NULL"
            bili_account = f"'{account}'" if platform == "bilibili" else "NULL"
            rows.append(f"""INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,bili_account_id,
                state,operation_key,external_id,bvid,response_json,started_at,finished_at)
                VALUES('{j}','{t}','{b}','{platform}','{account}',{bili_account},'{state}','publish-job:{j}',
                    {external},{args},{js(receipt)},{starts},now()-interval '1 hour');
                INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json,
                    attempt_count,completed_at) VALUES('{uuid4()}','publish-job:{j}','{engine}','completed',
                    {js(request)},{js(result)},1,now());""")
        request = js(dict(runtime="rust-mixed-v1", fingerprint="a" * 64,
                          platforms=[p for p, _ in children], auto_parent=parent))
        sql = f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
                   VALUES('{t}','local','own','publishing','rust');
                INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json,cleanup_delivery_version)
                   VALUES('{b}','{t}','active',{js(target_specs)},{request},2);
                UPDATE tasks SET active_publish_batch_id='{b}' WHERE id='{t}';""" + "\n".join(rows)
        if parent:
            sql += f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
                         VALUES('{w}','{t}',3,'running','publish','{{}}');
                       INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,payload,external_ticket)
                         VALUES('{stage}','{w}','{t}','publish',3,'fixture:{stage}','awaiting','{{}}','native-batch:{b}');"""
        if fault:
            sql += fault(t, b, w, stage, job_ids[-1])
        f.sql(sql)
        return t, b, w, stage

    def assert_settled(ids, batch_state, task_state, code, auto_state=None):
        t, b, w, stage = ids
        db = snapshot()
        batch = db["publish_batches"][b]
        task = db["tasks"][t]
        assert (batch["state"], task["status"], task["error_code"]) == (batch_state, task_state, code)
        assert batch["finished_at"] and batch["cleanup_enqueued_at"] is None
        assert set(batch["outcomes_json"]) == {x["key"] for x in batch["expected_targets"]}
        events = {e["event_type"]: e for e in db["outbox_events"].values() if e["aggregate_id"] == b}
        assert events["workflow.publish.finished"]["args_json"]["args"] == [b, batch_state, t]
        assert events["workflow.publish.finished"]["operation_key"] == f"workflow-publish-finished:{b}:{batch_state}"
        assert len(events) == (2 if batch_state == "succeeded" else 1)
        assert all(e["status"] == "native_pending" and not e["attempt_count"] for e in events.values())
        if batch_state == "succeeded":
            event = events["publish.cleanup"]
            assert event["args_json"]["args"] == [t, b] and event["operation_key"] == f"publish-cleanup:{b}"
            assert f.sql(f"""SELECT available_at >= (SELECT finished_at FROM publish_batches WHERE id='{b}')
                        + interval '24 hours' FROM outbox_events WHERE id='{event["id"]}'""") == "t"
        if auto_state:
            assert db["pipeline_runs"][w]["state"] == auto_state
            assert db["operation_inbox"][stage]["status"] == auto_state
            notices = [e for e in db["workflow_events"].values() if e["job_id"] == stage]
            assert len(notices) == 1
            assert notices[0]["kind"] == ("workflow.succeeded" if auto_state == "succeeded" else "job.unknown")
        assert run(ids) == "skip" and snapshot() == db

    success = [("bilibili", "published"), ("douyin", "published")]
    valid = seed(success, automatic=True)
    if on_seed:
        on_seed(valid)
    assert run(valid, mode="TRUE") == "blocked" and run(valid, native="false") == "blocked"
    before = snapshot()
    if on_locked:
        on_locked(valid)
        assert snapshot() == before
        assert run((valid[0], str(uuid4()))) == "skip" and snapshot() == before
    f.sql("ALTER TABLE outbox_events ADD CONSTRAINT fixture_no_cleanup CHECK(event_type <> 'publish.cleanup')")
    assert run(valid, rollback=True) == "rollback" and snapshot() == before
    f.sql("ALTER TABLE outbox_events DROP CONSTRAINT fixture_no_cleanup")
    with ThreadPoolExecutor(max_workers=2) as workers:
        results = sorted(workers.map(run, [valid, valid]))
    assert results == ["changed", "skip"], results
    assert_settled(valid, "succeeded", "published", None, "succeeded")
    partial = seed([success[0], ("kuaishou", "failed")], automatic=True)
    assert run(partial) == "changed"
    assert_settled(partial, "partial_failed", "publishing", "PUBLISH_PARTIAL_FAILURE", "unknown")
    failed = seed([("douyin", "failed"), ("xiaohongshu", "failed")])
    assert run(failed) == "changed"
    assert_settled(failed, "failed", "failed", "PUBLISH_FAILED")

    protected = [seed([success[0], ("douyin", state)]) for state in ("unknown", "submitted", "id_only")]
    protected.append(seed([("bilibili", "unconfirmed"), success[1]]))
    for fault in (
        lambda t,b,w,s,j: f"UPDATE tasks SET stopped_status='publishing' WHERE id='{t}';",
        lambda t,b,w,s,j: f"UPDATE tasks SET status='canceled' WHERE id='{t}';",
        lambda t,b,w,s,j: f"UPDATE tasks SET active_publish_batch_id=NULL WHERE id='{t}';",
        lambda t,b,w,s,j: f"UPDATE publish_jobs SET lease_owner='old',lease_until=now()-interval '1 hour' WHERE id='{j}';",
        lambda t,b,w,s,j: f"UPDATE outbox_events SET status='native_running' WHERE aggregate_id='{j}';",
        lambda t,b,w,s,j: f"UPDATE publish_jobs SET account_id='{uuid4()}' WHERE id='{j}';",
        lambda t,b,w,s,j: f"UPDATE vr2_workflows SET state='paused' WHERE id='{w}';",
        lambda t,b,w,s,j: f"UPDATE vr2_jobs SET lease_until=now()-interval '1 hour' WHERE id='{s}';",
        lambda t,b,w,s,j: f"INSERT INTO vr2_workflows(id,task_id,generation,state) VALUES('{uuid4()}','{t}',5,'succeeded');",
        lambda t,b,w,s,j: f"INSERT INTO operation_inbox(id,operation_key) VALUES('{uuid4()}','publish-cleanup:{b}');",
        lambda t,b,w,s,j: f"INSERT INTO publish_batches(id,task_id,state) VALUES('{uuid4()}','{t}','succeeded');",
        lambda t,b,w,s,j: f"UPDATE publish_batches SET request_json=request_json-'platforms' WHERE id='{b}';",
        lambda t,b,w,s,j: f"UPDATE publish_batches SET outcomes_json=jsonb_build_object('legacy',true) WHERE id='{b}';",
        lambda t,b,w,s,j: f"UPDATE publish_jobs SET started_at='infinity' WHERE id='{j}';",
        lambda t,b,w,s,j: f"UPDATE tasks SET source_license='unknown' WHERE id='{t}';",
    ):
        protected.append(seed(success, automatic=True, fault=fault))
    before = snapshot()
    for ids in protected:
        outcome = run(ids)
        assert outcome == "skip", (ids, outcome)
    assert snapshot() == before
    print(f"PASS succeeded=1 partial=1 failed=1 protected={len(protected)} concurrent replay cleanup-rollback")
    return valid


def verify_public(f, binary):
    serial = count(1)
    gates = {"VIDEOROLL_V2_C_PUBLISH_BATCH_SETTLE": "true",
             "VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH": "true"}
    (f.root / "storage").mkdir()

    def cli(*ids, env=None, require_db=True, expected=0):
        return App(f, binary, f"settle-{next(serial)}", "publish-batch-settle", *ids,
                   override=gates | (env or {})).run(expected=expected, require_db=require_db)

    # No production configuration lookup, DB connection or child exec on a rejected invocation.
    task, batch = str(uuid4()), str(uuid4())
    for gate in (*gates, "VIDEOROLL_V2_STANDALONE", "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY"):
        assert "mixed-publish mode" in cli(task, batch, env={gate: "TRUE"}, require_db=False, expected=2).stderr
    assert "TASK_ID BATCH_ID" in cli(task, require_db=False, expected=2).stderr
    for bad in ("", task.replace("-", ""), task[:-1]+"g", "{"+task+"}"):
        assert "UUIDs" in cli(task, bad, require_db=False, expected=2).stderr
    assert cli(task, batch).stdout.strip().endswith(": no")

    # Run the same full matrix through the actual command, not a separate implementation.
    def run(ids, mode="true", native="true", *, rollback=False):
        blocked = mode != "true" or native != "true"
        p = cli(*ids[:2], env={"VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH": mode,
                              "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY": native},
                require_db=not blocked, expected=2 if blocked else int(rollback))
        if blocked:
            assert "mixed-publish mode" in p.stderr
            return "blocked"
        if rollback:
            assert "did not confirm settlement" in p.stderr
            return "rollback"
        return {"mixed publish batch settled: yes": "changed",
                "mixed publish batch settled: no": "skip"}[p.stdout.strip()]

    def lock_then_settle(ids):
        t = ids[0]
        with ThreadPoolExecutor(max_workers=1) as pool:
            lock = pool.submit(f.sql, f"BEGIN; SELECT id FROM tasks WHERE id='{t}' FOR UPDATE;"
                               " SELECT pg_sleep(4); ROLLBACK;")
            try:
                wait("synthetic task row held", lambda: f.sql("SELECT count(*) FROM pg_stat_activity"
                      f" WHERE wait_event='PgSleep' AND query LIKE '%{t}%'") == '1')
                assert "lock busy" in cli(*ids[:2], expected=1).stderr
            finally:
                lock.result(timeout=10)

    asset_check = None

    def retain_asset(ids):
        nonlocal asset_check
        task, _, flow, _ = ids
        asset = f.root / "storage" / "retained.bin"
        asset.write_bytes(b"synthetic final artifact")
        digest = sha256(asset.read_bytes()).hexdigest()
        size = asset.stat().st_size
        f.sql(f"""BEGIN;
            INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
              VALUES(gen_random_uuid(),'{task}','video_final','retained.bin','{digest}',{size});
            INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
              VALUES('retained.bin','{digest}',{size},'live',now()+interval '2 days');
            INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
              VALUES('retained.bin','workflow','{flow}','video_final'); COMMIT;""")

        def preserved():
            return f.sql(f"""SELECT jsonb_build_object(
              'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY a.id) FROM assets a WHERE a.task_id='{task}'),
              'objects',(SELECT jsonb_agg(to_jsonb(o) ORDER BY o.storage_key) FROM storage_objects o),
              'refs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY r.storage_key,r.owner_type,r.owner_id,r.role)
                       FROM storage_object_refs r))"""), sha256(asset.read_bytes()).hexdigest()

        before = preserved()
        assert all(len(rows) == 1 for rows in json.loads(before[0]).values())

        def check():
            assert preserved() == before

        asset_check = check

    _, batch, _, _ = verify(f, run, lock_then_settle, retain_asset)
    asset_check()
    key = f"workflow-publish-finished:{batch}:succeeded"
    due = f"aggregate_id='{batch}' AND task_name='rust.publish.cleanup'"
    f.sql(f"UPDATE outbox_events SET available_at=now()-interval '1 second' WHERE {due}")

    before = f.sql(f"SELECT to_jsonb(e) FROM outbox_events e WHERE {due}")
    assert f.sql(f"SELECT status||'|'||attempt_count FROM outbox_events WHERE {due}") == 'native_pending|0'
    worker = App(f, binary, 'mixed-outbox', 'outbox-worker')
    with worker.resident() as proc:
        wait('mixed batch notification', lambda: f.sql(f"SELECT status||'|'||attempt_count FROM outbox_events"
                                                      f" WHERE operation_key='{key}'") == 'native_completed|1', proc=proc)
        assert f.sql(f"SELECT count(*) FROM operation_inbox WHERE operation_key='{key}'"
                     " AND runtime_engine='rust-publish-batch' AND status='completed'") == '1'
        assert f.sql(f"SELECT count(*) FROM workflow_events WHERE kind='publish.batch.finished'"
                     f" AND details->>'operation_key'='{key}'") == '1'
        # Same operation envelope, distinct delivery ID; repeat without a second receipt or notice.
        replay = str(uuid4())
        f.sql(f"""INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,
                    operation_key,status,available_at) SELECT '{replay}',event_type,aggregate_type,aggregate_id,
                    task_name,args_json,operation_key,'native_pending',now() FROM outbox_events
                    WHERE operation_key='{key}';""")
        wait('mixed batch replay', lambda: f.sql(f"SELECT status||'|'||attempt_count FROM outbox_events"
                                                f" WHERE id='{replay}'") == 'native_completed|0', proc=proc)
    assert f.sql(f"SELECT count(*) FROM operation_inbox WHERE operation_key='{key}'") == '1'
    assert f.sql(f"SELECT count(*) FROM workflow_events WHERE details->>'operation_key'='{key}'") == '1'
    assert f.sql(f"SELECT to_jsonb(e) FROM outbox_events e WHERE {due}") == before
    asset_check()
    print('PASS public CLI gates, scoped timeout/rollback, real Outbox notice and replay; due Cleanup and asset untouched')


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    env = {'PATH': PATH}
    if binary := os.environ.get('VIDEOROLL_C_TEST_BINARY'):
        env['VIDEOROLL_C_TEST_BINARY'] = str(Path(binary).resolve(strict=True))
    if len(sys.argv) == 1:
        os.execvpe('unshare', ['unshare', '-mn', '--', sys.executable, '-B', __file__,
                              os.readlink('/proc/self/ns/net')], env)
    namespace_check(env, sys.argv[1])
    with tempfile.TemporaryDirectory(prefix='vr-outbox-', dir='/tmp') as tmp:
        root = Path(tmp)
        env.update(HOME=tmp, TMPDIR=tmp)
        exe = root / 'settle'
        flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libpq'], env=env, text=True)
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-pthread', '-I', ROOT/'include',
                        ROOT/'src/app/error.c', ROOT/'src/infra/db/postgres.c',
                        ROOT/'src/services/publish_batch_settle.c', ROOT/'tests/publish_batch_settle.c',
                        *flags.split(), '-o', exe], cwd=root, env=env, check=True, timeout=45)
        f = Fixture(root, env)
        try:
            f.init()
            if binary:
                verify_public(f, env['VIDEOROLL_C_TEST_BINARY'])
            else:
                marker = secrets.token_hex(16)
                f.sql(f"CREATE TABLE vr_outbox_fixture(marker text PRIMARY KEY); INSERT INTO vr_outbox_fixture VALUES('{marker}')")

                def run(ids, mode="true", native="true", *, rollback=False):
                    fixture_env = dict(f.env, FIXTURE_DB=f.db, FIXTURE_MARKER=marker,
                                       VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=native,
                                       VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH=mode)
                    return subprocess.check_output([exe, *ids[:2]], env=fixture_env, text=True, timeout=8).strip()

                verify(f, run)
        finally:
            f.close()


if __name__ == '__main__':
    main()
