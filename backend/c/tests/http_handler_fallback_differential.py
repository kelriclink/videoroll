#!/usr/bin/env python3
"""Compare public handler dispatch on isolated Rust/C APIs, never a live DB."""
from contextlib import ExitStack
from http.client import HTTPConnection
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from unittest.mock import patch

import source_recovery_differential as f


def call(port, method, path, headers=None, body=None):
    conn = HTTPConnection('127.0.0.1', port, timeout=10)
    try:
        conn.request(method, path, body, headers or {})
        response = conn.getresponse()
        raw = response.read()
        return response.status, json.loads(raw) if raw else None
    finally:
        conn.close()


def main():
    try:
        with TemporaryDirectory() as root, ExitStack() as stack:
            db = f.initialize()
            ports = []
            env = dict(f.env_for(root, db), INTERNAL_API_SECRET=f.TOKEN, ADMIN_BOOTSTRAP_SECRET=f.PASSWORD)
            with patch.object(f, 'env_for', return_value=env):
                for binary in (f.RUST, f.C):
                    instance = f.start(binary, Path(root), db)
                    stack.callback(f.stop, instance)
                    ports.append(instance[2])
            conn = HTTPConnection('127.0.0.1', ports[1], timeout=10)
            conn.request('POST', '/api/v1/auth/setup', json.dumps({'password': f.PASSWORD}),
                         {'Content-Type': 'application/json', 'x-videoroll-admin-bootstrap': f.PASSWORD})
            response = conn.getresponse()
            assert response.status == 201, response.read()
            response.read()
            conn.request('POST', '/api/v1/auth/login', json.dumps({'password': f.PASSWORD}),
                         {'Content-Type': 'application/json'})
            response = conn.getresponse()
            assert response.status == 200, response.read()
            cookie = response.getheader('Set-Cookie').split(';', 1)[0]
            conn.close()
            internal = {'x-videoroll-v2-internal-token': f.TOKEN}
            for path in ('/desktop/authorize', '/api/v1/desktop/authorize'):
                for headers in ({}, internal, {'Cookie': 'videoroll_admin_device=invalid'}):
                    for method in ('GET', 'HEAD'):
                        a, b = [call(port, method, path, headers) for port in ports]
                        expected = None if method == 'HEAD' else {'detail': 'not authorized'}
                        assert a == b == (401, expected), (method, path, a, b)
                a, b = [call(port, 'POST', path, internal) for port in ports]
                assert a == b == (405, None), (path, a, b)
                a, b = [call(port, 'GET', path, {'Cookie': cookie}) for port in ports]
                assert a == b == (403, {'detail': 'forbidden: desktop path is not authorized'}), (a, b)
                assert call(ports[1], 'GET', path, {'Cookie': cookie,
                            'X-Original-URI': '/social-login/websockify'}) == b
            assert f.sql('SELECT count(*) FROM desktop_access_grants') == '0'
            print('PASS public desktop aliases: Cookie required, no grants consumed')
    finally:
        if f.created:
            subprocess.run(['docker', 'rm', '-f', f.CONTAINER], check=True)


if __name__ == '__main__':
    main()
