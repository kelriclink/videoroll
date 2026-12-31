#!/usr/bin/env python3
"""Exercise upload admission and detached settlement with private PG18 and real media."""
import argparse
import hashlib
import http.client
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH
from render_receipt_worker_resident import seed, wait_for

os.environ.setdefault('VIDEOROLL_RUST_TEST_BINARY', '/nonexistent/no-rust-worker')
import source_recovery_differential as api


def exercise(f, binary):
    root = f.root
    clip = root / 'clip.mp4'
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'color=s=64x64:d=0.4',
                    '-threads', '1', '-c:v', 'libx264', str(clip)], check=True, timeout=10)
    data = clip.read_bytes()
    gate = root / 'probe'
    gate.write_text('''#!/bin/sh
dir=${0%/*}
touch "$dir/started.$$"
while [ ! -f "$dir/release" ]; do sleep .05; done
exec ffprobe "$@"
''')
    gate.chmod(0o700)
    ids = [str(uuid4()) for _ in range(8)]
    for task in ids:
        f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) "
              f"VALUES('{task}','local','own','created','rust')")
    execution, _, _, key = seed(f, proof=False, state='running', lease=300)
    worker, fence, token = uuid4(), secrets.token_hex(32), secrets.token_hex(32)
    digest = hashlib.sha256(token.encode()).hexdigest()
    f.sql(f"INSERT INTO vr2_render_workers(id,worker_key,name,platform,credential_hash) "
          f"VALUES('{worker}','fixture','fixture','linux','{digest}');"
          f"UPDATE vr2_render_executions SET worker_id='{worker}', fence_token='{fence}' "
          f"WHERE id='{execution}'")
    remote = f'/api/v1/render-workers/v1/executions/{execution}/output'
    auth = {'Authorization': 'Bearer ' + token}
    instance = api.start(binary, root, f.db, extra_env={'VIDEOROLL_V2_FFPROBE': str(gate)})
    port = instance[2]
    clients = []

    def send(task=None, headers_only=False):
        path = f'/api/v1/tasks/{task}/upload/video' if task else remote
        body = b'' if task else (f'--bound\r\nContent-Disposition: form-data; name="fence_token"'
                                 f'\r\n\r\n{fence}\r\n').encode()
        body += (b'--bound\r\nContent-Disposition: form-data; name="file"; filename="clip.mp4"'
                 b'\r\nContent-Type: video/mp4\r\n\r\n' + data + b'\r\n--bound--\r\n')
        conn = http.client.HTTPConnection('127.0.0.1', port, timeout=5)
        clients.append(conn)
        headers = {'x-videoroll-v2-internal-token': api.TOKEN} if task else auth
        conn.request('POST', path, None if headers_only else body, headers={
            **headers, 'Content-Length': str(len(body)),
            'Content-Type': 'multipart/form-data; boundary=bound'})
        return conn

    def probe():
        conn = http.client.HTTPConnection('127.0.0.1', port, timeout=5)
        try:
            conn.request('GET', remote + '?fence_token=' + fence, headers=auth)
            response = conn.getresponse()
            payload = json.load(response)
            assert response.status in (200, 404), (response.status, payload)
            return payload if response.status == 200 else None
        finally:
            conn.close()

    try:
        videos = [send(task) for task in ids[:2]]
        wait_for(lambda: len(list(root.glob('started.*'))) == 2)
        # The first two finishes are inside ffprobe. Scans still have their quota.
        scan = api.request(port, '/api/v1/maintenance/workdir')
        assert scan[0] == 200, scan
        videos.append(send(ids[2]))
        lost = send()
        wait_for(lambda: any(p.stat().st_size == len(data) for p in (root / key).parent.glob('*')))
        busy = send(ids[3], headers_only=True).getresponse()
        assert busy.status == 503 and json.load(busy)['detail'] == 'upload service busy'
        assert len(list(root.glob('started.*'))) == 2 and not probe()
        lost.close()  # queued Worker must settle even when the POST response is lost
        (root / 'release').touch()
        for video in videos:
            response = video.getresponse()
            asset = json.load(response)
            assert response.status == 201, (response.status, asset)
            assert (root / asset['storage_key']).read_bytes() == data
        result = wait_for(probe)
        assert result['sha256'] == hashlib.sha256(data).hexdigest()
        assert (root / result['storage_key']).read_bytes() == data
        assert send(ids[3]).getresponse().status == 201
        print('PASS independent scan, 2 blocked + 2 queued, header-only overload, '
              'disconnected Worker GET recovery and capacity reuse', flush=True)

        # Shutdown aborts a partial body, but must drain complete queued bodies
        # before the server closes the DB pool. Use the closed listener as a barrier.
        (root / 'release').unlink()
        before = len(list(root.glob('started.*')))
        for task in ids[4:6]:
            send(task)
        wait_for(lambda: len(list(root.glob('started.*'))) == before + 2)
        send(ids[6])
        send(ids[7], headers_only=True)
        assert send(ids[7], headers_only=True).getresponse().status == 503
        instance[0].terminate()

        def closed():
            with socket.socket() as sock:
                return sock.connect_ex(('127.0.0.1', port)) != 0

        wait_for(closed)
        (root / 'release').touch()
        assert instance[0].wait(timeout=8) == 0
        for task in ids[4:]:
            assert f.sql(f"SELECT count(*) FROM assets WHERE task_id='{task}'") == (
                '0' if task == ids[7] else '1')
        print('PASS shutdown drains 3 complete bodies and aborts 1 partial body', flush=True)
    finally:
        (root / 'release').touch()
        for conn in clients:
            conn.close()
        api.stop(instance)
    assert instance[0].returncode == 0


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    binary = parser.parse_args().binary.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix='vr-upload-capacity-') as tmp:
        fixture = Fixture(Path(tmp), {'PATH': PATH, 'HOME': tmp})
        try:
            fixture.init()
            exercise(fixture, binary)
        finally:
            fixture.close()
