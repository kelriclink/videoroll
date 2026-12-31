#!/usr/bin/env python3
"""Recover old receipts and dispatch fresh work in a single resident render tick."""
import subprocess
import tempfile
import time
from pathlib import Path
from types import SimpleNamespace

from render_worker import f, job_state, remote_receipt, seed, setting, sql, worker
from render_receipt_worker_resident import seed as seed_receipt, status, success


def expect_recovery_and_dispatch(root, env, queued):
    assert job_state(queued) == ["pending", 0, None, None, None, None]
    with worker(root, env) as process:
        end = time.monotonic() + 25
        while time.monotonic() < end:
            log = (root / "render-worker.log").read_text()
            assert process.poll() is None and "iteration failed" not in log, log
            if "render-worker processed=1 settled=0 exhausted=0 recovered=1" in log:
                break
            time.sleep(.1)
        else:
            raise AssertionError((job_state(queued), log))
        remote_receipt(queued)
    print("PASS single-connection resident tick: processed=1 recovered=1; new job awaiting", flush=True)


def run(root, db):
    env = f.env_for(root, db)
    remote_env = dict(env, VIDEOROLL_V2_REMOTE_RENDER="true")
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False,
                                      "video_crf": 20, "video_preset": "veryfast"})
    raw = root / "sample.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:d=2",
                    "-threads", "1", "-c:v", "mpeg4", str(raw)], check=True, timeout=15)
    fixture = SimpleNamespace(root=root, sql=sql)

    terminal = seed_receipt(fixture, state="failed", lease=None, proof=False)
    assert status(fixture, terminal) == "failed|awaiting|true"
    expect_recovery_and_dispatch(root, remote_env, seed(root, env, raw))
    assert status(fixture, terminal) == "failed|failed|true"
    print("PASS old terminal receipt settled as failed", flush=True)

    upload = seed_receipt(fixture)
    corrupt = seed_receipt(fixture, corrupt=True)
    assert status(fixture, upload) == "uploading|awaiting|false"
    expect_recovery_and_dispatch(root, remote_env, seed(root, env, raw))
    success(fixture, upload)
    assert status(fixture, corrupt) == "uploading|awaiting|false"
    assert sql(f"SELECT updated_at > now()-interval '30 seconds' "
               f"FROM render_executions WHERE id='{corrupt[0]}'") == "t"
    print("PASS expired upload settled; corrupt upload deferred without blocking dispatch", flush=True)


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-render-worker-recovery-") as work:
            run(Path(work), f.initialize())
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
