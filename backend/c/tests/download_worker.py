#!/usr/bin/env python3
"""C API + resident C downloader. Disposable PG18, local video, no Rust process."""
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import threading
from contextlib import contextmanager
from http.server import ThreadingHTTPServer

# The shared Docker fixture imports a Rust binary path even in C-only tests.
os.environ["VIDEOROLL_RUST_TEST_BINARY"] = "/nonexistent/no-rust-worker"
import source_recovery_differential as f
from auto_youtube_differential import call
from download_ordinary_claim_differential import seed, sql
from download_ordinary_next_differential import setting, events
from download_ordinary_reuse_differential import item, snap, wait, stop
from download_ordinary_run_differential import FAKE, snapshot
from downloaded_cover_differential import Proxy


@contextmanager
def worker(env):
    proc = subprocess.Popen([str(f.C), "download-worker"], env=env)
    try:
        yield proc
    finally:
        if proc.poll() is None:
            stop(proc)


def progress(port, task):
    code, body = f.request(port, f"/api/v1/tasks/{task}/youtube_download_progress")
    assert code == 200, (code, body)
    return body


def state(entry):
    return sql(f"SELECT state FROM vr2_jobs WHERE id='{entry[2]}'")


def download_fixture(root, db, proxy, mode):
    media = root / "fixture.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=160x90:d=1",
                    "-threads", "1", "-c:v", "mpeg4", str(media)], check=True, timeout=20)
    fake = root / "fake.py"
    fake.write_text(FAKE)
    fake.chmod(0o700)
    ready, release = root / "ready", root / "release"
    info = root / "info.json"
    info.write_text(json.dumps({"id": "0123456789A", "title": "fixture", "duration": 1,
                                "thumbnail": "http://i.ytimg.com/blue"}))
    env = dict(f.env_for(root, db), VIDEOROLL_V2_YT_DLP=str(fake), MODE=mode,
               MEDIA=str(media), INFO=str(info), READY=str(ready), RELEASE=str(release),
               CALLS=str(root / "calls"))
    setting("youtube.settings", {"cookies_enabled": False, "parallel_download_enabled": False,
                                 "proxy": f"http://127.0.0.1:{proxy.server_port}"})
    setting("workflow.global_pause", {"paused": True})
    setting("workflow.youtube_download_concurrency", {"max_concurrent": 1})
    return env, media


def run(root, db, port, proxy):
    env, media = download_fixture(root, db, proxy, "hold")
    ready, release = Path(env["READY"]), Path(env["RELEASE"])
    for key, value in (("REMOTE_RENDER", "true"), ("WORKER_GATEWAY", "http://127.0.0.1:1"),
                       ("DUBBING_BACKEND", "index-echo")):
        result = subprocess.run([str(f.C), "download-worker"], timeout=5,
                                env={**env, "VIDEOROLL_V2_" + key: value}, capture_output=True)
        assert result.returncode == 2 and b"local execution" in result.stderr, result

    payload = {"url": "https://youtu.be/0123456789A", "auto_publish": False}
    code, body = call(port, payload)
    assert code == 201 and not body["deduped"], (code, body)
    task = body["task_id"]
    flow, job = sql(f"SELECT workflow_id,id FROM vr2_jobs WHERE task_id='{task}' AND stage='download'").split("|")
    entry = (task, flow, job)
    assert progress(port, task)["status"] == "queued"
    assert sql(f"SELECT max_attempts FROM vr2_jobs WHERE id='{job}'") == "4"

    # An exhausted claim is terminal even under pause. Other stages and
    # synchronous or incomplete recovery requests must remain untouched.
    expired = dict(state="running", attempts=1, until="now()-interval '1 minute'")
    exhausted = seed(**expired)
    excluded = [seed(**expired, cfg={"manual_download_only": True}),
                seed(**expired, cfg={"source_recovery": {}}),
                seed(**expired, stage="subtitle", workflow_stage="subtitle")]
    with worker(env) as proc:
        wait(lambda: state(exhausted) == "failed")
        assert state(entry) == "pending" and not ready.exists()
        assert all(state(other) == "running" for other in excluded)
        setting("workflow.global_pause", {"paused": False})
        wait(ready.exists)
        assert progress(port, task)["active"] is True
        code, replay = call(port, payload)
        assert code == 200 and replay["deduped"] and replay["task_id"] == task
        other = item(root, media)
        proc.terminate()
        release.touch()
        assert proc.wait(timeout=25) == 0
        assert snap(other)["job"]["state"] == "pending"
    result = snapshot(entry)
    assert result["job"]["state"] == "succeeded" and result["job"]["lease_cleared"], result
    assert result["subtitle"]["state"] == "pending" and events(entry) == 1
    assert sum(a["kind"] == "video_raw" for a in result["assets"]) == 1
    final = progress(port, task)
    assert final["status"] == "completed" and final["progress"] == 100, final
    assert final["downloaded_bytes"] == media.stat().st_size
    print("PASS C-only API admission, pause, dedupe, progress, SIGTERM drain and subtitle handoff")

    # Kill the C process during a probe, after its claim has committed.
    # The inert child observes parent exit and cannot modify the media.
    retry = item(root, media)
    sql(f"UPDATE operation_inbox SET max_attempts=4 WHERE id='{retry['job']}';"
        f"UPDATE tasks SET priority=500 WHERE id='{retry['task']}'")
    probe = root / "probe.py"
    probe.write_text("""#!/usr/bin/env python3
import os, pathlib, time
parent = os.getppid()
pathlib.Path(os.environ['PROBE_READY']).touch()
for _ in range(200):
    if os.getppid() != parent:
        break
    time.sleep(.05)
""")
    probe.chmod(0o700)
    probe_ready = root / "probe-ready"
    with worker(dict(env, VIDEOROLL_V2_FFPROBE=str(probe), PROBE_READY=str(probe_ready))) as proc:
        wait(probe_ready.exists)
        assert snap(retry)["job"]["state"] == "running"
        proc.kill()
        assert proc.wait(timeout=5) == -signal.SIGKILL
    assert snap(retry)["subtitle"] is None
    before = sql("SELECT coalesce(string_agg(pid::text,','),'0') FROM pg_stat_activity "
                 "WHERE application_name='videoroll-c-backend'")
    with worker(env) as proc:
        # The restarted process respects the still-live lease. Move its
        # deadline in the fixture instead of waiting three minutes.
        wait(lambda: sql("SELECT count(*) FROM pg_stat_activity WHERE application_name='videoroll-c-backend' "
                         f"AND pid NOT IN ({before}) AND state='idle' AND query='COMMIT'") == "1")
        assert snap(retry)["job"]["attempts"] == 1 and snap(other)["job"]["state"] == "pending"
        sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 minute' WHERE id='{retry['job']}'")
        wait(lambda: snap(retry)["job"]["state"] == snap(other)["job"]["state"] == "succeeded")
        assert snap(retry)["job"]["attempts"] == 2 and snap(other)["job"]["attempts"] == 1
        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{retry['job']}' AND kind='job.succeeded'") == "1"
        assert sql("SELECT pg_terminate_backend(pid) FROM pg_stat_activity "
                   f"WHERE application_name='videoroll-c-backend' AND pid NOT IN ({before})") == "t"
        after = item(root, media)
        wait(lambda: snap(after)["job"]["state"] == "succeeded", seconds=30)
        proc.send_signal(signal.SIGINT)
        assert proc.wait(timeout=2) == 0
    assert events(entry) == 1 and snapshot(entry) == result
    assert all(state(other) == "running" for other in excluded)
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{exhausted[2]}' "
               "AND kind='job.failed_attempt'") == "1"
    print("PASS restart, consecutive claims, expired lease, scoped exhaustion, DB reconnect and idle SIGINT")


def main(suite=run):
    proxy = ThreadingHTTPServer(("127.0.0.1", 0), Proxy)
    thread = threading.Thread(target=proxy.serve_forever, daemon=True)
    thread.start()
    try:
        db = f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-c-worker-") as path:
            root = Path(path)
            api = f.start(f.C, root, db)
            try:
                suite(root, db, api[2], proxy)
            finally:
                f.stop(api)
    finally:
        proxy.shutdown()
        proxy.server_close()
        thread.join(timeout=3)
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
