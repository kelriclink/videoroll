#!/usr/bin/env python3
"""Run in unshare -n with loopback up; uses a private PG18 Unix socket only."""
import os
from pathlib import Path
import tempfile

os.environ.setdefault('VIDEOROLL_RUST_TEST_BINARY', '/bin/false')  # shared C/Rust helpers
import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from claim_cleanup_contention import enroll
from render_dispatch_differential import worker_request


def claim(port, worker, status=200):
    wid, token = worker
    return worker_request(port, wid + '/claim', {'available_slots': 1,
                          'accepted_transfer_modes': ['http'], 'available_encoders': []}, token, status)


def check_errors(port, worker):
    empty = {'execution': None, 'render_spec': None, 'retry_after_seconds': 5}
    assert claim(port, worker) == empty
    # Break only the capacity query, then only the picker, after valid auth.
    for kind, name in [('TABLE', 'app_settings'), ('VIEW', 'vr2_jobs')]:
        f.sql(f'ALTER {kind} {name} RENAME TO unavailable')
        try:
            assert claim(port, worker, 500) != empty
        finally:
            f.sql(f'ALTER {kind} unavailable RENAME TO {name}')
        assert claim(port, worker) == empty
    print('PASS claim: SQL errors return 500; only an empty queue returns empty 200')


def run(root):
    db = init(root)
    api = f.start(f.C, root, db)
    try:
        port = api[2]
        worker = enroll(port, 1)
        check_errors(port, worker)
    finally:
        f.stop(api)


if __name__ == '__main__':
    assert len(f.sh('ip', '-o', 'link', 'show').splitlines()) == 1 and not f.sh('ip', 'route', 'show')
    with tempfile.TemporaryDirectory(prefix='vr-claim-') as tmp:
        try:
            run(Path(tmp))
        finally:
            if f.created:
                f.sh('docker', 'rm', '-f', f.CONTAINER)
