#!/usr/bin/env python3
"""Exercise the C resident render scheduler with disposable PostgreSQL and FFmpeg."""
from contextlib import contextmanager
import os
from pathlib import Path
import subprocess
import tempfile
import time

os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/nonexistent/no-rust-worker")
import source_recovery_differential as f
from native_subtitle_snapshot_differential import setting, sql
from render_dispatch_differential import job_state, receipt as remote_receipt, seed
from render_local_differential import receipt as local_receipt


@contextmanager
def worker(root, env):
    with (root / "render-worker.log").open("w+") as log:
        p = subprocess.Popen([str(f.C), "render-worker"], env=env, stdout=log, stderr=log)
        try:
            yield p
        finally:
            if p.poll() is None:
                p.terminate()
            try:
                status = p.wait(timeout=20)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait(timeout=5)
                raise
            log.seek(0)
            assert status == 0, log.read()


def expect(p, entry, state, seconds=25):
    end = time.monotonic() + seconds
    while time.monotonic() < end and p.poll() is None:
        if job_state(entry)[0] == state:
            return
        time.sleep(.25)
    raise AssertionError((state, job_state(entry), p.poll(),
                          (entry["root"] / "render-worker.log").read_text()))


def run(root, db):
    env = f.env_for(root, db)
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False,
                                      "video_crf": 20, "video_preset": "veryfast"})
    raw = root / "sample.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:d=2",
                    "-threads", "1", "-c:v", "mpeg4", str(raw)], check=True, timeout=15)
    for setting_key, value in (("WORKER_GATEWAY", "http://127.0.0.1:1"), ("DUBBING_BACKEND", "index-echo")):
        invalid = subprocess.run([str(f.C), "render-worker"], env=dict(env, **{"VIDEOROLL_V2_" + setting_key: value}),
                                 capture_output=True, text=True, timeout=10)
        assert invalid.returncode == 2, invalid
    leave = seed(root, env, raw, {"render": {"burn_in": False, "soft_sub": False}})
    sql(f"UPDATE vr2_jobs SET attempts=max_attempts WHERE workflow_id='{leave['ids'][1]}' AND stage='subtitle';"
        f"UPDATE vr2_jobs SET state='pending' WHERE workflow_id='{leave['ids'][1]}' AND stage='subtitle'")
    # Keep an unrelated exhausted subtitle on its current stage. The render
    # worker must not treat this as permission to own the subtitle queue.
    sql(f"UPDATE vr2_workflows SET current_stage='subtitle' WHERE id='{leave['ids'][1]}'")
    first, second = (seed(root, env, raw, {"render": {"burn_in": False, "soft_sub": False}}, priority=n)
                     for n in (100, 0))
    exhausted = seed(root, env, raw)
    sql(f"UPDATE vr2_jobs SET attempts=max_attempts,state='running',lease_token=gen_random_uuid(),"
        f"lease_until=now()-interval '1 second' WHERE id='{exhausted['render']}'")
    setting("workflow.global_pause", {"paused": True})
    with worker(root, env) as p:
        expect(p, exhausted, "failed")
        assert job_state(first) == ["pending", 0, None, None, None, None]
        assert job_state(second) == ["pending", 0, None, None, None, None]
        assert sql(f"SELECT state FROM vr2_jobs WHERE id='{leave['ids'][2]}'") == "pending"
        setting("workflow.global_pause", {"paused": False})
        expect(p, first, "succeeded")
        expect(p, second, "succeeded")
        local_receipt(first, "dubbing")
        local_receipt(second, "dubbing")
        assert sql(f"SELECT (SELECT started_at FROM vr2_jobs WHERE id='{first['render']}') <= "
                   f"(SELECT started_at FROM vr2_jobs WHERE id='{second['render']}')") == "t"
    print("PASS resident local render respects pause, priority, attempts, stage ownership and graceful shutdown")

    remote = seed(root, env, raw)
    with worker(root, dict(env, VIDEOROLL_V2_REMOTE_RENDER="true")) as p:
        expect(p, remote, "awaiting")
        remote_receipt(remote)
    assert job_state(remote)[1] == 1
    print("PASS resident remote render creates one durable Worker execution and stops cleanly")


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-render-worker-") as work:
            run(Path(work), f.initialize())
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
