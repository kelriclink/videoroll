#!/usr/bin/env python3
"""Real local-only pool, synthetic MP4, PG18 Unix socket, no other consumers."""
import argparse
from contextlib import contextmanager
import ctypes
import hashlib
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check

ROLE = "download-ordinary-local-pool"
LEAF = "download-ordinary-local-worker"
GATE = "VIDEOROLL_C_ENABLE_ORDINARY_LOCAL_POOL"
LOCAL = "VIDEOROLL_C_ENABLE_ORDINARY_LOCAL_WORKER"
COUNT = "VIDEOROLL_V2_WORKERS"


def children(pid):
    return [int(s) for s in Path(f"/proc/{pid}/task/{pid}/children").read_text().split()]


def wait_for(p, check, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        assert p.poll() is None
        result = check()
        if result:
            return result
        time.sleep(.02)
    raise AssertionError("worker deadline exceeded")


def freeze_probe(p, workers):
    # Freeze just the direct FFprobe of a verified slot. Use pidfd and
    # recheck ancestry after opening it, so a PID cannot be recycled.
    deadline = time.monotonic() + 7
    while time.monotonic() < deadline and p.poll() is None:
        for worker in workers:
            for probe in children(worker):
                try:
                    fd = os.pidfd_open(probe)
                    try:
                        if (worker in children(p.pid) and probe in children(worker) and
                                Path(f"/proc/{probe}/exe").readlink() == Path("/usr/bin/ffprobe")):
                            signal.pidfd_send_signal(fd, signal.SIGSTOP)
                            return worker, probe
                    finally:
                        os.close(fd)
                except (ProcessLookupError, FileNotFoundError):
                    continue
        time.sleep(.002)
    raise AssertionError("missing real probe")


def exercise(f, binary, minimal):
    sql = f.sql
    store = f.root / "media"
    store.mkdir()
    mp4 = f.root / "fixture.mp4"
    subprocess.run(["/usr/bin/ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=160x90:d=1",
                    "-threads", "1", "-c:v", "mpeg4", mp4], env=f.env, timeout=10, check=True)
    content = mp4.read_bytes()
    sha = hashlib.sha256(content).hexdigest()
    env = dict(f.env, DATABASE_URL=f.db, VIDEOROLL_V2_STORAGE_ROOT=str(store),
               VIDEOROLL_V2_INTERNAL_TOKEN=f.token, VIDEOROLL_V2_YT_DLP="/bin/false")
    env.update({GATE: "true", LOCAL: "true"})

    def seed(priority):
        task, flow, job = (str(uuid4()) for _ in range(3))
        key = f"v2/raw/{task}/fixture/source.mp4"
        path = store / key
        path.parent.mkdir(parents=True)
        path.write_bytes(content)
        sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)
             VALUES('{task}','local','own','created','rust',{priority});
            INSERT INTO vr2_workflows(id,task_id,state,current_stage,generation,configuration)
             VALUES('{flow}','{task}','running','download',1,'{{}}');
            INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,workflow_id,task_id,stage,generation,max_attempts)
             VALUES('{job}','vr2:{flow}:download:1','pending','rust-v2','{flow}','{task}','download',1,4);
            INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
             VALUES(gen_random_uuid(),'{task}','video_raw','{key}','{sha}',{len(content)})""")
        return job

    @contextmanager
    def pool(expected, raw=None):
        settings = {**env, COUNT: raw} if raw is not None else env
        with subprocess.Popen([binary, ROLE], cwd=f.root, env=settings, start_new_session=True) as p:
            try:
                def started():
                    ids = children(p.pid)
                    if len(ids) != expected:
                        return None
                    if all(Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")[1:2] == [LEAF.encode()] for pid in ids):
                        return ids
                ids = wait_for(p, started)
                yield p, ids
            finally:
                if p.poll() is None:
                    p.terminate()
                    p.wait(timeout=8)

    sql("""INSERT INTO app_settings(key,value_json) VALUES
        ('workflow.global_pause','{"paused":true}'),
        ('workflow.youtube_download_concurrency','{"max_concurrent":2}')""")
    for exe, args, flags in [(minimal, [ROLE], {}), (binary, [ROLE], {GATE: "1"}),
                             (binary, [ROLE], {LOCAL: "TRUE"}),
                             (binary, [ROLE], {"VIDEOROLL_V2_REMOTE_RENDER": "true"}),
                             (binary, ["worker-group", ROLE], {"VIDEOROLL_C_ENABLE_WORKER_GROUP": "true"})]:
        assert subprocess.run([exe, *args], env={**env, **flags}, cwd=f.root, timeout=4,
                              capture_output=True).returncode == 2
    for raw, expected in (("+99", 32), ("+", 2), ("-1", 2), ("3 ", 2), ("18446744073709551616", 2)):
        out = subprocess.check_output([binary, "config-check"], env={**env, COUNT: raw},
                                      cwd=f.root, text=True, timeout=3)
        assert f" workers={expected} " in out
    for raw, count in [(None, 2), ("0", 1), (" +4", 2), ("+3", 3)]:
        with pool(count, raw) as (p, ids):
            time.sleep(.15)
            assert children(p.pid) == ids
            p.send_signal(signal.SIGINT)
            assert p.wait(timeout=8) == 0
    print("PASS separate gates, group exclusion, default, clamp, optional plus, invalid count, idle SIGINT", flush=True)

    jobs = [seed(i) for i in (80, 70, 60, 50)]
    sql("INSERT INTO operation_inbox(id,operation_key,status,lease_until) "
        "VALUES(gen_random_uuid(),'youtube-download:legacy','processing',now()+interval '1 hour')")
    def active():
        return sql("SELECT id FROM vr2_jobs WHERE state='running' ORDER BY id").splitlines()

    with pool(3, "+3") as (p, ids):
        assert not active()
        sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
        first, a = freeze_probe(p, ids)
        time.sleep(3.3)  # other idle slots poll while one legacy lease still occupies capacity
        assert active() == jobs[:1]
        sql("DELETE FROM operation_inbox WHERE operation_key='youtube-download:legacy'")
        second, b = freeze_probe(p, [i for i in ids if i != first])
        assert first != second and active() == sorted(jobs[:2])
        p.terminate()
        assert p.wait(timeout=8) == 0
        assert not any(Path(f"/proc/{pid}").exists() for pid in [*ids, a, b])
    assert sql("SELECT count(*) FROM vr2_jobs WHERE attempts=0 AND state='pending' AND lease_token IS NULL") == "4"
    assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.ordinary_scope_deferred'") == "2"
    print("PASS 3 slots share capacity 2 with legacy lease, concurrent real probes, clean refund and reap", flush=True)

    sql("UPDATE operation_inbox SET available_at=now() WHERE stage='download'")
    with pool(2) as (p, ids):
        wait_for(p, lambda: sql("SELECT count(*) FROM vr2_jobs WHERE stage='download' AND state='succeeded'") == "4")
        p.terminate()
        assert p.wait(timeout=8) == 0
    assert sql("""SELECT count(*) FROM vr2_jobs d JOIN vr2_jobs s USING (workflow_id,task_id)
        WHERE d.stage='download' AND d.attempts=1 AND s.state='pending' AND s.attempts=0
          AND d.operation_key='vr2:'||d.workflow_id||':download:1'
          AND s.operation_key='vr2:'||s.workflow_id||':subtitle:1'
          AND (SELECT count(*) FROM workflow_events e WHERE e.job_id=d.id AND e.kind='job.succeeded')=1""") == "4"
    print("PASS controlled restart after confirmed refunds, one completion and pending subtitle per task", flush=True)

    # A statement can return a claim and still lose the transaction at COMMIT.
    failed = seed(90)
    sql("""CREATE FUNCTION fail_claim() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN RAISE EXCEPTION 'fixture commit failure'; END $$;
        CREATE CONSTRAINT TRIGGER fail_claim AFTER INSERT ON workflow_events
          DEFERRABLE INITIALLY DEFERRED FOR EACH ROW WHEN (NEW.kind='job.claimed')
          EXECUTE FUNCTION fail_claim();
        INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{"paused":true}')""")
    with pool(2) as (p, ids):
        sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
        assert p.wait(timeout=10) == 1
        assert not any(Path(f"/proc/{pid}").exists() for pid in ids)
    assert sql(f"SELECT state,attempts FROM vr2_jobs WHERE id='{failed}'") == "pending|0"
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{failed}'") == "0"
    sql(f"DROP TRIGGER fail_claim ON workflow_events; UPDATE operation_inbox SET available_at=now()+interval '1 day' "
        f"WHERE id='{failed}'")
    print("PASS deferred claim COMMIT failure stops pool, no restart and no durable attempt", flush=True)

    # Become the subreaper only for this test so we can verify the killed
    # worker’s stopped probe exits rather than leaving a zombie to PID 1.
    assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0
    sql("""INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{"paused":true}')""")
    lost = seed(95)
    with pool(2) as (p, ids):
        sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
        owner, probe = freeze_probe(p, ids)
        assert active() == [lost]
        fd = os.pidfd_open(owner)
        try:
            assert owner in children(p.pid) and probe in children(owner)
            signal.pidfd_send_signal(fd, signal.SIGKILL)
        finally:
            os.close(fd)
        assert p.wait(timeout=8) == 1
        assert not any(Path(f"/proc/{pid}").exists() for pid in ids)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            pid, status = os.waitpid(probe, os.WNOHANG)
            if pid:
                assert os.waitstatus_to_exitcode(status) == -signal.SIGKILL
                break
            time.sleep(.02)
        else:
            os.kill(probe, signal.SIGKILL)
            os.waitpid(probe, 0)
            raise AssertionError("probe outlived slot")
    assert active() == [lost]
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{lost}'") == "1"
    print("PASS killed slot stops siblings and its stopped probe; no automatic restart or lease rewrite", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--c", type=Path, required=True)
    parser.add_argument("--minimal", type=Path, required=True)
    parser.add_argument("--parent-netns", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vr-local-pool-") as tmp:
        env = {"PATH": PATH, "HOME": tmp}
        namespace_check(env, args.parent_netns)
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            exercise(f, args.c.resolve(strict=True), args.minimal.resolve(strict=True))
        finally:
            f.close()


if __name__ == "__main__":
    main()
