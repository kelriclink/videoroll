#!/usr/bin/env python3
"""Run in unshare -n with loopback up; uses a private PG18 Unix socket only."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.request import urlopen
from uuid import uuid4

os.environ.setdefault('VIDEOROLL_RUST_TEST_BINARY', '/bin/false')  # shared C/Rust helpers
import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from claim_cleanup_contention import enroll, held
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


def seed(root, priority, *, missing=False, no_asset=False, pinned=False):
    task, workflow, job, execution = [str(uuid4()) for _ in range(4)]
    key = f'v2/raw/{task}/source.mp4'
    path = root / key
    data = b'fixture video'
    if not missing:
        path.parent.mkdir(parents=True)
        path.write_bytes(data)
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
        VALUES('{task}','local','own','downloaded','rust',{priority});
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{workflow}','{task}',1,'running','render','{{}}');
        INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,external_ticket,available_at)
        VALUES('{job}','{workflow}','{task}','render',1,'fixture:{job}','awaiting','{execution}',now());
        INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,state)
        VALUES('{execution}','{job}','{task}','{workflow}','queued');""")
    if not no_asset:
        f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,size_bytes) "
              f"VALUES(gen_random_uuid(),'{task}','video_raw','{key}',{len(data)})")
    if pinned:
        digest = sha256(data).hexdigest()
        f.sql(f"""UPDATE assets SET sha256='{digest}' WHERE storage_key='{key}';
            UPDATE vr2_workflows SET configuration=jsonb_build_object('after_render_publish',true,
                'after_render_input',jsonb_build_object('key','{key}','sha256','{digest}')) WHERE id='{workflow}';
            INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result,available_at)
            VALUES(gen_random_uuid(),'{workflow}','{task}','subtitle',1,'sub:{job}','succeeded','{{"no_speech":true}}',now());""")
    return execution, path


def check_queue(root, port, worker):
    missing, _ = seed(root, 103, missing=True)
    invalid, _ = seed(root, 102, no_asset=True)
    mismatch, video = seed(root, 101, pinned=True)
    video.write_bytes(b'changed video')
    good, _ = seed(root, 100)
    answer = claim(port, worker)
    assert answer['execution']['id'] == good, answer
    assert answer['render_spec']['artifacts'][0]['sha256'] == sha256(b'fixture video').hexdigest()
    assert f.sql(f"SELECT count(*) FROM vr2_render_executions WHERE id IN ('{missing}','{invalid}','{mismatch}') "
                 "AND attempt=1 AND state='queued' AND lease_until>now() AND worker_id IS NULL AND fence_token IS NULL") == '3'
    f.sql(f"UPDATE vr2_render_executions SET state='completed', lease_until=NULL WHERE id='{good}'")
    assert claim(port, worker)['execution'] is None
    print('PASS claim: missing file, invalid spec and digest mismatch yield to healthy work')


def finish(execution):
    f.sql(f"UPDATE vr2_render_executions SET state='completed',lease_until=NULL WHERE id='{execution}'")


def parent_ids(execution):
    return json.loads(f.sql(f"SELECT jsonb_build_object('e',id,'t',task_id,'w',workflow_id,'j',job_id) "
                            f"FROM render_executions WHERE id='{execution}'"))


def execution_snapshot(execution):
    return f.sql(f"SELECT to_jsonb(r)::text FROM render_executions r WHERE id='{execution}'")


PARENT_DRIFT = (
    "UPDATE pipeline_runs SET generation=2 WHERE id='{w}'",
    "UPDATE operation_inbox SET generation=2 WHERE id='{j}'",
    "UPDATE tasks SET stopped_status='downloaded' WHERE id='{t}'",
    "INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) "
    "VALUES(gen_random_uuid(),'{t}',2,'running','download')",
    "UPDATE pipeline_runs SET current_stage='cleanup' WHERE id='{w}'",
    "UPDATE pipeline_runs SET state='paused' WHERE id='{w}'",
    "UPDATE operation_inbox SET external_ticket='another-execution' WHERE id='{j}'",
    "UPDATE operation_inbox SET status='pending' WHERE id='{j}'",
    "UPDATE tasks SET status='canceled' WHERE id='{t}'",
    "UPDATE tasks SET status='failed' WHERE id='{t}'",
    "UPDATE tasks SET status='publishing' WHERE id='{t}'",
    "UPDATE tasks SET status='published' WHERE id='{t}'",
)


def check_parent_before(root, port, worker):
    bad = []
    # Invalid parents must be excluded before both successful preparation and
    # invalid-input backoff; compare every execution column, not just attempts.
    for no_asset in (False, True):
        for change in PARENT_DRIFT:
            execution, _ = seed(root, 300, no_asset=no_asset)
            f.sql(change.format(**parent_ids(execution)))
            bad.append(execution)
    before = [execution_snapshot(e) for e in bad]
    good, _ = seed(root, 100)
    assert claim(port, worker)['execution']['id'] == good
    assert [execution_snapshot(e) for e in bad] == before
    finish(good)
    print('PASS claim R2: 24 pre-claim parent drifts leave all execution columns unchanged; healthy row wins')


def wait_entered(root, pending):
    deadline = time.monotonic() + 5
    while not (root/'entered').exists():
        assert not pending.done() and time.monotonic() < deadline, pending
        time.sleep(.01)


def check_parent_during_hash(root, port, worker):
    # Exercise the final lease, invalid-spec and transient-I/O write paths.
    for outcome in ('valid', 'invalid', 'io'):
        for change in PARENT_DRIFT:
            execution, video = seed(root, 300, pinned=True)
            if outcome == 'invalid':
                video.write_bytes(b'changed video')
            if outcome == 'io':
                (root/'eio').symlink_to(video)
            good, _ = seed(root, 100)
            (root/'target').symlink_to(video)
            with ThreadPoolExecutor(1) as pool:
                pending = pool.submit(claim, port, worker)
                try:
                    wait_entered(root, pending)
                    f.sql(change.format(**parent_ids(execution)))
                    before = execution_snapshot(execution)
                    # The hash holds none of the parent/execution locks.
                    assert f.sql(f"SELECT attempt FROM render_executions WHERE id='{execution}' FOR UPDATE NOWAIT") == '0'
                finally:
                    (root/'target').unlink()
                assert pending.result(timeout=20)['execution']['id'] == good, (outcome, change)
            assert execution_snapshot(execution) == before, (outcome, change)
            finish(good)
            (root/'entered').unlink()
            if outcome == 'io':
                (root/'eio').unlink()
    print('PASS claim R2: 36 hash-time parent drifts fence lease/invalid/I-O writes; healthy rows win')


def check_parent_contention(root, port, worker):
    for table, column in (('tasks', 't'), ('pipeline_runs', 'w'),
                          ('operation_inbox', 'j'), ('render_executions', 'e')):
        blocked, _ = seed(root, 300)
        good, _ = seed(root, 100)
        before = execution_snapshot(blocked)
        with held(f"SELECT id FROM {table} WHERE id='{parent_ids(blocked)[column]}' FOR UPDATE"):
            assert claim(port, worker)['execution']['id'] == good
        assert execution_snapshot(blocked) == before
        finish(good)
        assert claim(port, worker)['execution']['id'] == blocked
        finish(blocked)
    print('PASS claim R2: task/workflow/job/execution contention yields without attempt; retry succeeds')


def check_p2_exceptions(root, port, worker):
    f.sql(f"UPDATE render_workers SET capabilities='{{\"dub_burn_in\":true}}' WHERE id='{worker[0]}'")
    for stage, config, status in (
        ('render', {'parallel_echo': True}, 'downloaded'),
        ('publish', {'parallel_echo': True}, 'rendered'),
        ('render', {'parallel_youdub': True}, 'downloaded'),
        ('publish', {'parallel_youdub': True}, 'rendered'),
        ('dubbing', {'post_publish_p2': str(uuid4())}, 'published'),
    ):
        execution, video = seed(root, 300)
        ids = parent_ids(execution)
        spec = dict(schema_version=1, render_job_id=ids['j'], task_id=ids['t'], mode='dub_burn_in',
                    request={'input_key': str(video.relative_to(root))}, artifacts=[
                        dict(role='input', storage_key=str(video.relative_to(root)),
                             download_url=f'/render-workers/v1/executions/{execution}/artifacts/input',
                             size_bytes=video.stat().st_size, sha256=sha256(video.read_bytes()).hexdigest())])
        f.sql(f"UPDATE tasks SET status='{status}' WHERE id='{ids['t']}';"
              f"UPDATE pipeline_runs SET current_stage='{stage}',request_json={f.literal(json.dumps(config))} WHERE id='{ids['w']}';"
              f"UPDATE operation_inbox SET stage='dubbing' WHERE id='{ids['j']}';"
              f"UPDATE render_executions SET mode='dub_burn_in',render_spec={f.literal(json.dumps(spec))} WHERE id='{execution}'")
        assert claim(port, worker)['execution']['id'] == execution
        finish(execution)
    print('PASS claim R2: both parallel flags at render/publish and published post-P2 explicitly admitted')


def wait_io_retry(executions):
    ids = ','.join(f"'{e}'" for e in executions)
    deadline = time.monotonic() + 35
    while f.sql(f"SELECT count(*) FROM render_executions WHERE id IN ({ids}) AND lease_until>clock_timestamp()") != '0':
        assert time.monotonic() < deadline
        time.sleep(.05)


def check_transient(root, port, worker):
    failed, video = seed(root, 130)
    (root/'eio').symlink_to(video)
    try:
        claim(port, worker, 500)
        good, _ = seed(root, 120)
        assert claim(port, worker)['execution']['id'] == good
        assert f.sql(f"SELECT attempt FROM vr2_render_executions WHERE id='{failed}'") == '0'
        f.sql(f"UPDATE vr2_render_executions SET state='completed', lease_until=NULL WHERE id='{good}'")
    finally:
        (root/'eio').unlink()
    wait_io_retry([failed])
    with ThreadPoolExecutor(6) as pool:
        calls = [pool.submit(claim, port, worker) for _ in range(6)]
        winners = [answer['id'] for call in calls if (answer := call.result()['execution'])]
    assert winners == [failed], winners
    f.sql(f"UPDATE vr2_render_executions SET state='completed', lease_until=NULL WHERE id='{failed}'")
    print('PASS claim: EIO skipped without charge, exactly one winner after recovery')


def check_eight_transient(root, port, worker, db, read_env):
    bad = [seed(root, 200+i) for i in range(8)]
    good, _ = seed(root, 100)
    (root/'eio').mkdir()
    for i, (_, video) in enumerate(bad):
        (root/'eio'/str(i)).symlink_to(video)
    ids = ','.join(f"'{e}'" for e, _ in bad)
    try:
        # All eight slots hit actual EIO, not deterministic missing-file errors.
        claim(port, worker, 500)
        assert f.sql(f"SELECT count(*) FROM vr2_render_executions WHERE id IN ({ids}) AND state='queued' "
                     "AND attempt=0 AND worker_id IS NULL AND fence_token IS NULL AND lease_until>now() "
                     "AND last_error='temporary local input I/O error; retry scheduled'") == '8'
        # A fresh API process must observe the durable cooldown too; an
        # in-memory skip cache would still select the same eight failed rows.
        peer_root = root/'peer'
        peer_root.mkdir()
        peer = f.start(f.C, peer_root, db, extra_env=dict(read_env, VIDEOROLL_V2_STORAGE_ROOT=str(root)))
        try:
            assert claim(peer[2], worker)['execution']['id'] == good
        finally:
            f.stop(peer)
        finish(good)
        # Repeated polls during cooldown do not repeatedly read/charge them.
        time.sleep(5)  # Also cross the ordinary polling interval, not just immediate retries.
        for _ in range(3):
            assert claim(port, worker)['execution'] is None
        assert f.sql(f"SELECT sum(attempt) FROM render_executions WHERE id IN ({ids})") == '0'
    finally:
        for i in range(8):
            (root/'eio'/str(i)).unlink()
        (root/'eio').rmdir()
    wait_io_retry([e for e, _ in bad])
    recovered = []
    for _ in range(8):
        answer = claim(port, worker)
        recovered.append(answer['execution']['id'])
        finish(recovered[-1])
    assert recovered == [e for e, _ in reversed(bad)], recovered
    assert f.sql(f"SELECT min(attempt),max(attempt) FROM render_executions WHERE id IN ({ids})") == '1|1'
    print('PASS claim R3: 8 EIO + 1 healthy, bounded 500 then healthy from fresh API process, repeated polls, all 8 recover at attempt 1')


def slow_read(root):
    # Synchronize with the actual storage read. No time-based assumptions
    # about how quickly the worker enters the hash or finishes it.
    source = root / 'slow.c'
    source.write_text(r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
ssize_t pread(int fd, void *buf, size_t size, off_t offset) {
    ssize_t (*next)(int,void*,size_t,off_t) = dlsym(RTLD_NEXT, "pread");
    struct stat st, target;
    if (!offset && !fstat(fd, &st) && !stat(getenv("SLOW_TARGET"), &target) &&
        st.st_ino == target.st_ino && st.st_dev == target.st_dev) {
        close(open(getenv("SLOW_ENTERED"), O_CREAT|O_WRONLY, 0600));
        for (int i=0; i<1000 && !access(getenv("SLOW_TARGET"), F_OK); i++) usleep(10000);
    }
    for (int i=-1; !offset && i<8; ++i) {
        char key[4096];
        if (i<0) snprintf(key,sizeof(key),"%s",getenv("FAIL_TARGET"));
        else snprintf(key,sizeof(key),"%s/%d",getenv("FAIL_TARGET"),i);
        if (!fstat(fd,&st) && !stat(key,&target) && st.st_ino==target.st_ino && st.st_dev==target.st_dev) {
            errno=EIO;
            return -1;
        }
    }
    return next(fd,buf,size,offset);
}
''')
    so = root / 'slow.so'
    subprocess.run(['cc', '-shared', '-fPIC', source, '-ldl', '-o', so], check=True)
    return {'LD_PRELOAD': str(so), 'SLOW_TARGET': str(root/'target'), 'SLOW_ENTERED': str(root/'entered'),
            'FAIL_TARGET': str(root/'eio')}


def check_slow(root, port, worker):
    execution, video = seed(root, 200, pinned=True)
    other, _ = seed(root, 150)
    second = enroll(port, 1)
    (root/'target').symlink_to(video)
    with ThreadPoolExecutor(1) as pool:
        pending = pool.submit(claim, port, worker)
        try:
            wait_entered(root, pending)
            with urlopen(f'http://127.0.0.1:{port}/health', timeout=2) as response:
                assert response.status == 200
            assert f.sql("SELECT pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))") == 't'
            worker_request(port, worker[0]+'/heartbeat', {'status':'busy','resources':{}}, worker[1])
            assert claim(port, second)['execution']['id'] == other
            assert not pending.done()
            assert f.sql(f"SELECT attempt FROM vr2_render_executions WHERE id='{execution}' FOR UPDATE NOWAIT") == '0'
            # No stale lease if an administrator pauses work during hashing.
            f.sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}') "
                  "ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
        finally:
            (root/'target').unlink()
        assert pending.result(timeout=20)['execution'] is None
    f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
    assert claim(port, worker)['execution']['id'] == execution
    assert f.sql(f"SELECT attempt=1 AND lease_until>clock_timestamp()+interval '235 seconds' "
                 f"FROM vr2_render_executions WHERE id='{execution}'") == 't'
    print('PASS claim: slow hash frees loop, worker and scheduler; pause rechecked, full lease issued')


def run(root):
    db = init(root)
    read_env = slow_read(root)
    api = f.start(f.C, root, db, extra_env=read_env)
    try:
        port = api[2]
        worker = enroll(port, 1)
        check_errors(port, worker)
        for check in (check_queue, check_transient):
            worker_request(port, worker[0]+'/heartbeat', {'status':'busy','resources':{}}, worker[1])
            check(root, port, worker)
        # Launch the independent API before seeding intentionally inconsistent
        # parents; its startup reconciliation is not part of the claim test.
        check_eight_transient(root, port, worker, db, read_env)
        for check in (check_parent_before, check_parent_during_hash, check_parent_contention,
                      check_p2_exceptions, check_slow):
            worker_request(port, worker[0]+'/heartbeat', {'status':'busy','resources':{}}, worker[1])
            check(root, port, worker)
    except BaseException:
        print('API log on regression failure:\n' + (root/(f.C.name+'.log')).read_text()[-8000:])
        raise
    finally:
        f.stop(api)


if __name__ == '__main__':
    assert len(f.sh('ip', '-o', 'link', 'show').splitlines()) == 1 and not f.sh('ip', 'route', 'show')
    with tempfile.TemporaryDirectory(prefix='vr-claim-') as tmp:
        try:
            run(Path(tmp))
        finally:
            if f.created:
                f.sh('docker', 'rm', '-f', '-v', f.CONTAINER)
