#!/usr/bin/env python3
"""Run with python3 -B outbox_batch_adopt_isolated.py. No external DB or broker.

Batch-only counterpart to rust/tests/outbox_dispatcher_isolated.py. Build the
three required translation units and test driver in a private directory.
"""
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check


ROOT = Path(__file__).resolve().parents[1]
NOTICE = 'subtitle_service.push_publish_workflow_event'
CLEANUP = 'subtitle_service.cleanup_task'


def seed(f):
    statements = []
    allowed = {}

    def add(case, state='succeeded', cleanup=False):
        t, b, e = (str(uuid4()) for _ in range(3))
        owner = 'python' if case == 'foreign' else 'rust'
        statements.append(f"""
            INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority,retry_count)
            VALUES('{t}','local','own','published','{owner}',0,0);
            INSERT INTO publish_batches(id,task_id,state,expected_targets,finished_at)
            VALUES('{b}','{t}','{state}','[{{"platform":"bilibili"}}]',now());""")
        if case in ('running', 'unknown', 'superseded'):
            statements.append(f"""INSERT INTO pipeline_runs(id,task_id,engine,workflow_name,state)
                VALUES(gen_random_uuid(),'{t}','hatchet','fixture','{case}');""")
        name = CLEANUP if cleanup else NOTICE
        kind = 'publish.cleanup' if cleanup else 'workflow.publish.finished'
        key = f'publish-cleanup:{b}' if cleanup else f'workflow-publish-finished:{b}:{state}'
        args = [t, b] if cleanup else [b, state, t]
        payload = {'args': args, 'queue': 'subtitle-control'}
        if case == 'bad_args':
            args[-1] = str(uuid4())
        if case == 'kwargs':
            payload['kwargs'] = {'unexpected': True}
        if case == 'superseded':
            payload['kwargs'] = {}
        if case == 'wrong_key':
            key += ':wrong'
        if case == 'other_queue':
            name = 'social_publisher.process_job'
        insert = f"""INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,
                args_json,operation_key,available_at) VALUES('{e}','{kind}','publish_batch','{b}',
                '{name}','{json.dumps(payload)}','{key}',now()+interval '24 hours');"""
        statements.append(insert)
        if case == 'duplicate':
            statements.append(insert.replace(e, str(uuid4())))
        if case in ('inbox', 'acknowledged'):
            status = 'completed' if case == 'acknowledged' else 'pending'
            statements.append(f"""INSERT INTO operation_inbox(id,operation_key,status,runtime_engine)
                VALUES(gen_random_uuid(),'{key}','{status}','python');""")
        changes = {'heartbeat': 'heartbeat_at=now()', 'error': "last_error='unknown'",
                   'infinite': "available_at='infinity'", 'attempted': 'attempt_count=1', 'lease': "lease_owner='fixture'",
                   'expired': "lease_until=now()-interval '1 day'", 'delivered': 'delivered_at=now()',
                   'acknowledged': "status='dispatched'", 'malformed': "aggregate_id='not-a-uuid'",
                   'unknown_delivery': "status='unknown'", 'wrong_kind': "event_type='fixture'"}
        if case in changes:
            statements.append(f"UPDATE outbox_events SET {changes[case]} WHERE id='{e}';")
        if case in ('safe', 'superseded'):
            allowed[e] = 'rust.publish.cleanup' if cleanup else 'rust.publish.batch_finished'

    add('safe')
    add('safe', 'failed')
    add('superseded', 'partial_failed')
    add('safe', cleanup=True)
    add('unsafe', 'failed', cleanup=True)
    add('unsafe', 'unknown')
    add('unsafe', 'active')
    for case in ('heartbeat', 'error', 'infinite', 'attempted', 'lease', 'expired', 'delivered', 'acknowledged', 'malformed',
                 'unknown_delivery', 'wrong_kind', 'inbox', 'duplicate', 'foreign', 'running',
                 'unknown', 'bad_args', 'kwargs', 'wrong_key', 'other_queue'):
        add(case)
    f.sql(''.join(statements))
    return allowed


def verify(f, exe, marker):
    def run(native='true', quiesced=True, lock=False):
        env = dict(f.env, VIDEOROLL_V2_C_OUTBOX_ADOPT='true', FIXTURE_DB=f.db, FIXTURE_MARKER=marker)
        if native is not None:
            env['VIDEOROLL_V2_NATIVE_OUTBOX_ONLY'] = native
        if quiesced:
            env['QUIESCED'] = '1'
        if lock:
            env['TEST_LOCK'] = '1'
        return subprocess.check_output([exe], env=env, text=True, timeout=8).strip()

    def snapshot():
        return json.loads(f.sql("""SELECT jsonb_build_object(
            'events',(SELECT jsonb_object_agg(id,to_jsonb(e)) FROM outbox_events e),
            'inbox',(SELECT jsonb_agg(i ORDER BY id) FROM operation_inbox i),
            'batches',(SELECT jsonb_agg(b ORDER BY id) FROM publish_batches b),
            'tasks',(SELECT jsonb_agg(t ORDER BY id) FROM tasks t))"""))

    f.sql(f"CREATE TABLE vr_outbox_fixture(marker text PRIMARY KEY);"
          f"INSERT INTO vr_outbox_fixture VALUES('{marker}')")
    allowed = seed(f)
    before = snapshot()
    for mode in (None, 'false', 'TRUE'):
        assert run(native=mode) == 'blocked'
    assert run(quiesced=False) == 'blocked'
    assert run(lock=True) == 'busy'
    # Force failure even if some notifications were already converted.
    f.sql("ALTER TABLE outbox_events ADD CONSTRAINT reject_cleanup CHECK(task_name<>'rust.publish.cleanup')")
    assert run() == 'rollback'
    f.sql('ALTER TABLE outbox_events DROP CONSTRAINT reject_cleanup')
    assert snapshot() == before
    assert run() == f'adopted:{len(allowed)}'
    after = snapshot()
    for event, name in allowed.items():
        before['events'][event].update(status='native_pending', task_name=name,
                                       updated_at=after['events'][event]['updated_at'])
    assert after == before
    assert run() == 'adopted:0'
    assert snapshot() == after
    print(f"PASS adopted={len(allowed)} untouched={len(after['events']) - len(allowed)} "
          "native-only quiesced NOWAIT rollback replay")


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    env = {'PATH': PATH}
    if len(sys.argv) == 1:
        os.execvpe('unshare', ['unshare', '-mn', '--', sys.executable, '-B', __file__,
                              os.readlink('/proc/self/ns/net')], env)
    namespace_check(env, sys.argv[1])
    with tempfile.TemporaryDirectory(prefix='vr-outbox-', dir='/tmp') as tmp:
        root = Path(tmp)
        env.update(HOME=tmp, TMPDIR=tmp)
        exe = root / 'adopt'
        flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'libpq'], env=env, text=True)
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-pthread', '-I', ROOT/'include',
                        ROOT/'src/app/error.c', ROOT/'src/infra/db/postgres.c',
                        ROOT/'src/services/outbox_batch_adopt.c', ROOT/'tests/outbox_batch_adopt.c',
                        *flags.split(), '-o', exe], cwd=root, env=env, check=True, timeout=45)
        f = Fixture(root, env)
        try:
            f.init()
            verify(f, exe, secrets.token_hex(16))
        finally:
            f.close()


if __name__ == '__main__':
    main()
