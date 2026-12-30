#!/usr/bin/env python3
"""Native outbox dispatch with migrated PostgreSQL on a private Unix socket."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import secrets
import signal
import subprocess
import sys
import tempfile
import time
from uuid import UUID, uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check

ROOT = Path(__file__).resolve().parents[1]


def verify(f, exe, marker):
    def run(mode="true", *args):
        env = dict(f.env, FIXTURE_DB=f.db, FIXTURE_MARKER=marker)
        if mode is not None:
            env['VIDEOROLL_V2_NATIVE_OUTBOX_ONLY'] = mode
        return subprocess.check_output([exe, *args], env=env, text=True, timeout=30).splitlines()

    def ids(i):
        return tuple(str(UUID(int=i * 10 + j)) for j in range(1, 6))

    def notification(i, *, mode="valid", when="-1 hour"):
        t, b, e, j, w = ids(i)
        key = f"workflow-publish-finished:{b}:succeeded"
        body = {'args': [b, 'succeeded', t]}
        if mode == "invalid":
            body['kwargs'] = {'synthetic_invalid': True}
        return f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count)
            VALUES('{t}','local','own','canceled','rust',0,0);
          INSERT INTO publish_batches(id,task_id,state) VALUES('{b}','{t}','succeeded');
          INSERT INTO publish_jobs(id,task_id,batch_id,platform,state)
            VALUES('{j}','{t}','{b}','bilibili','failed');
          INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
            VALUES('{w}','{t}',1,'canceled','publish','{{"bilibili_auto_job_id":"{j}"}}');
          INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,
                                    status,available_at)
            VALUES('{e}','workflow.publish.finished','publish_batch','{b}','rust.publish.batch_finished',
                   '{json.dumps(body)}','{key}','native_pending',now()+interval '{when}');"""

    def unrelated(i, name, status, target):
        return f"""INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,operation_key,
                                              status,available_at)
            VALUES('{ids(i)[2]}','unrelated','publish_batch','{target}','{name}','unrelated:{i}',
                   '{status}',now()-interval '1 day');"""

    def snapshot(where='true'):
        return json.loads(f.sql(f"""SELECT COALESCE(jsonb_object_agg(id,to_jsonb(e)),'{{}}')
                                     FROM outbox_events e WHERE {where}"""))

    def business_state():
        return f.sql("""SELECT jsonb_build_object(
            'tasks',(SELECT jsonb_agg(t ORDER BY id) FROM tasks t),
            'jobs',(SELECT jsonb_agg(j ORDER BY id) FROM publish_jobs j),
            'batches',(SELECT jsonb_agg(b ORDER BY id) FROM publish_batches b),
            'workflows',(SELECT jsonb_agg(w ORDER BY id) FROM vr2_workflows w))""")

    f.sql(f"CREATE TABLE vr_outbox_dispatch_fixture(marker text PRIMARY KEY);"
          f"INSERT INTO vr_outbox_dispatch_fixture VALUES('{marker}')")
    invalid = list(range(1, 35))
    target = 35
    future = 36
    f.sql(''.join(notification(i, mode="invalid") for i in invalid) + notification(target) +
          notification(future, when="1 day") + ''.join(
              unrelated(i, name, status, parent) for i, name, status, parent in (
                  (101, 'rust.publish.batch_finished', 'pending', ids(target)[1]),
                  (102, 'rust.publish.batch_finished', 'native_running', ids(target)[1]),
                  (103, 'rust.publish.batch_finished', 'native_pending', 'fixture-orphan'),
                  (104, 'rust.publish.cleanup', 'native_pending', ids(target)[1]),
                  (105, 'rust.render.dubbing_failed', 'native_pending', ids(target)[1]),
                  (106, 'social_publisher.process_job', 'native_pending', ids(target)[1]),
                  (107, 'rust.publish.batch_finished.inexact', 'native_pending', ids(target)[1]),
                  (108, 'subtitle_service.push_publish_workflow_event', 'pending', ids(target)[1]),
              )))
    state = business_state()
    before = snapshot()
    for mode in (None, 'false', 'TRUE'):
        assert run(mode) == ['blocked']
    assert run('true', 'stop') == ['idle']
    assert before == snapshot()
    assert run() == ['ack']  # Due entries share one availability timestamp across the page boundary.
    after = snapshot()
    changed = {e for e in before if before[e] != after[e]}
    assert changed == {ids(i)[2] for i in (*invalid, target)}
    for i in invalid:
        e = ids(i)[2]
        row = after[e]
        assert row['status'] == 'native_pending' and row['delivered_at'] is None
        assert row['available_at'] > before[e]['available_at'] and row['last_error']
    e = ids(target)[2]
    assert after[e]['status'] == 'native_completed' and after[e]['attempt_count'] == 1
    assert business_state() == state
    assert run() == ['idle'] and snapshot() == after

    # Permanently failing the first 65 legitimate candidates must neither create
    # partial receipts nor make a later candidate unreachable. The second call
    # reuses the same dispatcher thread instead of restarting a poisoned prefix.
    rejected = list(range(200, 265))
    later = 265
    f.sql(''.join(map(notification, (*rejected, later))) +
          f"ALTER TABLE outbox_events ADD CONSTRAINT fixture_fail_ack CHECK ("
          f"NOT (id BETWEEN '{ids(rejected[0])[2]}' AND '{ids(rejected[-1])[2]}' "
          "AND status='native_completed'));")
    rejected_ids = f"id BETWEEN '{ids(rejected[0])[2]}' AND '{ids(rejected[-1])[2]}'"
    rows = snapshot(rejected_ids)
    assert run('true', 'twice') == ['error', 'error+ack']
    assert rows == snapshot(rejected_ids)
    assert snapshot()[ids(later)[2]]['status'] == 'native_completed'
    assert f.sql('SELECT count(*) FROM operation_inbox') == '2'
    assert f.sql('SELECT count(*) FROM workflow_events') == '2'
    f.sql(f"UPDATE outbox_events SET available_at=now()+interval '1 day' WHERE {rejected_ids}")

    # Two loops can choose the same candidate concurrently; exactly one of
    # two duplicate envelopes writes a receipt and workflow notification.
    race = 400
    duplicate = str(uuid4())
    event = ids(race)[2]
    f.sql(notification(race) + f"""INSERT INTO outbox_events
          (id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status,available_at)
        SELECT '{duplicate}',event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status,
               available_at+interval '1 second' FROM outbox_events WHERE id='{event}';""")
    state = business_state()
    with ThreadPoolExecutor(max_workers=4) as threads:
        outcomes = sorted(outcome for tick in threads.map(lambda _: run(), range(4)) for outcome in tick)
    assert outcomes == ['ack', 'ack', 'idle', 'idle'], outcomes
    rows = snapshot(f"id IN ('{event}','{duplicate}')")
    assert {row['status'] for row in rows.values()} == {'native_completed'}
    assert rows[event]['attempt_count'] == 1 and rows[duplicate]['attempt_count'] == 0
    assert business_state() == state
    assert f.sql('SELECT count(*) FROM operation_inbox') == '3'
    assert f.sql('SELECT count(*) FROM workflow_events') == '3'
    print('PASS gate, stop, allowlist, orphan/future preserve, keyset deferrals, 64-attempt cap, resume, rollback, concurrent duplicate')

    binary = os.environ.get('VIDEOROLL_C_TEST_BINARY')
    if not binary:
        return
    earlier = snapshot()
    later = 500
    f.sql(notification(later))
    event = ids(later)[2]
    env = dict(f.env, DATABASE_URL=f.db, VIDEOROLL_V2_STORAGE_ROOT=str(f.root),
               VIDEOROLL_V2_INTERNAL_TOKEN=f.token, VIDEOROLL_V2_STANDALONE='true',
               VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true', VIDEOROLL_V2_C_OUTBOX_WORKER='true')
    for gate in ('STANDALONE', 'NATIVE_OUTBOX_ONLY', 'C_OUTBOX_WORKER'):
        p = subprocess.run([binary, 'outbox-worker'], env=dict(env, **{'VIDEOROLL_V2_'+gate: 'false'}),
                           text=True, capture_output=True, timeout=5)
        assert p.returncode == 2 and 'standalone native-only mode' in p.stderr, p.stderr
    def until(predicate, timeout=15):
        deadline = time.monotonic()+timeout
        while time.monotonic()<deadline:
            if value := predicate():
                return value
            time.sleep(.15)
        raise AssertionError('outbox worker condition timed out')
    with subprocess.Popen([binary, 'outbox-worker'], env=env, stderr=subprocess.PIPE, text=True) as p:
        try:
            until(lambda: snapshot(f"id='{event}'")[event]['status']=='native_completed')
            name = "application_name='videoroll-c-backend' AND state='idle'"
            pid = int(until(lambda: f.sql('SELECT pid FROM pg_stat_activity WHERE '+name)))
            assert f.sql(f'SELECT pg_terminate_backend({pid})') == 't'
            until(lambda: f.sql(f'SELECT pid FROM pg_stat_activity WHERE {name} AND pid<>{pid}'))
            after = 501
            f.sql(notification(after))
            event2 = ids(after)[2]
            until(lambda: snapshot(f"id='{event2}'")[event2]['status']=='native_completed')
            p.send_signal(signal.SIGINT)
            assert p.wait(timeout=5) == 0
        except BaseException as exc:
            if p.poll() is None:
                p.kill()
            exc.add_note(p.communicate(timeout=5)[1])
            raise
    final = snapshot()
    assert {key: final[key] for key in earlier} == earlier
    assert f.sql('SELECT count(*) FROM operation_inbox') == '5'
    assert f.sql('SELECT count(*) FROM workflow_events') == '5'
    print('PASS public outbox role gates, allowlist, reconnect and graceful stop')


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
    with tempfile.TemporaryDirectory(prefix='vr-outbox-dispatch-', dir='/tmp') as tmp:
        root = Path(tmp)
        env.update(HOME=tmp, TMPDIR=tmp)
        exe = root / 'dispatch'
        flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libpq'], env=env, text=True)
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-pthread', '-I', ROOT/'include',
                        ROOT/'src/app/error.c', ROOT/'src/infra/db/postgres.c',
                        ROOT/'src/services/outbox_batch_finished.c', ROOT/'src/services/outbox_dispatch_native.c',
                        ROOT/'tests/outbox_dispatch_native.c', *flags.split(), '-o', exe],
                       cwd=root, env=env, check=True, timeout=45)
        f = Fixture(root, env)
        try:
            f.init()
            verify(f, exe, secrets.token_hex(16))
        finally:
            f.close()


if __name__ == '__main__':
    main()
