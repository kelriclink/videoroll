#!/usr/bin/env python3
"""Ordinary API-only binaries, synthetic P1 admission and unknown replay."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import contextlib
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
from threading import Barrier
import time
from uuid import UUID, uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check, request, stop

ACCOUNT = '11111111-1111-4111-8111-000000000099'
META = {'title': 'Fixture licensed video', 'typeid': 171, 'tags': ['fixture'], 'copyright': 1}
UNKNOWN = {'confirmed': False, 'verify_platform_before_retry': True, 'fixture': 'lost response'}
C_BUSY = (503, {'detail': 'task publishing or review service busy'})
TABLES = ('tasks', 'publish_batches', 'vr2_workflows', 'operation_inbox', 'publish_jobs', 'assets',
          'workflow_events', 'outbox_events', 'storage_objects', 'storage_object_refs', 'storage_workdirs',
          'vr2_publish_reviews', 'app_settings')


def snapshot(f):
    # Table names are constants; counts alone would miss resets of old rows.
    values = ','.join(
        f"'{name}',(SELECT COALESCE(jsonb_agg(to_jsonb(t) ORDER BY to_jsonb(t)), '[]') FROM {name} t)"
        for name in TABLES)
    return json.loads(f.sql('SELECT jsonb_build_object(' + values + ')'))


def seed(f, root, movie):
    task = str(uuid4())
    key = f'v2/render/{task}/p1.mp4'
    path = root / key
    path.parent.mkdir(parents=True)
    path.write_bytes(movie)
    digest = hashlib.sha256(movie).hexdigest()
    f.sql(f"""BEGIN;
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES ('{task}','local','authorized','rendered','rust');
        INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
        VALUES (gen_random_uuid(),'{task}','video_final','{key}','{digest}',{len(movie)}); COMMIT""")
    return task, key


@contextlib.contextmanager
def api(f, binary, label, storage):
    work = f.root / label
    work.mkdir()
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    env = {'PATH': PATH, 'LC_ALL': 'C', 'HOME': str(work), 'DATABASE_URL': f.db,
           'VIDEOROLL_V2_STORAGE_ROOT': str(storage), 'VIDEOROLL_V2_INTERNAL_TOKEN': f.token,
           'VIDEOROLL_V2_BIND': f'127.0.0.1:{port}', 'VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI': 'true',
           'VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH': 'false', 'VIDEOROLL_V2_ENABLE_SAU_PUBLISH': 'false',
           'VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH': 'false', 'VIDEOROLL_V2_NATIVE_OUTBOX_ONLY': 'false',
           'VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP': 'false', 'VIDEOROLL_V2_YT_DLP': '/bin/false'}
    trace = work / 'trace'
    argv = [str(binary), 'api']
    with (work / 'server.log').open('wb') as log:
        p = subprocess.Popen(['strace', '-ff', '-qq', '-s', '1024', '-e', 'trace=execve,execveat,connect',
                              '-o', str(trace), *argv], env=env, stdout=log, stderr=log, start_new_session=True)
        ready = False
        try:
            for _ in range(120):
                if p.poll() is not None:
                    break
                try:
                    if request(port, '/health')[0] == 200:
                        ready = True
                        break
                except (OSError, http.client.HTTPException):
                    pass
                time.sleep(.1)
            assert ready, f'{label}: ordinary API unavailable'
            yield port
        finally:
            stop((p, log, port, trace, argv), f, require_connect=ready)


def publish(f, port, task, key, discard=False):
    with contextlib.closing(http.client.HTTPConnection('127.0.0.1', port, timeout=15)) as c:
        payload = json.dumps({'platform': 'bilibili', 'account_id': ACCOUNT, 'meta': META, 'video_key': key})
        c.request('POST', f'/api/v1/tasks/{task}/actions/publish', payload,
                  {'x-videoroll-v2-internal-token': f.token, 'Content-Type': 'application/json'})
        r = c.getresponse()
        assert r.getheader('Location') is None
        if discard:
            assert r.status == 200, (r.status, r.read(65536))
            return None  # Do not read or use this job receipt.
        raw = r.read(65537)
        assert len(raw) <= 65536 and r.getheader('Content-Type').split(';')[0] == 'application/json'
        return r.status, json.loads(raw)


def validate(before, after, task, key):
    for name in set(TABLES) - {'tasks', 'publish_batches', 'vr2_workflows', 'operation_inbox', 'publish_jobs'}:
        assert before[name] == after[name], name
    old_tasks = [t for t in before['tasks'] if t['id'] != task]
    assert [t for t in after['tasks'] if t['id'] != task] == old_tasks
    row = next(t for t in after['tasks'] if t['id'] == task)
    assert row['status'] == 'publishing'
    added = {}
    for name, count in (('publish_batches', 1), ('vr2_workflows', 1), ('publish_jobs', 1), ('operation_inbox', 2)):
        seen = {r['id']: r for r in before[name]}
        assert {r['id']: r for r in after[name] if r['id'] in seen} == seen, name
        added[name] = [r for r in after[name] if r['id'] not in seen]
        assert len(added[name]) == count, name
    b, w, p = (added[name][0] for name in ('publish_batches', 'vr2_workflows', 'publish_jobs'))
    assert b['id'] == row['active_publish_batch_id'] == p['batch_id']
    target = {'key': f'bilibili:{ACCOUNT}', 'platform': 'bilibili', 'account_id': ACCOUNT}
    assert b['state'] == 'active' and b['expected_targets'] == [target] and not b['outcomes_json']
    assert b['finished_at'] is None and b['cleanup_enqueued_at'] is None
    assert p['task_id'] == w['task_id'] == b['task_id'] == task
    assert p['state'] == 'submitting' and p['platform'] == 'bilibili'
    assert p['account_id'] == p['bili_account_id'] == ACCOUNT
    assert p['operation_key'] == f"publish-job:{p['id']}" and p['lease_owner'] == 'rust-v2' and p['lease_until']
    assert not p['upload_active'] and p['upload_progress'] == 0
    assert all(p[c] is None for c in ('started_at', 'heartbeat_at', 'finished_at', 'aid', 'bvid', 'response_json'))
    assert w['state'] == 'running' and w['current_stage'] == 'publish' and w['generation'] == 1
    direct = w['configuration']['bilibili_direct_v1']
    assert direct['publish_job_id'] == p['id'] and direct['account_id'] == ACCOUNT
    assert direct['parts'] == [{'key': key, 'kind': 'video_final', 'title': ''}]
    inbox = {r['runtime_engine']: r for r in added['operation_inbox']}
    stage, fence = inbox['rust-v2'], inbox['python']
    assert stage['task_id'] == task and stage['workflow_id'] == w['id']
    assert stage['stage'] == 'publish' and stage['status'] == 'pending' and stage['max_attempts'] == 1
    assert stage['generation'] == 1 and stage['operation_key'] == f"vr2:{w['id']}:publish:1"
    assert stage['lease_owner'] is None and stage['lease_until'] is None
    assert fence['status'] == 'processing' and fence['operation_key'] == p['operation_key']
    assert fence['lease_owner'] == 'rust-v2' and fence['lease_until'] == p['lease_until']
    for op in (stage, fence):
        assert op['attempt_count'] == 0 and op['lease_token'] is None and op['started_at'] is None
    return str(UUID(p['id']))


def receipt(job, state='submitting', response=None):
    return 200, {'platform': 'bilibili', 'job_id': job, 'state': state, 'aid': None, 'bvid': None, 'response': response}


def mark_fixture_unknown(f, task, job):
    # Post-admission synthetic history, not an invocation of a sender or quarantine.
    details = json.dumps(UNKNOWN)
    f.sql(f"""BEGIN;
        UPDATE publish_jobs SET state='unknown',started_at='2025-01-02T00:00:00Z',finished_at=now(),
          response_json='{details}',lease_owner=NULL,lease_until=NULL WHERE id='{job}';
        UPDATE operation_inbox SET status='completed',result_json='{details}',completed_at=now(),
          lease_owner=NULL,lease_until=NULL WHERE operation_key='publish-job:{job}';
        UPDATE operation_inbox SET status='unknown',started_at='2025-01-02T00:00:00Z'
          WHERE task_id='{task}' AND stage='publish';
        UPDATE vr2_workflows SET state='unknown' WHERE task_id='{task}';
        UPDATE tasks SET status='failed',error_code='PUBLISH_OUTCOME_UNKNOWN' WHERE id='{task}'; COMMIT""")


def verify(f, bins, root, movie):
    f.sql(f"""INSERT INTO accounts(id,platform,name,is_active,secrets_encrypted,rotated_at)
        VALUES ('{ACCOUNT}','bilibili','fixture-only',true,
          'dbplain:v1:SESSDATA=synthetic; bili_jct=1234567890123456','2025-01-01Z');
        INSERT INTO app_settings(key,value_json,version) VALUES
        ('publish.review.settings','{{"enabled":false,"blocked_words":[],"ai_rules":""}}',1),
        ('publish.platforms','{{"bilibili":true}}',1)""")
    for first, second in [('rust', 'c'), ('c', 'rust')]:
        task, key = seed(f, root, movie)
        before = snapshot(f)
        with api(f, bins[first], f'{first}-first', root) as port:
            publish(f, port, task, key, discard=True)
        committed = snapshot(f)
        job = validate(before, committed, task, key)
        with api(f, bins[second], f'{second}-after-{first}', root) as port:
            assert publish(f, port, task, key) == receipt(job)
            assert snapshot(f) == committed
            mark_fixture_unknown(f, task, job)
            unknown = snapshot(f)
            assert publish(f, port, task, key) == receipt(job, 'unknown', UNKNOWN)
            assert snapshot(f) == unknown
        with api(f, bins[first], f'{first}-restarted', root) as port:
            assert publish(f, port, task, key) == receipt(job, 'unknown', UNKNOWN)
            assert snapshot(f) == unknown
        print(f'PASS {first}-first discarded receipt, switch to {second}, unknown replay on both', flush=True)

    with api(f, bins['rust'], 'rust-concurrent', root) as rust, api(f, bins['c'], 'c-concurrent', root) as c:
        for mode, trigger in [('late insert', 'CREATE TRIGGER fixture_reject BEFORE INSERT ON operation_inbox'),
                              ('commit', 'CREATE CONSTRAINT TRIGGER fixture_reject AFTER INSERT ON operation_inbox DEFERRABLE INITIALLY DEFERRED')]:
            for first, second in [(rust, c), (c, rust)]:
                task, key = seed(f, root, movie)
                before = snapshot(f)
                f.sql('''CREATE FUNCTION fixture_reject() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.runtime_engine='python' AND NEW.operation_key LIKE 'publish-job:%'
                    THEN RAISE EXCEPTION 'fixture rejected recovery fence'; END IF; RETURN NEW; END $$; '''
                    + trigger + ' FOR EACH ROW EXECUTE FUNCTION fixture_reject()')
                try:
                    failed = publish(f, first, task, key)
                    assert snapshot(f) == before
                    assert failed == (500, {'detail': 'internal server error'}), (mode, first == rust, failed)
                finally:
                    f.sql('DROP TRIGGER fixture_reject ON operation_inbox; DROP FUNCTION fixture_reject()')
                got = publish(f, second, task, key)
                job = validate(before, snapshot(f), task, key)
                assert got == receipt(job)
            print(f'PASS {mode} definite rollback in both APIs, then cross-implementation retry', flush=True)

        task, key = seed(f, root, movie)
        before = snapshot(f)
        start = Barrier(8, timeout=5)

        def attempt(i):
            start.wait()
            return publish(f, (rust, c)[i % 2], task, key)

        with ThreadPoolExecutor(8) as pool:
            replies = list(pool.map(attempt, range(8)))
        committed = snapshot(f)
        expected = receipt(validate(before, committed, task, key))
        busy = 0
        for i, reply in enumerate(replies):
            if i % 2 and reply == C_BUSY:
                busy += 1
            else:
                assert reply == expected, (i, reply)
        assert busy < 4, replies  # C also admitted at least one concurrent request.
        for _ in range(busy):
            assert publish(f, c, task, key) == expected
            assert snapshot(f) == committed
        print(f'PASS 8-way ordinary HTTP admission: {8 - busy} matching receipts, {busy} C busy retries; one ledger',
              flush=True)
    assert not snapshot(f)['outbox_events']
    assert all((root / row['storage_key']).read_bytes() == movie for row in snapshot(f)['assets'])


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    p = argparse.ArgumentParser()
    p.add_argument('--parent-netns', required=True)
    p.add_argument('--parent-mntns', required=True)
    for name in ('rust', 'c'):
        p.add_argument(f'--{name}', type=Path, required=True)
        p.add_argument(f'--{name}-sha256', required=True)
    a = p.parse_args()
    assert os.readlink('/proc/self/ns/mnt') != a.parent_mntns
    bins = {name: getattr(a, name).resolve(strict=True) for name in ('rust', 'c')}
    assert len(set(bins.values())) == 2
    for name, path in bins.items():
        with path.open('rb') as stream:
            assert hashlib.file_digest(stream, 'sha256').hexdigest() == getattr(a, name + '_sha256')
        assert os.access(path, os.X_OK)
    with tempfile.TemporaryDirectory(prefix='vr-bili-http-') as tmp:
        root = Path(tmp)
        env = {'PATH': PATH, 'LC_ALL': 'C', 'HOME': str(root)}
        namespace_check(env, a.parent_netns)
        clip = root / 'p1.mp4'
        subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-nostdin', '-f', 'lavfi',
                        '-i', 'color=c=black:s=64x64:d=0.5', '-an', '-c:v', 'mpeg4', str(clip)],
                       env=env, check=True, timeout=15)
        storage = root / 'storage'
        storage.mkdir()
        f = Fixture(root, env)
        try:
            f.init()
            verify(f, bins, storage, clip.read_bytes())
        finally:
            f.close()
    print('PASS traced API-only exec, private PostgreSQL connections and unchanged synthetic media', flush=True)


if __name__ == '__main__':
    main()
