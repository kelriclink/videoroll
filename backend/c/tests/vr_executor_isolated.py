"""unshare -n -- python3 vr_executor_isolated.py "$(readlink /proc/self/ns/net)" /path/to/videoroll-c"""
import concurrent.futures as cf
import http.client
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

from knowledge_canonical_get_differential import API_HEADER, PATH, Fixture, namespace_check


def check(f, binary):
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    env = dict(f.env, DATABASE_URL=f.db, VIDEOROLL_V2_BIND=f'127.0.0.1:{port}',
               VIDEOROLL_V2_STORAGE_ROOT=str(f.root), VIDEOROLL_V2_INTERNAL_TOKEN=f.token,
               VIDEOROLL_V2_STANDALONE='true', VIDEOROLL_V2_NATIVE_OUTBOX_ONLY='true')

    def call(path):
        start = time.monotonic()
        c = http.client.HTTPConnection('127.0.0.1', port, timeout=5)
        try:
            c.request('GET', path, headers={API_HEADER: f.token, 'Connection': 'close'})
            response = c.getresponse()
            response.read()
            return round((time.monotonic() - start) * 1000, 2), response.status
        finally:
            c.close()

    process = subprocess.Popen([binary, 'api'], env=env)
    try:
        for _ in range(200):
            assert process.poll() is None
            try:
                if call('/ready')[1] == 200:
                    break
            except OSError:
                pass
            time.sleep(.01)
        else:
            raise RuntimeError('startup')
        f.sql("""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,created_at)
                 SELECT gen_random_uuid(),'local','own','rendered','rust',now()-i*interval '1s'
                 FROM generate_series(1,10000) i; ANALYZE tasks;""")
        tasks = '/api/v1/tasks?limit=50'
        assert call(tasks)[1] == 200
        with cf.ThreadPoolExecutor(6) as ex:
            for index, path in enumerate((tasks, '/ready', tasks, tasks)):
                lock = subprocess.Popen(f.docker('exec', '-i', f.container, 'psql', '-Atq', '-U',
                                        'postgres', '-v', 'ON_ERROR_STOP=1'), env=f.env,
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
                try:
                    lock.stdin.write("BEGIN; SET LOCAL idle_in_transaction_session_timeout='3s'; "
                                     "LOCK tasks IN ACCESS EXCLUSIVE MODE; SELECT 'locked';\n")
                    lock.stdin.flush()
                    assert lock.stdout.readline().strip() == 'locked'

                    def wait_blocked(expected):
                        deadline = time.monotonic() + .35
                        while True:
                            lock.stdin.write("SELECT count(*) FROM pg_locks WHERE relation='tasks'::regclass AND NOT granted;\n")
                            lock.stdin.flush()
                            count = int(lock.stdout.readline())
                            if count == expected:
                                return
                            assert time.monotonic() < deadline, (expected, count)
                            time.sleep(.005)

                    if index == 3:
                        c = http.client.HTTPConnection('127.0.0.1', port, timeout=5)
                        c.request('GET', tasks, headers={API_HEADER: f.token})
                        wait_blocked(1)
                        start = time.monotonic()
                        c.close()
                        wait_blocked(0)
                        print('disconnect to cancellation ms', round((time.monotonic()-start)*1000, 2))
                        lock.communicate('ROLLBACK;\n', timeout=4)
                        assert lock.returncode == 0 and call(tasks)[1] == 200
                        continue
                    pending = ex.submit(call, path)
                    time.sleep(.06)
                    controls = [ex.submit(call, '/health') for _ in range(4)]
                    time.sleep(.54)
                    assert pending.done() == (path == '/ready')
                    assert all(h.done() for h in controls)
                    health = [h.result() for h in controls]
                    assert all(ms < 50 and status == 200 for ms, status in health), health
                    if index == 2:
                        wait_blocked(1)
                        assert pending.result()[1] == 504
                        start = time.monotonic()
                        wait_blocked(0)  # Still holding the exclusive lock: the DB query must have stopped.
                        print('504 to cancellation ms', round((time.monotonic()-start)*1000, 2))
                    lock.communicate('ROLLBACK;\n', timeout=4)
                    assert lock.returncode == 0
                    print(path, pending.result(), 'health', health)
                    assert pending.result()[1] == (504 if index == 2 else 200)
                    assert call(tasks)[1] == 200
                finally:
                    if lock.poll() is None:
                        lock.kill()
                        lock.wait()
    finally:
        process.terminate()
        process.wait(timeout=10)
        assert process.returncode == 0


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as td:
        env = {'HOME': td, 'PATH': PATH, 'LC_ALL': 'C'}
        namespace_check(env, sys.argv[1])
        fixture = Fixture(Path(td), env)
        try:
            fixture.init()
            check(fixture, sys.argv[2])
        finally:
            fixture.close()
