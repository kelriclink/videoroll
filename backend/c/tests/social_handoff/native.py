#!/usr/bin/env python3
"""Networkless PG18, loopback HMAC peer, real C worker and synthetic SAU executable."""
import argparse
import fcntl
import json
import os
import pwd
import shutil
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from uuid import uuid4

from isolated import Fixture, PATH, namespace_check, seed, snapshot


def handoff(db, binary):
    db.sql('''CREATE TABLE fixture(marker text, intent uuid, path text, expected jsonb);
        INSERT INTO app_settings(key,value_json,version) VALUES
          ('publish.platforms','{"douyin":true,"kuaishou":true,"xiaohongshu":true}',1),
          ('workflow.global_pause','{"paused":false}',1)
        ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json;''')
    calls = []

    class Sidecar(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            data = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            calls.append((self.path, self.headers.get('x-videoroll-internal-token'), data,
                          self.headers.get('Content-Type'), snapshot(db)[0]))
            if mode == 'disconnect':
                return
            self.send_response(307 if mode == 'redirect' else 200)
            if mode == 'redirect':
                self.send_header('Location', '/unexpected')
            self.end_headers()
            self.wfile.write(json.dumps(dict(job_id=job, platform=platform,
                                             state=mode, external_id='proof')).encode())

    env = dict(db.env, DATABASE_URL=db.db, INTERNAL_API_SECRET=db.secret,
               VIDEOROLL_V2_INTERNAL_TOKEN=db.token, VIDEOROLL_V2_STORAGE_ROOT=str(db.root),
               VIDEOROLL_V2_SAU_STORAGE_ROOT=str(db.root), VIDEOROLL_V2_ENABLE_SAU_PUBLISH='true',
               VIDEOROLL_V2_SOCIAL_PUBLISHER_URL='http://127.0.0.1:18087')
    with HTTPServer(('127.0.0.1', 18087), Sidecar) as peer:
        thread = threading.Thread(target=peer.serve_forever, daemon=True)
        thread.start()
        try:
            for platform, mode, expected in [('douyin', 'published', 'published'),
                                             ('xiaohongshu', 'queued', 'accepted'),
                                             ('kuaishou', 'disconnect', 'unknown'),
                                             ('douyin', 'redirect', 'unknown')]:
                calls.clear()
                seed(db, platform=platform)
                job = str(uuid4())
                original = json.loads(db.sql('SELECT expected FROM fixture'))
                for gate in ('false', 'true', 'true'):
                    subprocess.run([binary, 'social-reconcile-tick'], check=True, timeout=15,
                                   env=dict(env, VIDEOROLL_C_SAU_HANDOFF=gate), stdout=subprocess.PIPE)
                    if gate == 'false':
                        assert not calls and snapshot(db)[0] == 'queued'
                assert calls == [(f'/sau/{platform}/publish', db.hmac, original,
                                  'application/json', 'dispatching')], (mode, len(calls))
                row = snapshot(db)
                assert row[0] == expected and row[9] == (0 if mode == 'published' else 2), row
        finally:
            peer.shutdown()
            thread.join()
    print('PASS real HMAC POST, durable claim, scoped release, no redirect/replay after disconnect')


def check(db, binary):
    user = pwd.getpwnam('nobody')
    db.root.chmod(0o711)
    runtime = db.root / 'runtime'
    runtime.mkdir(mode=0o755)
    runtime.chmod(0o755)
    binary = Path(shutil.copyfile(binary, runtime / 'videoroll-c'))
    binary.chmod(0o755)
    cookies = runtime / 'cookies'
    cookies.mkdir(mode=0o700)
    os.chown(cookies, user.pw_uid, user.pw_gid)
    cli = runtime / 'sau'
    cli.write_text('''#!/usr/bin/python3
import os, sys, pathlib, json, time
_, platform, action, opt, name = sys.argv
assert action == 'check' and opt == '--account'
assert 'DATABASE_URL' not in os.environ and 'INTERNAL_API_SECRET' not in os.environ
assert os.environ['PYTHONPATH'] == os.getcwd()
path = pathlib.Path('cookies') / f'{platform}_{name}.json'
assert path.stat().st_mode & 0o777 == 0o600
assert json.loads(path.read_text()) == {'cookies': [], 'origins': []}
if name == 'timeout': time.sleep(30)
if name == 'invalid': sys.exit(1)
path.write_text('not JSON' if name == 'bad' else '{"cookies":[],"refreshed":true}')
''')
    cli.chmod(0o755)
    env = dict(db.env, DATABASE_URL=db.db, INTERNAL_API_SECRET=db.secret,
               VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK='true', SAU_EXECUTABLE=str(cli),
               SAU_RUNTIME_DIR=str(runtime), SAU_COOKIES_DIR=str(cookies), SAU_ACCOUNT_CHECK_TIMEOUT_SECONDS='1')

    def tick(code=0):
        result = subprocess.run([binary, 'sau-native-tick'], env=env, cwd=runtime, timeout=12,
                                user=user.pw_uid, group=user.pw_gid, extra_groups=[], capture_output=True)
        if result.returncode != code:
            log = subprocess.run(db.docker('logs', '--tail', '15', db.container), capture_output=True)
            print([line for line in log.stderr.decode().splitlines() if 'ERROR:' in line])
        assert result.returncode == code, (result.returncode, result.stderr)

    for name, state in [('good', 'valid'), ('invalid', 'invalid'), ('bad', 'error'),
                        ('timeout', 'invalid'), ('stale', 'error'), ('expired', 'error')]:
        account, op = str(uuid4()), str(uuid4())
        db.sql(f'''INSERT INTO accounts(id,platform,name,check_state,secrets_encrypted)
            VALUES ('{account}','douyin','{name}','queued','dbplain:v1:{{"cookies":[]}}');
            INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json)
            VALUES ('{op}','sau-account-check:{account}:{op}','rust-sau-check','pending',
                    '{{"account_id":"{account}"}}');''')
        leaf = cookies / f'douyin_{name}.json'
        if name == 'expired':
            db.sql(f"UPDATE accounts SET check_state='checking' WHERE id='{account}';"
                   f"UPDATE operation_inbox SET status='processing',lease_owner='c-sau-check',"
                   f"lease_until=now()-interval '1 minute' WHERE id='{op}'")
        if name == 'stale':
            leaf.write_text('not owned')
        if name == 'good':
            tick()
            with (cookies / '.videoroll-native-check.lock').open() as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                tick(2)
        else:
            tick()
        row = db.sql(f"SELECT a.check_state,i.status,i.result_json->>'status',"
                     f"a.secrets_encrypted LIKE '%refreshed%' FROM accounts a,operation_inbox i "
                     f"WHERE a.id='{account}' AND i.id='{op}'")
        assert row == f"{state}|completed|{state}|{'t' if name == 'good' else 'f'}", (name, row)
        assert leaf.read_text() == 'not owned' if name == 'stale' else not leaf.exists()
    print('PASS C checker, isolated CLI, exclusive lock, timeout, stale file, refresh and lease recovery')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', required=True, type=Path)
    parser.add_argument('--parent-netns', required=True)
    args = parser.parse_args()
    if not __debug__ or os.geteuid():
        raise RuntimeError('requires assertions and permission to drop privileges')
    with tempfile.TemporaryDirectory(prefix='vr-native-sau-') as temp:
        root = Path(temp)
        env = {'PATH': PATH, 'HOME': temp}
        namespace_check(env, args.parent_netns)
        db = Fixture(root, env)
        try:
            db.init()
            binary = args.binary.resolve(strict=True)
            handoff(db, binary)
            check(db, binary)
        finally:
            db.close()
