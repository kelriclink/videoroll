"""Exercise exact gateway dispatch against both APIs, default SAU gates on C."""
from contextlib import ExitStack
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4

import source_recovery_differential as f


def call(port, path, method='POST', body=b'{}', media='application/json'):
    if not path.startswith('/'):
        path = '/api/v1/' + path
    request = Request(f'http://127.0.0.1:{port}{path}', body, method=method,
                      headers={'x-videoroll-v2-internal-token': f.TOKEN, 'Content-Type': media})
    try:
        response = urlopen(request, timeout=8)
    except HTTPError as error:
        response = error
    with response:
        return response.status, response.headers.get_content_type(), response.read()


def run(rust, c):
    for path in ('bilibili/archive/type/recommend', 'bilibili/publish'):
        for body, media in ((b'{}', 'text/plain'), (b'{', 'application/json'), (b'{}', 'application/json')):
            a, b = (call(port, path, body=body, media=media) for port in (rust, c))
            print(path, a, b)
            assert a[:2] == b[:2] and 400 <= a[0] < 500 and a[2].startswith(b[2]) and b[2], (a, b)
    for bad in ('not-a-uuid', 'z' * 36):
        path = f'render-workers/v1/executions/{bad}/output'
        # Rust mounts worker routes without /api/v1. C additionally maps that alias.
        media = 'multipart/form-data; boundary=fixture'
        a = call(rust, '/' + path, media=media)
        b = call(c, path, media=media)
        assert call(c, '/' + path, media=media) == b
        print(path, a, b)
        assert a == b and a[0] == 400, (a, b)
    path = f'settings/publish/social/accounts/{uuid4()}'
    # Check proxy ships in the normal backend now. With no SAU origin this is
    # a real transport failure, not an unimplemented-handler response.
    status, _, body = call(c, path + '/check', 'POST', None)
    assert status == 502 and b'upstream temporarily unavailable' in body, (status, body)
    for suffix, method, reason in (('', 'DELETE', b'trusted Unix ingress'),):
        status, _, body = call(c, path + suffix, method, None)
        assert status == 501 and reason in body, (status, body)
        print(method, status, body)


if __name__ == '__main__':
    try:
        with ExitStack() as stack:
            root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            db = f.initialize()
            ports = []
            for binary in (f.RUST, f.C):
                api = f.start(binary, root, db)
                stack.callback(f.stop, api)
                ports.append(api[2])
            run(*ports)
    finally:
        if f.created:
            subprocess.run(['docker', 'rm', '-fv', f.CONTAINER], check=True)
