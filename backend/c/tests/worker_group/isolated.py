#!/usr/bin/env python3
"""Exercise two actual C residents on a disposable networkless PostgreSQL."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from worker_maintenance_resident import seed, wait_for


def exercise(db, binary):
    _, expired = seed(db)
    db.sql("""INSERT INTO auth_login_limits(source_key, window_started)
              VALUES ('expired', now() - interval '1 day'), ('fresh', now())""")
    command = [binary, 'worker-group', 'worker-maintenance', 'auth-login-limit-gc']
    env = dict(db.env, DATABASE_URL=db.db, VIDEOROLL_V2_INTERNAL_TOKEN=db.token,
               VIDEOROLL_V2_STORAGE_ROOT=str(db.root))
    disabled = subprocess.run(command, env=env, capture_output=True, timeout=5)
    assert disabled.returncode == 2 and b'VIDEOROLL_C_ENABLE_WORKER_GROUP' in disabled.stderr
    env['VIDEOROLL_C_ENABLE_WORKER_GROUP'] = 'true'
    log = db.root / 'group.log'
    with log.open('wb') as stream, subprocess.Popen(command, env=env, stdout=stream, stderr=stream) as group:
        try:
            wait_for(group, log, lambda: 'expired subtitle requeue: 1' in log.read_text() and
                     'expired authentication buckets removed: 1' in log.read_text())
            assert db.sql(f"SELECT status FROM operation_inbox WHERE id='{expired}'") == 'pending'
            assert db.sql('SELECT source_key FROM auth_login_limits') == 'fresh'
            group.terminate()
            assert group.wait(timeout=8) == 0
        finally:
            if group.poll() is None:
                group.kill()
                group.wait(timeout=3)
    print('PASS worker-group: gated real maintenance and login GC, PG18 side effects, clean SIGTERM')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--parent-netns', required=True)
    parser.add_argument('--c', type=Path, required=True)
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError('requires Python assertions')
    with tempfile.TemporaryDirectory(prefix='vr-group-') as directory:
        env = {'PATH': PATH, 'HOME': directory}
        namespace_check(env, args.parent_netns)
        db = Fixture(Path(directory), env)
        try:
            db.init()
            exercise(db, args.c.resolve(strict=True))
        finally:
            db.close()
