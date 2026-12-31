#!/usr/bin/env python3
"""Regression: real C roles and gate, private network and disposable PostgreSQL."""
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
from uuid import uuid4

from knowledge_canonical_get_differential import API_HEADER, Fixture, PATH, namespace_check
from outbox_publish_cleanup_isolated import scenario

GATE = Path(__file__).resolve().parents[1] / 'tools/cutover-queue-gate.py'


def wait_for(proc, check):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        assert proc.poll() is None, proc.returncode
        try:
            if check():
                return
        except ConnectionRefusedError:
            pass
        time.sleep(.1)
    raise AssertionError('worker or API readiness timeout')


def verify(f, binary):
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    runtime = f.root / 'empty'
    runtime.mkdir()
    env = dict(f.env, DATABASE_URL=f.db, VIDEOROLL_V2_BIND=f'127.0.0.1:{port}',
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root), VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime),
               VIDEOROLL_V2_INTERNAL_TOKEN=f.token, VIDEOROLL_V2_STANDALONE='true',
               VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true', VIDEOROLL_V2_C_PUBLISH_CLEANUP='true',
               VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER='true')

    def status():
        c = http.client.HTTPConnection('127.0.0.1', port, timeout=5)
        try:
            c.request('GET', '/api/v1/settings/dubbing', headers={API_HEADER: f.token})
            response = c.getresponse()
            assert response.status == 200
            return json.loads(response.read())['worker']
        finally:
            c.close()

    api = subprocess.Popen([binary, 'api'], env=env)
    try:
        wait_for(api, status)
        print('API only', status())
        assert status() == {'state': 'not_started', 'available': False}
        worker = subprocess.Popen([binary, 'dubbing-worker'], env=dict(env,
            VIDEOROLL_V2_YOUDUB_PYTHON=sys.executable, VIDEOROLL_V2_YOUDUB_BRIDGE=str(runtime / 'unused.py')))
        try:
            wait_for(worker, lambda: status()['available'])
            info = status()
            print('polling', info)
            assert info['pid'] == worker.pid and info['state'] == 'idle' and info['last_successful_poll_at']
        finally:
            worker.terminate()
            assert worker.wait(timeout=8) == 0
        assert not status()['available']
        f.sql("UPDATE app_settings SET updated_at=now()-interval '1 minute',"
              "value_json=value_json||'{\"state\":\"idle\"}' WHERE key LIKE 'runtime:dubbing:%'")
        assert status()['state'] == 'heartbeat_timeout' and not status()['available']
    finally:
        api.terminate()
        api.wait(timeout=8)

    def gate(expected):
        g = subprocess.run([sys.executable, GATE, binary, '--batch-finished', 'publish-batch-finished-worker',
                            '--cleanup', 'publish-cleanup-worker'], env=env, capture_output=True, text=True, timeout=12)
        report = json.loads(g.stdout)
        print('gate', g.returncode, report['ready'], report.get('blockers'))
        assert report['ready'] is expected and g.returncode == int(not expected)
        if not expected:
            assert report['blockers'][0]['eligibility'] == 'RECONCILE_REQUIRED'

    _, _, event = scenario(f)
    gate(True)
    f.sql(f"UPDATE outbox_events SET available_at=now()+interval '1 hour' WHERE id='{event}'")
    gate(True)
    f.sql(f"UPDATE outbox_events SET available_at=now(),attempt_count=2 WHERE id='{event}'")
    for _ in range(2):
        gate(False)
        tick = subprocess.check_output([binary, 'publish-cleanup-tick'], env=env, text=True, timeout=12)
        print(tick.strip())
        assert 'acknowledged: 0' in tick
        gate(False)  # consumer backoff cannot hide reconciliation evidence
        f.sql(f"UPDATE outbox_events SET available_at=now() WHERE id='{event}'")
    f.sql(f"UPDATE outbox_events SET attempt_count=0 WHERE id='{event}'")
    gate(False)  # resetting the attempt count alone does not release quarantine
    f.sql(f"UPDATE outbox_events SET last_error=NULL WHERE id='{event}'")
    f.sql(f"INSERT INTO app_settings(key) SELECT 'c.outbox.intent.'||operation_key FROM outbox_events WHERE id='{event}'")
    gate(False)
    f.sql("DELETE FROM app_settings WHERE key LIKE 'c.outbox.intent.%'")
    gate(True)
    assert 'acknowledged: 1' in subprocess.check_output([binary, 'publish-cleanup-tick'], env=env, text=True)
    gate(True)

    task, flow = uuid4(), uuid4()
    cfg = json.dumps({'parallel_youdub': True, 'auto_publish': False, 'dubbing': {'enabled': True}})
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','own','rendered','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{flow}','{task}',1,'running','publish','{cfg}');
        INSERT INTO operation_inbox(id,task_id,workflow_id,generation,stage,status,operation_key,request_json,max_attempts,runtime_engine)
        SELECT gen_random_uuid(),'{task}','{flow}',1,s,st,'vr2:{flow}:'||s||':1','{{}}',n,'rust-v2'
        FROM (VALUES ('render','succeeded',3),('dubbing','succeeded',2),('publish','pending',1))a(s,st,n);""")
    query = f"SELECT w.state,w.current_stage,p.status FROM vr2_workflows w JOIN operation_inbox p ON p.workflow_id=w.id AND p.stage='publish' WHERE w.id='{flow}'"
    assert f.sql(query) == 'running|publish|pending'
    proc = subprocess.Popen([binary, 'publish-worker'], env=dict(env, VIDEOROLL_V2_C_BILIBILI_WORKER='true',
                                                               VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI='true'))
    try:
        wait_for(proc, lambda: f.sql(query) == 'succeeded|cleanup|succeeded')
        print('combined', f.sql(query))
    finally:
        proc.terminate()
        assert proc.wait(timeout=8) == 0


if __name__ == '__main__':
    assert __debug__
    binary = Path(sys.argv[1]).resolve(strict=True)
    if len(sys.argv) == 2:
        os.execvp('unshare', ['unshare', '-n', '--', sys.executable, '-B', __file__, str(binary), os.readlink('/proc/self/ns/net')])
    with tempfile.TemporaryDirectory(prefix='vr-worker-') as td:
        env = {'HOME': td, 'PATH': PATH, 'LC_ALL': 'C'}
        namespace_check(env, sys.argv[2])
        fixture = Fixture(Path(td), env)
        try:
            fixture.init()
            verify(fixture, binary)
        finally:
            fixture.close()
