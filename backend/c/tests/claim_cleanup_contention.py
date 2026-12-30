"""Compete real HTTP worker claims, stage dispatch and cleanup on disposable PG18."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from pathlib import Path
import re
import subprocess
import tempfile
import time
from unittest.mock import patch
from uuid import uuid4

import source_recovery_differential as f
import render_dispatch_differential as render
import terminal_cleanup_lock_differential as cleanup

FENCE = "SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))"
PSQL = ['docker', 'exec', '-i', f.CONTAINER, 'psql', '-XAtq', '-U', 'postgres', '-v', 'ON_ERROR_STOP=1']


@contextmanager
def held(sql):
    # Synchronize on a result from the lock holder, never an estimated startup delay.
    with subprocess.Popen(PSQL, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
        proc.stdin.write(f"BEGIN; SET LOCAL idle_in_transaction_session_timeout='15s'; {sql}; SELECT 'held';\n")
        proc.stdin.flush()
        while True:
            line = proc.stdout.readline()
            assert line, sql
            if line.strip() == 'held':
                break
        try:
            yield
        finally:
            proc.communicate('ROLLBACK;\n', timeout=5)
            assert proc.returncode == 0


def wait_for_lock(kind, count):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if int(f.sql(f"SELECT count(*) FROM pg_locks WHERE NOT granted AND locktype='{kind}'")) >= count:
            return
    raise AssertionError((kind, count))


def check_cleanup(db, rust_port):
    # Execute each production table statement, including its lock mode/list.
    sources = ['rust/src/maintenance_terminal_storage_v1.rs', 'backend/c/src/services/terminal_cleanup_plan.c']
    statements = []
    for source in sources:
        text = (f.ROOT / source).read_text()
        statement, = re.findall(r'"(LOCK TABLE assets, subtitles, storage_objects, storage_object_refs, render_executions [^"]+)"', text)
        statements.append(statement)
    assert statements[0] == statements[1] and statements[0].endswith('NOWAIT')
    with held(statements[0]):
        for sql in statements:
            # 55P03 from NOWAIT, not deadlock (40P01) or statement timeout (57014).
            result = subprocess.run(PSQL + ['-v', 'VERBOSITY=verbose', '-c',
                f"BEGIN; SET LOCAL statement_timeout='1s'; {sql}; COMMIT"],
                text=True, capture_output=True, timeout=4)
            assert result.returncode and '55P03' in result.stderr, result
    f.sql(f'BEGIN; {statements[1]}; COMMIT')
    print('PASS both cleanup table locks: NOWAIT 55P03, retry succeeds')

    cleanup.seed({'lock_owner': 'fixture', 'lock_until': '2099-01-01T00:00:00Z'})
    before = cleanup.state()
    with ThreadPoolExecutor(1) as pool:
        with held(f"SELECT key FROM app_settings WHERE key='{cleanup.KEY}' FOR UPDATE"):
            rust = pool.submit(cleanup.request, rust_port)
            wait_for_lock('transactionid', 1)
            start = time.monotonic()
            result = cleanup.core(db, 'acquire')
            elapsed = time.monotonic() - start
            assert result['status'] == 500 and not result['held'] and .20 < elapsed < 1.5, (elapsed, result)
            assert not rust.done(), 'Rust no longer waits on app_settings; review the lease mapping'
        assert rust.result(timeout=5)[0] == 409
    assert before == cleanup.state() and cleanup.core(db, 'acquire')['status'] == 409
    cleanup.seed(None)
    assert cleanup.core(db, 'double')['status'] == 200
    print(f'PASS distinct lease row: C {elapsed:.3f}s timeout; Rust waits until release; both respect owner')


def enroll(port, limit):
    token = uuid4().hex + uuid4().hex
    f.sql('INSERT INTO render_worker_enrollments(id,token_hash,runtime_engine,expires_at) '
          f"VALUES(gen_random_uuid(),'{render.hash_(token.encode())}','rust-v2',now()+interval '5 minutes')")
    answer = render.worker_request(port, 'enroll', {'name': 'probe', 'worker_key': str(uuid4()),
        'platform': 'linux', 'enrollment_token': token, 'max_concurrency': limit})
    return answer['worker']['id'], answer['credential']


def claim(port, worker):
    wid, credential = worker
    answer = render.worker_request(port, wid + '/claim', {'available_slots': 1,
        'accepted_transfer_modes': ['http'], 'available_encoders': []}, credential)
    return answer['execution']['id'] if answer['execution'] else None


def rust_stage_probe(env):
    # Log only the disposable cluster's new connections. Synchronize on actual
    # SQL execution, not elapsed time: first with a full slot, then a held fence.
    def count(fragment):
        return subprocess.check_output(['docker', 'logs', f.CONTAINER], stderr=subprocess.STDOUT,
                                       timeout=4).count(fragment)

    def observed(fragment, target):
        deadline = time.monotonic() + 12
        while count(fragment) < target:
            assert worker.poll() is None and time.monotonic() < deadline, fragment
            time.sleep(.1)

    candidate = b'FOR UPDATE OF j SKIP LOCKED LIMIT 1'
    attempt = b"SELECT pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))"
    f.sql("ALTER DATABASE postgres SET log_statement='all'")
    try:
        with subprocess.Popen([str(f.RUST), 'worker'], env=env, stdout=subprocess.DEVNULL) as worker:
            try:
                observed(candidate, 1)
                with held(FENCE):
                    before = count(candidate)
                    observed(attempt, count(attempt) + 2)
                    assert count(candidate) == before
                observed(candidate, before + 1)
            finally:
                worker.terminate()
                try:
                    worker.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    worker.kill()
    finally:
        f.sql('ALTER DATABASE postgres RESET log_statement')
    print('PASS Rust scheduler skips busy fence and retries after release')


def check_claims(ports, root, db):
    env = dict(f.env_for(root, db), VIDEOROLL_V2_REMOTE_RENDER='true', VIDEOROLL_V2_RENDER_SLOTS='1')
    render.setting('subtitle.auto_profile', {'auto_dub_p2': False, 'auto_publish': False})
    render.setting('workflow.global_pause', {'paused': False})
    raw = root / 'sample.mp4'
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'color=s=360x640:d=3',
                    '-threads', '1', '-c:v', 'mpeg4', str(raw)], check=True, timeout=15)
    jobs = [render.seed(root, f.env_for(root, db), raw, priority=100-i) for i in range(6)]
    with held(FENCE):
        render.dispatch(env, jobs[0], 'idle')
        assert render.job_state(jobs[0])[:2] == ['pending', 0]
    # A live lease consumes the only pipeline slot, not a remote worker slot.
    other = jobs[-1]['render']
    f.sql(f"UPDATE vr2_jobs SET state='running',lease_token=gen_random_uuid(),lease_until=now()+interval '1 minute' WHERE id='{other}'")
    render.dispatch(env, jobs[0], 'idle')
    rust_stage_probe(env)
    assert all(render.job_state(x)[:2] == ['pending', 0] for x in jobs[:-1])
    f.sql(f"UPDATE vr2_jobs SET state='pending',lease_token=NULL,lease_until=NULL WHERE id='{other}'")
    for job in jobs:
        render.dispatch(env, job)
    ids = [render.job_state(job)[2] for job in jobs]
    assert len(set(ids)) == 6 and all(ids)
    print('PASS busy stage fence and global slot: idle, no lost attempt, six dispatched')
    workers = [enroll(port, limit) for port, limit in zip(ports, (1, 2))]
    seen = set()
    with ThreadPoolExecutor(8) as pool:
        for round_no in range(2):
            with ExitStack() as stack:
                if not round_no:
                    stack.enter_context(held(f"SELECT id FROM render_executions WHERE id='{ids[0]}' FOR UPDATE"))
                with held(FENCE):
                    # First prove that *both* APIs block on the same fence;
                    # only then flood both endpoints with the remaining calls.
                    calls = [(ports[(i + j + round_no) % 2], w)
                             for i in range(4) for j, w in enumerate(workers)]
                    pending = [(w, pool.submit(claim, port, w)) for port, w in calls[:2]]
                    wait_for_lock('advisory', 2)
                    pending.extend((w, pool.submit(claim, port, w)) for port, w in calls[2:])
                    assert not any(task.done() for _, task in pending)
                results = [(w, task.result(timeout=10)) for w, task in pending]
                for w, limit in zip(workers, (1, 2)):
                    won = [ticket for worker, ticket in results if worker == w and ticket]
                    assert len(won) == limit and not seen.intersection(won) and len(set(won)) == limit, results
                    seen.update(won)
                    assert f.sql(f"SELECT count(*) FROM render_executions WHERE worker_id='{w[0]}' AND state='running'") == str(limit)
                if not round_no:
                    assert ids[0] not in seen
            # Simulate completion freeing the worker slots between waves.
            f.sql("UPDATE render_executions SET state='completed',lease_until=NULL WHERE state='running'")
    assert seen == set(ids) and f.sql('SELECT count(*) FROM render_executions WHERE attempt=1') == '6'
    print('PASS mixed Rust/C APIs: 16 contenders, limits 1+2, 6 unique tickets, skipped row recovered')


if __name__ == '__main__':
    try:
        with ExitStack() as stack:
            root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            db = f.initialize()
            env = dict(f.env_for(root, db), VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP='true')
            ports = []
            with patch.object(f, 'env_for', return_value=env):
                for binary in (f.RUST, f.C):
                    api = f.start(binary, root, db)
                    stack.callback(f.stop, api)
                    ports.append(api[2])
            check_cleanup(db, ports[0])
            check_claims(ports, root, db)
    finally:
        if f.created:
            subprocess.run(['docker', 'rm', '-fv', f.CONTAINER], check=True)
