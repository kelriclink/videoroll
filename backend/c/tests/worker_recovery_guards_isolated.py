#!/usr/bin/env python3
"""R1/R4: production C/Rust recovery on private PG18 in an isolated netns.

Build Rust fixture driver with cargo build --example worker_recovery_tick.
The example calls the actual Scheduler/render_events tick, not copied SQL.
"""
import argparse
from contextlib import contextmanager
import hashlib
import http.client
import json
from pathlib import Path
import secrets
import socket
import subprocess
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from render_receipt_worker_resident import wait_for
from worker_reboot_startup import seed, EXPIRED, snapshot as boot_snapshot, invoke, resident, api_ready
from worker_lifecycle_isolated import drift, side_branches
from worker_lifecycle_isolated import snapshot as render_snapshot
from render_receipt_worker_resident import seed as render_seed


def snapshot(f, job):
    data = boot_snapshot(f, job)
    data['parents'] = json.loads(f.sql(f"""SELECT jsonb_build_array(to_jsonb(t),to_jsonb(w))
        FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id
        JOIN tasks t ON t.id=j.task_id WHERE j.id='{job}'"""))
    return data


def mirror(f, job, *, owner='foreign', until="now()+interval '1 hour'", field=None):
    f.sql(f"""INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,heartbeat_at)
        SELECT id,task_id,'running',operation_key,
        {'lease_token::text' if owner == 'token' else "'other-live'"},{until},now()
        FROM operation_inbox WHERE id='{job}'""")
    if field:
        f.sql(f"UPDATE subtitle_jobs SET {field} WHERE id='{job}'")


def core(data):
    return {k: v for k, v in data.items() if k != 'events'}


def held(f, job, before):
    after = snapshot(f, job)
    assert core(after) == core(before), (before, after)
    assert all(kind in ('job.claimed', 'job.reboot_held', 'job.maintenance_held')
               for kind, details in after['events']), after
    assert sum(kind == 'job.reboot_held' for kind, details in after['events']) <= 1
    return after


def tick(f, binary, env):
    result = invoke(binary, 'worker-maintenance-tick', env)
    assert result.returncode == 0, result
    return result


def actual_startup(f, binary, env, label):
    # Run each real executable's startup, not the fixture driver. Queue pause
    # suppresses claims, but not startup recovery or the immediate maintenance.
    (f.root / '.asr-broker-v1').write_text('fixture disables broker startup')
    f.sql("""INSERT INTO app_settings(key,value_json) VALUES
        ('workflow.global_pause','{"paused":true}'),('youtube.settings','{"home_scan_enabled":false}'),
        ('storage.retention','{"days":0}') ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json""")
    protected = []
    for state, attempts in (('running', 5), ('paused', 5), ('running', 2)):
        job = seed(f, until=EXPIRED)
        f.sql(f"""UPDATE operation_inbox SET attempt_count={attempts} WHERE id='{job}';
            UPDATE pipeline_runs SET state='{state}' WHERE id=(SELECT workflow_id FROM operation_inbox WHERE id='{job}')""")
        mirror(f, job)
        protected.append(job)
    before = {j: snapshot(f, j) for j in protected}
    healthy = seed(f, until=EXPIRED, host=None)
    f.sql(f"UPDATE operation_inbox SET attempt_count=5 WHERE id='{healthy}'")
    command = 'worker-maintenance-with-reboot-recovery' if label == 'C' else 'worker'
    log = f.root / 'real-startup.log'
    with log.open('w') as stream:
        proc = subprocess.Popen([binary, command], env=dict(env, VIDEOROLL_V2_WORKERS='1', RUST_LOG='info'), stdout=stream, stderr=stream)
        try:
            wait_for(lambda: snapshot(f, healthy)['job']['status'] == 'failed' or proc.poll() is not None, timeout=15)
            assert proc.poll() is None, log.read_text()
            for job in protected:
                held(f, job, before[job])
            assert 'previous-boot recovery' in log.read_text(), log.read_text()
        finally:
            proc.terminate()
            proc.wait(timeout=10)
    print('PASS R1 REAL startup immediately followed by maintenance: final/retryable/paused foreign live leases retained')


def startup_and_maintenance(f, binary, env):
    jobs = []
    # Preserve both expired foreign and token-owned LIVE mirrors. The final
    # attempt used to bypass subtitle checks via global exhaustion.
    for attempts in (2, 5):
        for state in ('running', 'paused'):
            for owner, until, field in (
                ('foreign', "now()+interval '1 hour'", None),
                ('foreign', "now()-interval '1 hour'", None),
                ('token', "now()+interval '1 hour'", "operation_key='unrelated'"),
                ('token', "now()+interval '1 hour'", "task_id=(SELECT id FROM tasks WHERE id<>subtitle_jobs.task_id LIMIT 1)"),
            ):
                job = seed(f, until=EXPIRED)
                f.sql(f"""UPDATE operation_inbox SET attempt_count={attempts} WHERE id='{job}';
                    UPDATE pipeline_runs SET state='{state}' WHERE id=(SELECT workflow_id FROM operation_inbox WHERE id='{job}')""")
                mirror(f, job, owner=owner, until=until, field=field)
                jobs.append(job)
    before = {j: snapshot(f, j) for j in jobs}
    result = invoke(binary, 'worker-reboot-recovery-tick', env)
    assert result.returncode == 0 and 'previous-boot recovery: 0' in result.stdout, result
    for job in jobs:
        held(f, job, before[job])
    # Run the ENTIRE production maintenance sequence immediately after startup.
    healthy = seed(f, until=EXPIRED, host=None)
    tick(f, binary, env)
    assert snapshot(f, healthy)['job']['status'] == 'pending'
    after = {j: held(f, j, before[j]) for j in jobs}
    assert any(kind == 'job.maintenance_held' for d in after.values() for kind, _ in d['events'])
    tick(f, binary, env)
    assert {j: snapshot(f, j) for j in jobs} == after, 'held audit must be idempotent'
    print('PASS R1 startup -> full maintenance: last/retryable, running/paused, foreign live/expired, wrong task/key; parents and leases unchanged')

    # Positive controls: only matching expired mirror may be reset/failed.
    for state, attempts, expected in (('running', 2, 'pending|queued|running|created'),
                                      ('running', 5, 'failed|failed|failed|failed'),
                                      ('paused', 5, 'pending|queued|paused|created')):
        job = seed(f, until=EXPIRED, host=None)
        f.sql(f"""UPDATE operation_inbox SET attempt_count={attempts} WHERE id='{job}';
            UPDATE pipeline_runs SET state='{state}' WHERE id=(SELECT workflow_id FROM operation_inbox WHERE id='{job}')""")
        mirror(f, job, owner='token', until="now()-interval '1 hour'")
        tick(f, binary, env)
        assert f.sql(f"""SELECT j.status,s.status,w.state,t.status FROM operation_inbox j
            JOIN subtitle_jobs s ON s.id=j.id JOIN pipeline_runs w ON w.id=j.workflow_id
            JOIN tasks t ON t.id=j.task_id WHERE j.id='{job}'""") == expected
    print('PASS R1 positive controls: owned expired retry/final/paused follow original policy')


@contextmanager
def renewal(f, job, *, parent=False):
    proc = subprocess.Popen(f.docker('exec', '-i', f.container, 'psql', '-U', 'postgres', '-Atq', '-v', 'ON_ERROR_STOP=1'),
                            env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    update = f"UPDATE subtitle_jobs SET lease_until=now()+interval '1 hour',heartbeat_at=now() WHERE id='{job}';"
    lock = (f"DO $$ BEGIN PERFORM t.id FROM tasks t JOIN operation_inbox j ON j.task_id=t.id "
            f"WHERE j.id='{job}' FOR UPDATE OF t; END $$;") if parent else update
    proc.stdin.write(f"BEGIN; {lock}\n\\echo READY\n")
    proc.stdin.flush()
    assert proc.stdout.readline().strip() == 'READY'
    try:
        yield
    finally:
        proc.stdin.write((update if parent else '') + ' COMMIT;\n\\q\n')
        proc.stdin.flush()
        out, err = proc.communicate(timeout=5)
        assert proc.returncode == 0, (out, err)


def concurrent_renewal(f, binary, env):
    for state, attempts, parent in ((state, attempts, parent)
                                   for state, attempts in (('running', 2), ('running', 5), ('paused', 5))
                                   for parent in (False, True)):
        job = seed(f, until=EXPIRED, host=None)
        f.sql(f"""UPDATE operation_inbox SET attempt_count={attempts} WHERE id='{job}';
            UPDATE pipeline_runs SET state='{state}' WHERE id=(SELECT workflow_id FROM operation_inbox WHERE id='{job}')""")
        mirror(f, job, owner='token', until="now()-interval '1 hour'")
        before = snapshot(f, job)
        with renewal(f, job, parent=parent):
            proc = subprocess.Popen([binary, 'worker-maintenance-tick'], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            pattern = '%FROM tasks%FOR UPDATE%' if parent else '%subtitle_jobs%'
            wait_for(lambda: proc.poll() is not None or f.sql(f"""SELECT count(*) FROM pg_stat_activity
                WHERE wait_event_type='Lock' AND query LIKE '{pattern}'""") != '0', timeout=4)
            assert not parent or proc.poll() is None, 'tick must have selected before the held parent lock is released'
        out, err = proc.communicate(timeout=10)
        assert proc.returncode == 0, (out, err)
        after = snapshot(f, job)
        expected_mirror = dict(before['mirror'], lease_until=after['mirror']['lease_until'], heartbeat_at=after['mirror']['heartbeat_at'])
        assert after['mirror'] == expected_mirror and after['job'] == before['job'] and after['parents'] == before['parents'], after
        assert after['mirror']['lease_until'] > '2020', after
        assert not any(kind in ('job.failed_attempt', 'job.paused_lease_reclaimed') for kind, _ in (after['events'] or []))
    print('PASS R1 concurrent renewal while mirror OR parent lock held: retry/final/paused preserve renewed lease and parents')


def registration_drift(f, binary, env):
    # Candidate is valid when selected and hashed. Hold its task lock until
    # recovery reaches the FIRST transaction, then commit a parent drift.
    for change in ('generation', 'stopped', 'newest'):
        item = render_seed(f)
        task = item[3].split('/')[2]
        before = json.loads(render_snapshot(f, item))
        holder = subprocess.Popen(f.docker('exec', '-i', f.container, 'psql', '-U', 'postgres', '-Atq', '-v', 'ON_ERROR_STOP=1'),
                                  env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        holder.stdin.write(f"BEGIN; SELECT id FROM tasks WHERE id='{task}' FOR UPDATE;\n\\echo READY\n")
        holder.stdin.flush()
        assert holder.stdout.readline().strip() == task
        assert holder.stdout.readline().strip() == 'READY'
        proc = subprocess.Popen([binary, 'render-tick'], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            wait_for(lambda: f.sql("""SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock'
                AND query LIKE '%FROM tasks%FOR UPDATE%'""") != '0', timeout=4)
            if change == 'generation':
                sql = f"UPDATE pipeline_runs SET generation=2 WHERE id='{item[2]}'"
                before[1]['generation'] = 2
            elif change == 'stopped':
                sql = f"UPDATE tasks SET stopped_status='subtitle_ready' WHERE id='{task}'"
                before[0]['stopped_status'] = 'subtitle_ready'
            else:
                sql = f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES(gen_random_uuid(),'{task}',2,'running','download')"
            holder.stdin.write(sql + '; COMMIT;\n\\q\n')
            holder.stdin.flush()
            out, err = holder.communicate(timeout=5)
            assert holder.returncode == 0, (out, err)
            out, err = proc.communicate(timeout=10)
            assert proc.returncode == 0, (out, err)
            assert json.loads(render_snapshot(f, item)) == before, (change, render_snapshot(f, item), before)
        finally:
            if holder.poll() is None:
                holder.kill()
                holder.wait(timeout=5)
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    print('PASS R4 drift AFTER upload candidate/hash but BEFORE first registration transaction: generation/stopped/newest leaves execution and job unchanged')


def held_page(f, binary, env):
    # More than one full page of conflicts must not hide a healthy row.
    f.sql("""WITH items AS MATERIALIZED (
        SELECT gen_random_uuid() t,gen_random_uuid() w,gen_random_uuid() j FROM generate_series(1,105)
      ), ts AS (INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        SELECT t,'local','own','created','rust' FROM items RETURNING id
      ), ws AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
        SELECT i.w,i.t,1,'paused','subtitle' FROM items i JOIN ts ON ts.id=i.t RETURNING id
      ), js AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,runtime_engine,
          status,attempt_count,max_attempts,lease_token,lease_until)
        SELECT i.j,i.w,i.t,'subtitle',1,'held-page:'||i.j::text,'rust-v2','running',5,5,gen_random_uuid(),'2000-01-01'
        FROM items i JOIN ws ON ws.id=i.w RETURNING id,task_id,operation_key)
      INSERT INTO subtitle_jobs(id,task_id,operation_key,status,lease_owner,lease_until)
        SELECT id,task_id,operation_key,'running','other-live',now()+interval '1 hour' FROM js""")
    query = """SELECT md5(jsonb_agg(jsonb_build_array(to_jsonb(j),to_jsonb(s),to_jsonb(w),to_jsonb(t)) ORDER BY j.id)::text)
        FROM operation_inbox j JOIN subtitle_jobs s ON s.id=j.id JOIN pipeline_runs w ON w.id=j.workflow_id
        JOIN tasks t ON t.id=j.task_id WHERE j.operation_key LIKE 'held-page:%'"""
    before = f.sql(query)
    healthy = seed(f, until=EXPIRED, host=None)
    f.sql(f"UPDATE pipeline_runs SET state='paused' WHERE id=(SELECT workflow_id FROM operation_inbox WHERE id='{healthy}')")
    tick(f, binary, env)
    assert snapshot(f, healthy)['job']['status'] == 'pending'
    assert f.sql(query) == before
    print('PASS R1 105 held paused mirrors cannot starve healthy reclaim at the 100-row page limit')


def mixed_exhaustion_page(f, binary, env):
    f.sql("""WITH items AS MATERIALIZED (
        SELECT gen_random_uuid() t,gen_random_uuid() w,gen_random_uuid() j,
          CASE WHEN n<=60 THEN 'subtitle' ELSE 'download' END stage FROM generate_series(1,120) n
      ), ts AS (INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        SELECT t,'local','own','created','rust' FROM items RETURNING id
      ), ws AS (INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage)
        SELECT i.w,i.t,1,'running',i.stage FROM items i JOIN ts ON ts.id=i.t RETURNING id)
      INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,runtime_engine,
          status,attempt_count,max_attempts)
        SELECT i.j,i.w,i.t,i.stage,1,'mixed-page:'||i.j::text,'rust-v2','pending',5,5
        FROM items i JOIN ws ON ws.id=i.w""")
    query = "SELECT count(*) FROM operation_inbox WHERE operation_key LIKE 'mixed-page:%' AND status='failed'"
    tick(f, binary, env)
    assert f.sql(query) == '100'
    tick(f, binary, env)
    assert f.sql(query) == '120'
    print('PASS R1 subtitle split retains one global 100-change budget across mixed subtitle/download exhaustion')


def rust_claim_parent(f, binary, env):
    """Exercise the actual claim SQL using the same shared R4 predicate."""
    token, worker = secrets.token_hex(32), str(uuid4())
    f.sql(f"""INSERT INTO vr2_render_workers(id,worker_key,name,platform,credential_hash,status,last_seen_at)
        VALUES('{worker}','{worker}','Fixture','linux','{hashlib.sha256(token.encode()).hexdigest()}','online',now());
        INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{{"paused":false}}')
        ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json""")
    held_items = []
    good = None
    for case in ('generation', 'stopped', 'newest', 'good'):
        item = render_seed(f, state='queued', proof=False, attempt=0, lease=None)
        task = item[3].split('/')[2]
        key = f'v2/raw/{task}/source.mp4'
        path = f.root / key
        path.parent.mkdir(parents=True)
        path.write_bytes(b'synthetic claim input')
        f.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,size_bytes)
            VALUES(gen_random_uuid(),'{task}','video_raw','{key}',21);
            UPDATE tasks SET priority={0 if case == 'good' else 100} WHERE id='{task}'""")
        if case == 'generation':
            f.sql(f"UPDATE pipeline_runs SET generation=2 WHERE id='{item[2]}'")
        elif case == 'stopped':
            f.sql(f"UPDATE tasks SET stopped_status='subtitle_ready' WHERE id='{task}'")
        elif case == 'newest':
            f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES(gen_random_uuid(),'{task}',2,'running','download')")
        else:
            good = item
            continue
        held_items.append(item)
    before = [render_snapshot(f, item) for item in held_items]
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    with resident(binary, 'api', dict(env, VIDEOROLL_V2_BIND=f'127.0.0.1:{port}'), f.root / 'claim-api.log') as proc:
        wait_for(lambda: api_ready(port))
        client = http.client.HTTPConnection('127.0.0.1', port, timeout=10)
        try:
            client.request('POST', f'/render-workers/v1/{worker}/claim', json.dumps({
                'available_slots': 1, 'accepted_transfer_modes': ['http'], 'available_encoders': []}),
                {'Authorization': 'Bearer ' + token, 'Content-Type': 'application/json'})
            response = client.getresponse()
            body = response.read()
            assert response.status == 200, (response.status, body)
            assert json.loads(body)['execution']['id'] == good[0], body
        finally:
            client.close()
    assert [render_snapshot(f, item) for item in held_items] == before
    print('PASS R4 actual Rust HTTP claim skips wrong generation/stopped/superseded parents without attempt/lease/event writes, claims healthy row')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--c', required=True, type=Path)
    parser.add_argument('--rust-driver', required=True, type=Path)
    parser.add_argument('--rust', required=True, type=Path)
    parser.add_argument('--backend', choices=('all', 'C', 'Rust'), default='all')
    parser.add_argument('--claims-only', action='store_true', help='Rust HTTP claim parent regression only')
    parser.add_argument('--parent-netns', required=True)
    args = parser.parse_args()
    for label, binary in (('C', args.c), ('Rust', args.rust_driver)):
        if args.backend not in ('all', label):
            continue
        with tempfile.TemporaryDirectory(prefix='vr-recovery-') as tmp:
            env = {'PATH': PATH, 'HOME': tmp}
            namespace_check(env, args.parent_netns)
            f = Fixture(Path(tmp), env)
            try:
                f.init()
                assert int(f.sql('SHOW server_version_num')) // 10000 == 18
                f.sql(f"CREATE TABLE worker_recovery_fixture_marker(marker text); INSERT INTO worker_recovery_fixture_marker VALUES('{f.token}')")
                env.update(DATABASE_URL=f.db, VIDEOROLL_V2_INTERNAL_TOKEN=f.token, VIDEOROLL_V2_STORAGE_ROOT=tmp)
                print(label, flush=True)
                if args.claims_only:
                    assert label == 'Rust', '--claims-only requires --backend Rust'
                    rust_claim_parent(f, args.rust.resolve(strict=True), env)
                    continue
                actual_startup(f, (args.c if label == 'C' else args.rust).resolve(strict=True), env, label)
                startup_and_maintenance(f, binary.resolve(strict=True), env)
                concurrent_renewal(f, binary.resolve(strict=True), env)
                mixed_exhaustion_page(f, binary.resolve(strict=True), env)
                held_page(f, binary.resolve(strict=True), env)
                # R4 checks execution, job, workflow, task AND event snapshots,
                # not just the final cursor. Both call their production tick.
                drift(f, binary.resolve(strict=True), env)
                registration_drift(f, binary.resolve(strict=True), env)
                side_branches(f, binary.resolve(strict=True), env)
            finally:
                f.close()


if __name__ == '__main__':
    main()
