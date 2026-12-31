"""Isolated release gate: never accepts a database URL or a production container."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from urllib.request import Request, urlopen

import schema

tests = schema.ROOT / 'backend/c/tests'
sys.path.insert(0, str(tests))
os.environ['VIDEOROLL_RUST_TEST_BINARY'] = '/nonexistent'
if __name__ == '__main__':
    os.environ['VIDEOROLL_C_TEST_BINARY'] = str(Path(sys.argv[1]).resolve(strict=True))
import source_recovery_differential as f


WORKERS = {
    'download-worker': {}, 'subtitle-worker': {}, 'render-worker': {},
    'dubbing-worker': {'VIDEOROLL_V2_C_DUBBING_SKIP_ONLY': 'true'},
    'publish-worker': {'VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER': 'true',
                       'VIDEOROLL_V2_STANDALONE': 'true', 'VIDEOROLL_V2_NATIVE_OUTBOX_ONLY': 'true'},
}


def check_live(workers):
    for name, proc in workers.items():
        if proc.poll() is not None:
            raise RuntimeError(f'{name} exited unexpectedly: {proc.returncode}')


def stop_worker(workers, name):
    proc = workers.pop(name)
    check_live({name: proc})
    proc.terminate()
    try:
        code = proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)
        raise
    assert code == 0, (name, code)


def sessions():
    # Each resident consumer has one PG connection. In this private database
    # only the API (started first) and workers use this application name.
    rows = f.sql("""SELECT pid,CASE WHEN state='idle' AND query NOT LIKE 'SET %'
        THEN query_start::text END FROM pg_stat_activity WHERE application_name='videoroll-c-backend'""")
    return dict(row.split('|', 1) for row in rows.splitlines())


def wait_for_polls(workers, api_pids):
    # A PID at exec time isn't proof of startup. Require two completed polls
    # on each of the same five sessions, separated by a full worker interval.
    first = None
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        check_live(workers)
        current = {pid: stamp for pid, stamp in sessions().items() if pid not in api_pids}
        if len(current) == len(workers) and all(current.values()):
            if first is None or first.keys() != current.keys():
                first = current
                time.sleep(3)
            elif all(first[pid] != stamp for pid, stamp in current.items()):
                check_live(workers)
                return
        time.sleep(.15)
    raise RuntimeError('workers did not complete two database polls')


def consumers(root, db):
    base = f.env_for(root, db)
    with ExitStack() as stack:
        api = f.start(f.C, root, db, extra_env={'VIDEOROLL_C_WORKER_PID_ROOT': str(root)})
        stack.callback(f.stop, api)
        workers = {}

        def ready(expected):
            check_live(workers)
            status = f.request(api[2], '/ready')[0]
            check_live(workers)
            assert status == expected, (status, expected, list(workers))

        def start(name):
            directory = root / ('videoroll-c-' + name)
            directory.mkdir(exist_ok=True)
            proc = subprocess.Popen([str(f.C), name], env={**base, **WORKERS[name]})
            workers[name] = proc
            (directory / 'pid').write_text(str(proc.pid))

        ready(503)
        api_pids = sessions().keys()
        for name, settings in WORKERS.items():
            if settings:
                # The old unspecialized environment must fail, not count as ready.
                bad = subprocess.run([str(f.C), name], env=base, timeout=10)
                assert bad.returncode == 2, (name, bad.returncode)
            stack.callback(lambda role=name: role in workers and stop_worker(workers, role))
            start(name)
        wait_for_polls(workers, api_pids)
        ready(200)
        for name in WORKERS:
            stop_worker(workers, name)
            ready(503)  # the other four are still live; stale PID remains
            start(name)
            wait_for_polls(workers, api_pids)
            ready(200)
    print('PASS five consumers: stable polls, each exit 0 -> 503 -> restart -> 200', flush=True)


def smoke(root, db):
    # initialize() runs SQL files directly; model the actual 43-row SQLx ledger
    # and production's pre-existing status index in this disposable container.
    rows = ','.join(f"({schema.version(p)},'fixture',true,{schema.checksum(p)},0)" for p in schema.FILES[:43])
    f.sql(f"""DROP TABLE task_media_summary; DROP INDEX ix_tasks_created_id;
        CREATE TABLE _sqlx_migrations(version bigint PRIMARY KEY, description text NOT NULL,
        success boolean NOT NULL, checksum bytea NOT NULL, execution_time bigint NOT NULL,
        installed_on timestamptz NOT NULL DEFAULT now());
        INSERT INTO _sqlx_migrations(version,description,success,checksum,execution_time) VALUES {rows}""")
    for mode in ('check', 'apply', 'apply', 'verify'):
        schema.run(mode, f.CONTAINER, 'postgres', 'postgres')
    with ExitStack() as stack:
        api = f.start(f.C, root, db)
        stack.callback(f.stop, api)
        port = api[2]
        req = Request(f'http://127.0.0.1:{port}/api/v1/tasks', data=b'{"source_type":"local"}',
                      headers={'x-videoroll-v2-internal-token': f.TOKEN, 'Content-Type': 'application/json'})
        with urlopen(req, timeout=10) as res:
            assert res.status == 201, res.status
            task = json.load(res)['id']
        paths = ['/ready', '/api/v1/tasks?limit=25', '/api/v1/tasks/' + task]
        for ddl, expected in [('', [200]*3), ('ALTER TABLE task_media_summary RENAME TO hidden', [503,500,500]),
                              ('ALTER TABLE hidden RENAME TO task_media_summary', [200]*3)]:
            if ddl:
                f.sql(ddl)
            got = [f.request(port, path)[0] for path in paths]
            print('ready/list/detail', got, flush=True)
            assert got == expected, got
        f.sql('ALTER TABLE task_media_summary RENAME COLUMN author TO hidden')
        assert f.request(port, '/ready')[0] == 503
        f.sql('ALTER TABLE task_media_summary RENAME COLUMN hidden TO author')
    consumers(root, db)
    env = dict(f.env_for(root, db), VIDEOROLL_C_TEST_POSTGRES=f.CONTAINER, VIDEOROLL_C_TEST_BINARY=str(f.C))
    subprocess.run([sys.executable, tests / 'task_youtube_download.py'], env=env, check=True, timeout=180)


if not __debug__:
    sys.exit('release checks require Python assertions')
if __name__ == '__main__':
    try:
        with tempfile.TemporaryDirectory(prefix='vr-c-gate-') as work:
            smoke(Path(work), f.initialize())
    finally:
        if f.created:
            subprocess.run(['docker', 'rm', '-f', '-v', f.CONTAINER], check=True)
