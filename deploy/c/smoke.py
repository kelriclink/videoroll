"""Isolated release gate: never accepts a database URL or a production container."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from urllib.request import Request, urlopen

import schema

tests = schema.ROOT / 'backend/c/tests'
sys.path.insert(0, str(tests))
os.environ['VIDEOROLL_RUST_TEST_BINARY'] = '/nonexistent'
os.environ['VIDEOROLL_C_TEST_BINARY'] = str(Path(sys.argv[1]).resolve(strict=True))
import source_recovery_differential as f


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
    with ExitStack() as stack:
        api = f.start(f.C, root, db, extra_env={'VIDEOROLL_C_WORKER_PID_ROOT': str(root)})
        stack.callback(f.stop, api)
        assert f.request(api[2], '/ready')[0] == 503
        for role in ('download', 'subtitle', 'render', 'dubbing', 'publish'):
            name = role + '-worker'
            directory = root / ('videoroll-c-' + name)
            directory.mkdir()
            proc = stack.enter_context(subprocess.Popen([str(f.C), name], env=f.env_for(root, db)))
            stack.callback(proc.terminate)
            (directory / 'pid').write_text(str(proc.pid))
        assert f.request(api[2], '/ready')[0] == 200
        proc.terminate()
        proc.wait(timeout=15)
        assert f.request(api[2], '/ready')[0] == 503
        print('PASS consumers missing/live/stale: 503/200/503', flush=True)
    env = dict(f.env_for(root, db), VIDEOROLL_C_TEST_POSTGRES=f.CONTAINER, VIDEOROLL_C_TEST_BINARY=str(f.C))
    subprocess.run([sys.executable, tests / 'task_youtube_download.py'], env=env, check=True, timeout=180)


if not __debug__:
    sys.exit('release checks require Python assertions')
try:
    with tempfile.TemporaryDirectory(prefix='vr-c-gate-') as work:
        smoke(Path(work), f.initialize())
finally:
    if f.created:
        subprocess.run(['docker', 'rm', '-f', '-v', f.CONTAINER], check=True)
