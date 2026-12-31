#!/usr/bin/env python3
"""Real HTTP controls and default workers, loopback only and disposable PG18."""
from concurrent.futures import ThreadPoolExecutor, as_completed
from contextlib import ExitStack, contextmanager
from http.client import HTTPConnection
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, ROOT, namespace_check


def wait_for(predicate, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.1)
    raise AssertionError('condition did not become true')


@contextmanager
def locked(db, task=None):
    statement = (f"SELECT 'held' FROM tasks WHERE id='{task}' FOR UPDATE" if task else
                 "LOCK TABLE task_media_summary IN ACCESS EXCLUSIVE MODE; SELECT 'held'")
    with subprocess.Popen(db.docker('exec', '-i', db.container, 'psql', '-U', 'postgres',
                                    '-XAtq', '-v', 'ON_ERROR_STOP=1'), env=db.env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0) as holder:
        try:
            holder.stdin.write(f"BEGIN; {statement};\n".encode())
            assert select.select([holder.stdout], [], [], 5)[0] and holder.stdout.readline() == b'held\n'
            yield
        finally:
            holder.stdin.close()
            assert holder.wait(timeout=5) == 0


def controls(db, f):
    task = uuid4()
    db.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','own','downloaded','rust')""")
    state = f"SELECT status,stopped_status FROM tasks WHERE id='{task}'"
    waiting = """SELECT count(*) FROM pg_stat_activity WHERE application_name='videoroll-c-backend'
        AND wait_event_type='Lock' AND query LIKE '%FOR UPDATE%'"""
    single = f'/api/v1/tasks/{task}/actions/'
    bulk = '/api/v1/tasks/actions/'
    api = f.start(f.C, db.root, db.db)
    port = api[2]
    try:
        with ThreadPoolExecutor(max_workers=21) as pool:
            for prefix, action, expected in [(single, 'stop', 'canceled|downloaded'),
                                              (single, 'resume', 'downloaded|'),
                                              (bulk, 'stop_all', 'canceled|downloaded'),
                                              (bulk, 'resume_stopped', 'downloaded|')]:
                with locked(db, task):
                    control = pool.submit(f.request, port, prefix + action, 'POST')
                    wait_for(lambda: db.sql(waiting) == '1', timeout=3)
                    start = time.monotonic()
                    assert pool.submit(f.request, port, '/health').result(timeout=1)[0] == 200
                    elapsed = (time.monotonic() - start) * 1000
                    assert not control.done() and db.sql(waiting) == '1'
                status, body = control.result(timeout=3)
                assert status == 200 and db.sql(state) == expected, (status, body, db.sql(state))
                if prefix == bulk:
                    assert body == {'matched_count': 1, 'changed_count': 1}, body
                else:
                    assert body['id'] == str(task) and body['status'].lower() == expected.split('|')[0], body
                print(f'PASS {action}: /health {elapsed:.1f} ms while PG lock held; {expected}', flush=True)
            assert f.request(port, single + 'resume', 'POST')[0] == 409
            assert f.request(port, f'/api/v1/tasks/{uuid4()}/actions/stop', 'POST')[0] == 404
            # A disconnect while blocked on the initial SELECT must release
            # the transaction. A disconnect during readback cannot undo COMMIT.
            readback = """SELECT count(*) FROM pg_stat_activity WHERE application_name='videoroll-c-backend'
                AND wait_event_type='Lock' AND query LIKE 'SELECT (to_jsonb(task)%'"""
            for lock_task, query, expected in [(task, waiting, 'downloaded|'), (None, readback, 'canceled|downloaded')]:
                with locked(db, lock_task):
                    client = HTTPConnection('127.0.0.1', port, timeout=3)
                    try:
                        client.request('POST', single + 'stop', b'{}',
                                       {'x-videoroll-v2-internal-token': f.TOKEN, 'Content-Type': 'application/json'})
                        wait_for(lambda: db.sql(query) == '1', timeout=3)
                        assert db.sql(state) == expected
                        assert pool.submit(f.request, port, '/health').result(timeout=1)[0] == 200
                    finally:
                        client.close()
                    wait_for(lambda: db.sql(query) == '0', timeout=3)
                assert db.sql(state) == expected
            assert f.request(port, single + 'resume', 'POST')[0] == 200
            print('PASS disconnect: pre-write rollback, committed stop survives canceled readback', flush=True)
            # Four executing and sixteen queued. No rejected or timed-out stop
            # may silently run later when we release the row.
            with locked(db, task):
                pending = [pool.submit(f.request, port, single + 'stop', 'POST') for _ in range(21)]
                first = next(as_completed(pending, timeout=3))
                assert first.result()[0] == 503
                assert f.request(port, '/health')[0] == 200
                for future in pending:
                    if future is not first:
                        status, body = future.result(timeout=8)
                        assert status == 504 and 'check task state' in body['detail'], (status, body)
                wait_for(lambda: db.sql(waiting) == '0')
            assert db.sql(state) == 'downloaded|'
            assert f.request(port, single + 'stop', 'POST')[0] == 200
            assert f.request(port, single + 'stop', 'POST')[0] == 200
            assert db.sql(state) == 'canceled|downloaded'
            print('PASS DB lane: 20 deadlines, one 503, no late write, subsequent stop idempotent', flush=True)
            with locked(db, task):
                pending = [pool.submit(f.request, port, single + 'resume', 'POST') for _ in range(6)]
                wait_for(lambda: int(db.sql(waiting)) > 0, timeout=3)
                api[0].terminate()
                assert api[0].wait(timeout=4) == 0
                wait_for(lambda: db.sql(waiting) == '0')
            assert db.sql(state) == 'canceled|downloaded'
            print('PASS SIGTERM while controls wait: released locks, no pending resume', flush=True)
    finally:
        f.stop(api)


def subtitles(db, smoke):
    from subtitle_external_tick import Whisper, fixture, setting, seed, TRANSCRIPT
    f = smoke.f
    with ExitStack() as stack:
        server = stack.enter_context(ThreadingHTTPServer(('127.0.0.1', 0), Whisper))
        started, release = threading.Event(), threading.Event()

        def hold_asr():
            started.set()
            release.wait(timeout=20)

        server.requests, server.replies, server.on_request = [], [(200, TRANSCRIPT)], hold_asr
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        stack.callback(thread.join, 5)
        stack.callback(server.shutdown)
        stack.callback(release.set)
        setting('subtitle.auto_profile', {'auto_dub_p2': False, 'auto_publish': False})
        setting('subtitle.asr', {'default_engine': 'external-whisper', 'default_model': 'large-v3',
                                'external_whisper': {'base_url': f'http://127.0.0.1:{server.server_port}/v1'}})
        setting('workflow.global_pause', {'paused': False})
        media = db.root / 'sample.mp4'
        subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'testsrc2=s=320x180:d=3',
                        '-f', 'lavfi', '-i', 'sine=frequency=440:duration=3', '-c:a', 'aac', '-shortest',
                        '-c:v', 'libx264', '-threads', '1', str(media)], check=True, timeout=15)
        crashed = fixture(db.root, media)[2]
        db.sql(f"UPDATE operation_inbox SET max_attempts=1 WHERE id='{crashed}'")
        env = dict(f.env_for(db.root, db.db), SUBTITLE_EXTERNAL_WHISPER_API_KEY='fixture', VIDEOROLL_C_ASR_VAD='0')
        with subprocess.Popen([f.C, 'subtitle-worker'], env=env) as proc:
            try:
                assert started.wait(timeout=15), proc.poll()
                assert db.sql(f"""SELECT j.status,j.attempt_count,s.status,s.lease_owner=j.lease_token::text
                    FROM operation_inbox j JOIN subtitle_jobs s USING(id) WHERE j.id='{crashed}'""") == 'running|1|running|t'
            finally:
                proc.kill()
                assert proc.wait(timeout=5) == -signal.SIGKILL
                release.set()
        # Advance both leases instead of waiting several minutes. Include a
        # crash before mirror creation, queued exhaustion and unrelated live work.
        expired = seed(state='running', attempts=1, until="now()-interval '1 day'")[2]
        queued = seed(attempts=1)[2]
        foreign = seed(state='running', attempts=1, until="now()-interval '1 day'")[2]
        stale = seed(attempts=1, workflow_generation=2)[2]
        db.sql(f"""UPDATE operation_inbox SET lease_until=now()-interval '1s' WHERE id='{crashed}';
            UPDATE subtitle_jobs SET lease_until=now()-interval '1s' WHERE id='{crashed}';
            INSERT INTO subtitle_jobs(id,task_id,status,operation_key)
                SELECT id,task_id,'queued',operation_key FROM operation_inbox WHERE id='{queued}';
            INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until)
                SELECT id,task_id,'running',operation_key,'other',now()+interval '1 hour'
                FROM operation_inbox WHERE id='{foreign}'""")
        protected = f"""SELECT to_jsonb(j),to_jsonb(s),to_jsonb(w),to_jsonb(t) FROM operation_inbox j
            JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id
            LEFT JOIN subtitle_jobs s ON s.id=j.id WHERE j.id IN ('{foreign}','{stale}') ORDER BY j.id"""
        before = db.sql(protected)
        server.replies.append((200, TRANSCRIPT))
        normal = fixture(db.root, media)[2]
        workers = {}
        for name, settings in smoke.WORKERS.items():
            workers[name] = subprocess.Popen([f.C, name], env={**env, **settings})
            stack.callback(smoke.stop_worker, workers, name)
        wait_for(lambda: db.sql(f"SELECT status FROM operation_inbox WHERE id='{normal}'") == 'succeeded', timeout=20)
        smoke.check_live(workers)
        assert db.sql(protected) == before
        assert len(server.requests) == 2
        assert db.sql(f"""SELECT count(*) FROM operation_inbox j JOIN vr2_workflows w ON w.id=j.workflow_id
            JOIN tasks t ON t.id=j.task_id LEFT JOIN subtitle_jobs s ON s.id=j.id
            WHERE j.id IN ('{crashed}','{queued}','{expired}') AND j.status='failed' AND w.state='failed'
            AND t.status='failed' AND j.lease_token IS NULL AND j.lease_until IS NULL AND j.attempt_count=1
            AND (j.id='{expired}' OR (s.status='failed' AND s.lease_owner IS NULL AND s.lease_until IS NULL))
            AND 1=(SELECT count(*) FROM workflow_events e WHERE e.job_id=j.id AND kind='job.failed_attempt'
                   AND details->>'reason'='lease_attempt_budget_exhausted')""") == '3'
        print('PASS five roles after SIGKILL: 3 exhausted failed once, foreign/stale unchanged, next subtitle succeeded', flush=True)


def main():
    assert __debug__
    binary = Path(sys.argv[1]).resolve(strict=True)
    if len(sys.argv) == 2:
        os.execvp('unshare', ['unshare', '-n', '--', sys.executable, '-B', __file__, str(binary),
                              os.readlink('/proc/self/ns/net')])
    os.environ['VIDEOROLL_C_TEST_BINARY'] = str(binary)
    sys.path.insert(0, str(ROOT / 'deploy/c'))
    import smoke
    with tempfile.TemporaryDirectory(prefix='vr-deploy-') as td:
        env = {'HOME': td, 'PATH': PATH, 'LC_ALL': 'C'}
        namespace_check(env, sys.argv[2])
        db = Fixture(Path(td), env)
        try:
            db.init()
            smoke.f.CONTAINER = db.container
            smoke.f.sql = db.sql
            controls(db, smoke.f)
            subtitles(db, smoke)
        finally:
            db.close()


if __name__ == '__main__':
    main()
