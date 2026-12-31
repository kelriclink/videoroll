#!/usr/bin/env python3
"""Run in unshare -n with loopback up; uses a private PG18 Unix socket only."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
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
    with ThreadPoolExecutor(6) as pool:
        calls = [pool.submit(claim, port, worker) for _ in range(6)]
        winners = [answer['id'] for call in calls if (answer := call.result()['execution'])]
    assert winners == [failed], winners
    f.sql(f"UPDATE vr2_render_executions SET state='completed', lease_until=NULL WHERE id='{failed}'")
    print('PASS claim: EIO skipped without charge, exactly one winner after recovery')


def slow_read(root):
    # Synchronize with the actual storage read. No time-based assumptions
    # about how quickly the worker enters the hash or finishes it.
    source = root / 'slow.c'
    source.write_text(r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
ssize_t pread(int fd, void *buf, size_t size, off_t offset) {
    ssize_t (*next)(int,void*,size_t,off_t) = dlsym(RTLD_NEXT, "pread");
    struct stat st, target;
    if (!offset && !fstat(fd, &st) && !stat(getenv("FAIL_TARGET"), &target) &&
        st.st_ino == target.st_ino && st.st_dev == target.st_dev) {
        errno = EIO;
        return -1;
    }
    if (!offset && !fstat(fd, &st) && !stat(getenv("SLOW_TARGET"), &target) &&
        st.st_ino == target.st_ino && st.st_dev == target.st_dev) {
        close(open(getenv("SLOW_ENTERED"), O_CREAT|O_WRONLY, 0600));
        for (int i=0; i<1000 && !access(getenv("SLOW_TARGET"), F_OK); i++) usleep(10000);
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
            deadline = time.monotonic() + 5
            while not (root/'entered').exists():
                assert not pending.done() and time.monotonic() < deadline, pending
                time.sleep(.01)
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
        assert pending.result(timeout=5)['execution'] is None
    f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
    assert claim(port, worker)['execution']['id'] == execution
    assert f.sql(f"SELECT attempt=1 AND lease_until>clock_timestamp()+interval '235 seconds' "
                 f"FROM vr2_render_executions WHERE id='{execution}'") == 't'
    print('PASS claim: slow hash frees loop, worker and scheduler; pause rechecked, full lease issued')


def run(root):
    db = init(root)
    api = f.start(f.C, root, db, extra_env=slow_read(root))
    try:
        port = api[2]
        worker = enroll(port, 1)
        check_errors(port, worker)
        check_queue(root, port, worker)
        check_transient(root, port, worker)
        check_slow(root, port, worker)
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
