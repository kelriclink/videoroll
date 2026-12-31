"""Exercise C historical P2 admission and its durable FFmpeg worker.

Run only against the disposable videoroll-worker-test PostgreSQL database.
"""

from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shlex
import signal
import socket
import subprocess
import time
import urllib.error
import urllib.request
import uuid


ROOT = Path(os.environ.get("VIDEOROLL_V2_STORAGE_ROOT", "/dev/shm/videoroll-p2-test"))
ROOT.mkdir(parents=True, exist_ok=True)
DATABASE_URL = os.environ.get(
    "DATABASE_URL", "postgresql://postgres@127.0.0.1:55432/postgres"
)
TOKEN = "isolated-" + uuid.uuid4().hex + uuid.uuid4().hex
CONTAINER = os.environ.get("VIDEOROLL_C_TEST_POSTGRES", "videoroll-worker-test")
DATABASE = os.environ.get("VIDEOROLL_C_TEST_DATABASE", "postgres")
DOCKER = ["docker", "--host=unix:///var/run/docker.sock", "exec", CONTAINER]
BINARY = Path(
    os.environ.get(
        "VIDEOROLL_C_TEST_BINARY",
        str(Path(__file__).resolve().parents[1] / ".deps/cmake-build/videoroll-c"),
    )
)


def sql(statement):
    return subprocess.check_output(
        DOCKER
        + [
            "psql",
            "-U",
            "postgres",
            "-d",
            DATABASE,
            "-Atq",
            "-v",
            "ON_ERROR_STOP=1",
            "-c",
            statement,
        ],
        text=True,
    ).strip()


def literal(value):
    return "'" + value.replace("'", "''") + "'"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def call(base, method, path, body=None, expected=200):
    request = urllib.request.Request(
        base + path,
        None if body is None else json.dumps(body).encode(),
        {
            "Content-Type": "application/json",
            "x-videoroll-v2-internal-token": TOKEN,
        },
        method=method,
    )
    try:
        response = urllib.request.urlopen(request, timeout=10)
    except urllib.error.HTTPError as error:
        response = error
    payload = json.load(response)
    assert response.status == expected, (path, response.status, payload)
    return payload


def seed(video, audio, srt, corrupt_srt=False):
    task, render, dubbing, execution, worker = [uuid.uuid4() for _ in range(5)]
    video_key = f"raw/{task}/source.mp4"
    audio_key = f"dub/{task}/audio/mixed-{digest(audio)}.m4a"
    srt_key = f"sub/{task}/dubbed-{digest(srt)}.srt"
    for key, contents in (
        (video_key, video),
        (audio_key, audio),
        (srt_key, srt + (b"corrupt" if corrupt_srt else b"")),
    ):
        path = ROOT / key
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(contents)

    request_json = {
        "dubbing_job_id": str(dubbing),
        "input_key": video_key,
        "audio_key": audio_key,
        "srt_key": srt_key,
        "burn_in": True,
        "runtime_profile": False,
        "render": {
            "video_codec": "h264",
            "video_preset": "fast",
            "video_crf": 23,
            "ass_style": "clean_white",
            "primary_font_scale_percent": 100,
            "secondary_font_scale_percent": 100,
        },
    }
    output_json = {
        "render_job_id": str(render),
        "source_video_key": video_key,
        "audio_key": audio_key,
        "aligned_srt_key": srt_key,
        "youdub": {"task_id": str(dubbing), "stage": "rendering_p2"},
    }
    sql(
        f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','own','published','rust');
        INSERT INTO render_workers(id,worker_key,name,platform)
        VALUES('{worker}','{worker}','historical P2 fixture','linux');
        INSERT INTO dubbing_jobs(id,task_id,status,output_json)
        VALUES('{dubbing}','{task}','failed',{literal(json.dumps(output_json))}::jsonb);
        INSERT INTO render_jobs(id,task_id,status,operation_key,request_json)
        VALUES('{render}','{task}','failed','youdub:p2-render:{dubbing}',
               {literal(json.dumps(request_json))}::jsonb);
        INSERT INTO render_executions(id,render_job_id,worker_id,state)
        VALUES('{execution}','{render}','{worker}','failed');
        INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
        VALUES(gen_random_uuid(),'{task}','video_raw','{video_key}','{digest(video)}',{len(video)}),
              (gen_random_uuid(),'{task}','dubbing_audio','{audio_key}','{digest(audio)}',{len(audio)});"""
    )
    return task, render, dubbing, execution


def verify(item, expected):
    task, render, dubbing, execution = item
    operation = sql(
        f"SELECT status||':'||attempt_count FROM operation_inbox "
        f"WHERE operation_key='rust-historical-p2-render:{render}'"
    )
    assert operation.startswith(expected + ":"), operation
    target_status = "succeeded" if expected == "completed" else "failed"
    assert sql(f"SELECT status::text FROM render_jobs WHERE id='{render}'") == target_status
    assert sql(f"SELECT status FROM dubbing_jobs WHERE id='{dubbing}'") == target_status
    assert sql(
        f"SELECT (lease_owner IS NULL AND lease_until IS NULL)::text "
        f"FROM dubbing_jobs WHERE id='{dubbing}'"
    ) == "true"
    assert sql(f"SELECT state FROM render_executions WHERE id='{execution}'") == "failed"
    if expected == "completed":
        result = json.loads(
            sql(
                f"SELECT result_json::text FROM operation_inbox "
                f"WHERE operation_key='rust-historical-p2-render:{render}'"
            )
        )
        assert result["historical_dubbing_id"] == str(dubbing), result
        assert sql(
            f"SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='video_dubbed'"
        ) == "1"
        key = result["video_key"]
        assert sql(
            f"SELECT (output_json->>'video_key')||'|'||(output_json->'youdub'->>'stage') "
            f"FROM dubbing_jobs WHERE id='{dubbing}'"
        ) == key + "|done"
        assert sql(
            f"SELECT count(*) FROM storage_objects WHERE storage_key='{key}' "
            "AND state='live'"
        ) == "1"
        assert sql(
            f"SELECT count(*) FROM storage_object_refs WHERE storage_key='{key}' "
            f"AND owner_type='task' AND owner_id='{task}' AND role='video_dubbed'"
        ) == "1"
        output = ROOT / key
        assert output.is_file() and digest(output.read_bytes()) == result["sha256"]
        streams = json.loads(
            subprocess.check_output(
                ["ffprobe", "-v", "error", "-show_entries", "stream=codec_type", "-of", "json", str(output)],
                text=True,
            )
        )["streams"]
        assert {stream["codec_type"] for stream in streams} == {"video", "audio"}
    else:
        assert sql(
            f"SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='video_dubbed'"
        ) == "0"


def operation(item, field="status||':'||attempt_count"):
    return sql(f"SELECT {field} FROM operation_inbox WHERE operation_key='rust-historical-p2-render:{item[1]}'")


def eventually(condition, timeout=8):
    deadline = time.monotonic() + timeout
    while not condition():
        if time.monotonic() >= deadline:
            raise AssertionError(f"condition unmet after {timeout} seconds")
        time.sleep(0.1)


def live_process(pid):
    try:
        state = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0]
    except FileNotFoundError:
        return False
    return state != "Z"


def run_resident_fixture(base, environment, video, audio, srt):
    def enqueue():
        item = seed(video, audio, srt)
        assert call(base, "POST", f"/api/v1/render-management/executions/{item[3]}/requeue",
                    {"reason": "resident historical P2 fixture"})["historical_recovery_status"] == "pending"
        return item

    @contextmanager
    def worker(**overrides):
        log_path = ROOT / f"p2-worker-{uuid.uuid4().hex}.log"
        with log_path.open("wb") as log:
            proc = subprocess.Popen([str(BINARY), "historical-p2-worker"],
                                    env={**environment, **overrides}, stdout=log, stderr=log,
                                    start_new_session=True)
        try:
            yield proc, log_path
        except Exception:
            print(log_path.read_text(errors="replace"), flush=True)
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=9)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=3)

    def stop(proc, sig=signal.SIGTERM, timeout=9):
        proc.send_signal(sig)
        assert proc.wait(timeout=timeout) == 0

    def pause(value):
        sql(f"UPDATE app_settings SET value_json=jsonb_build_object('paused',{value}) "
            "WHERE key='workflow.global_pause'")

    def wrapper(marker, script):
        path = ROOT / f"{marker.name}.sh"
        path.write_text("#!/bin/sh\nset -eu\n" + "\n".join(script) + "\n")
        path.chmod(0o700)
        return str(path)

    @contextmanager
    def fail_commit(table, event, predicate, *, disconnect=False):
        # A deferred constraint trigger runs in COMMIT, not in the UPDATE/INSERT.
        body = ("PERFORM pg_terminate_backend(pg_backend_pid()); PERFORM pg_sleep(1); RETURN NULL;"
                if disconnect else "RAISE EXCEPTION 'synthetic historical P2 commit rejection';")
        sql(f"""CREATE FUNCTION p2_fixture_fail_commit() RETURNS trigger LANGUAGE plpgsql AS $fixture$
            BEGIN {body} END; $fixture$;
            CREATE CONSTRAINT TRIGGER p2_fixture_fail_commit AFTER {event} ON {table}
            DEFERRABLE INITIALLY DEFERRED FOR EACH ROW WHEN ({predicate})
            EXECUTE FUNCTION p2_fixture_fail_commit();""")
        try:
            yield
        finally:
            sql(f"DROP TRIGGER p2_fixture_fail_commit ON {table}; DROP FUNCTION p2_fixture_fail_commit()")

    def await_commit_failure(proc, log_path, timeout=8):
        def logged():
            assert proc.poll() is None, f"worker exited with {proc.returncode}"
            return "unable to commit PostgreSQL transaction" in log_path.read_text()
        eventually(logged, timeout=timeout)

    first = enqueue()
    for denied in ({"VIDEOROLL_V2_NATIVE_OUTBOX_ONLY": "1"},
                   {"VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE": "false"},
                   {"VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL": "1"}, {}):
        pause("false" if denied else "true")
        with worker(**denied) as (proc, _):
            time.sleep(0.8)
            assert operation(first) == "pending:0" and proc.poll() is None
            stop(proc, signal.SIGINT, timeout=3)
    pause("false")

    with worker(VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE="1") as (proc, _):
        start = time.monotonic()
        eventually(lambda: operation(first) == "completed:1", timeout=6)
        second = enqueue()
        eventually(lambda: operation(second) == "completed:1", timeout=14)
        assert 8 < time.monotonic() - start < 16
        stop(proc, timeout=3)
    verify(first, "completed")
    verify(second, "completed")

    # Stop after entering the claim transaction but before its lock is granted.
    held = enqueue()
    holder_id = "p2-fixture-lock-" + uuid.uuid4().hex
    with subprocess.Popen(DOCKER + ["env", f"PGAPPNAME={holder_id}", "psql", "-U", "postgres",
                                    "-d", DATABASE, "-Atqc",
                                    "SELECT pg_advisory_lock(hashtext('videoroll:v2:job-claim')); "
                                    "SELECT pg_sleep(60)"], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL) as holder:
        holder_where = f"application_name={literal(holder_id)}"
        try:
            eventually(lambda: sql(f"SELECT wait_event FROM pg_stat_activity WHERE {holder_where}") == "PgSleep")
            with worker() as (proc, _):
                eventually(lambda: sql("SELECT count(*) FROM pg_stat_activity "
                                       "WHERE application_name='videoroll-c-backend' "
                                       "AND wait_event_type='Lock' AND wait_event='advisory' "
                                       "AND query LIKE 'SELECT pg_advisory_xact_lock%'") != "0", timeout=2)
                stop(proc, timeout=5)
            assert operation(held) == "pending:0"
        finally:
            sql(f"SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE {holder_where}")
            holder.wait(timeout=5)
    with worker() as (proc, _):
        eventually(lambda: operation(held) == "completed:1")
        stop(proc, timeout=3)

    # Use an already-running encoder invocation for the heartbeat and drain.
    marker, release = (ROOT / f"encode-{name}-{uuid.uuid4().hex}" for name in ("ready", "release"))
    delayed = wrapper(marker, [f"touch {shlex.quote(str(marker))}",
                      f"while [ ! -e {shlex.quote(str(release))} ]; do sleep 0.1; done",
                      'exec ffmpeg "$@"'])
    draining = enqueue()
    with worker(VIDEOROLL_V2_FFMPEG=delayed) as (proc, _):
        eventually(marker.exists)
        queued = enqueue()
        task, render, dubbing, _ = draining
        heartbeat_sql = f"""SELECT concat_ws('|', i.heartbeat_at, i.lease_until,
            r.heartbeat_at, r.lease_until, d.heartbeat_at, d.lease_until)
            FROM operation_inbox i, render_jobs r, dubbing_jobs d
            WHERE i.operation_key='rust-historical-p2-render:{render}'
              AND r.id='{render}' AND d.id='{dubbing}'"""
        before = sql(heartbeat_sql).split("|")
        assert len(before) == 6 and all(before), before
        eventually(lambda: all(b > a for a, b in zip(before, sql(heartbeat_sql).split("|"), strict=True)),
                   timeout=37)
        proc.terminate()
        release.touch()
        assert proc.wait(timeout=8) == 0
        assert operation(queued) == "pending:0"
    assert operation(draining) == "completed:1"
    verify(draining, "completed")

    # Block media directly, and include a descendant that must stop too.
    for binary_var in ("VIDEOROLL_V2_FFMPEG", "VIDEOROLL_V2_FFPROBE"):
        marker = ROOT / f"{binary_var}-{uuid.uuid4().hex}.pids"
        hanging = wrapper(marker, ['trap "" TERM INT', "sleep 120 &",
                          f'printf "%s %s\\n" "$$" "$!" > {shlex.quote(str(marker))}', "wait"])
        item = queued
        with worker(**{binary_var: hanging}) as (proc, _):
            eventually(lambda: marker.exists() and len(marker.read_text().split()) == 2)
            pids = [int(pid) for pid in marker.read_text().split()]
            assert all(live_process(pid) for pid in pids)
            assert operation(item) == "running:1"
            stop(proc)
            eventually(lambda: not any(live_process(pid) for pid in pids), timeout=3)
        assert operation(item) == "running:1"
        assert operation(item, "(last_error IS NULL)::text") == "true"
        assert not list((ROOT / f"v2/dubbing/{item[0]}").glob("historical-*.mp4"))
        assert sql(f"SELECT count(*) FROM assets WHERE task_id='{item[0]}' AND kind='video_dubbed'") == "0"
        queued = enqueue()
        with worker() as (proc, _):
            time.sleep(0.8)
            assert operation(item) == "running:1" and operation(queued) == "pending:0"
            stop(proc, timeout=3)
        sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 sec' "
            f"WHERE operation_key='rust-historical-p2-render:{item[1]}'")
        with worker() as (proc, _):
            eventually(lambda: operation(item) == "failed:1")
            assert operation(item, "last_error") == "historical P2 worker lease expired"
            assert operation(queued) == "pending:0"
            stop(proc, timeout=3)
        verify(item, "failed")
    with worker() as (proc, _):
        eventually(lambda: operation(queued) == "completed:1")
        stop(proc, timeout=3)

    def no_output(item):
        assert not list((ROOT / f"v2/dubbing/{item[0]}").glob("historical-*.mp4"))
        assert sql(f"SELECT count(*) FROM assets WHERE task_id='{item[0]}' AND kind='video_dubbed'") == "0"

    # Disconnect the backend while it is executing COMMIT of the claim.
    # No lease or output is published; a later worker claims just one attempt.
    unclaimed = enqueue()
    _, render, dubbing, _ = unclaimed
    with fail_commit("operation_inbox", "UPDATE",
                     f"NEW.operation_key='rust-historical-p2-render:{render}' AND "
                     "OLD.status='pending' AND NEW.status='running'", disconnect=True):
        with worker() as (proc, log_path):
            await_commit_failure(proc, log_path)
            assert operation(unclaimed) == "pending:0"
            assert operation(unclaimed, "(lease_owner IS NULL AND lease_token IS NULL AND lease_until IS NULL)::text") == "true"
            assert sql(f"SELECT status::text FROM render_jobs WHERE id='{render}' AND lease_owner IS NULL AND lease_until IS NULL") == "queued"
            assert sql(f"SELECT status FROM dubbing_jobs WHERE id='{dubbing}' AND lease_owner IS NULL AND lease_until IS NULL") == "rendering"
            no_output(unclaimed)
            stop(proc, timeout=3)
    with worker() as (proc, _):
        eventually(lambda: operation(unclaimed) == "completed:1")
        stop(proc, timeout=3)
    verify(unclaimed, "completed")

    # Fail only the renewal COMMIT while an encoder is still running. All
    # three leases stay unchanged and the worker abandons, rather than settles.
    unrenewed = enqueue()
    _, render, dubbing, _ = unrenewed
    marker = ROOT / f"renewal-encoder-{uuid.uuid4().hex}.pid"
    hanging = wrapper(marker, [f'printf "%s\\n" "$$" > {shlex.quote(str(marker))}', "exec sleep 120"])
    lease_sql = f"""SELECT concat_ws('|', i.lease_owner, i.lease_token, i.lease_until, i.heartbeat_at,
        r.lease_owner, r.lease_until, r.heartbeat_at, d.lease_owner, d.lease_until, d.heartbeat_at)
        FROM operation_inbox i, render_jobs r, dubbing_jobs d
        WHERE i.operation_key='rust-historical-p2-render:{render}' AND r.id='{render}' AND d.id='{dubbing}'"""
    with fail_commit("operation_inbox", "UPDATE",
                     f"NEW.operation_key='rust-historical-p2-render:{render}' AND "
                     "OLD.status='running' AND NEW.status='running' AND NEW.heartbeat_at > OLD.heartbeat_at"):
        with worker(VIDEOROLL_V2_FFMPEG=hanging) as (proc, log_path):
            eventually(lambda: marker.exists() and marker.read_text().strip().isdigit())
            pid = int(marker.read_text())
            assert live_process(pid)
            before = sql(lease_sql).split("|")
            assert len(before) == 10 and all(before), before
            await_commit_failure(proc, log_path, timeout=37)
            eventually(lambda: not live_process(pid))
            assert operation(unrenewed) == "running:1"
            assert operation(unrenewed, "(last_error IS NULL)::text") == "true"
            assert sql(lease_sql).split("|") == before
            no_output(unrenewed)
            stop(proc, timeout=3)
    sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 sec' "
        f"WHERE operation_key='rust-historical-p2-render:{render}'")
    with worker() as (proc, _):
        eventually(lambda: operation(unrenewed) == "failed:1")
        assert operation(unrenewed, "last_error") == "historical P2 worker lease expired"
        stop(proc, timeout=3)
    verify(unrenewed, "failed")

    # Fault-inject at PostgreSQL COMMIT after the output rename. A commit
    # error must not crash, settle a failure, delete the final or re-encode.
    uncertain = enqueue()
    task, render, dubbing, _ = uncertain
    with fail_commit("assets", "INSERT", f"NEW.task_id='{task}' AND NEW.kind='video_dubbed'"):
        with worker() as (proc, log_path):
            await_commit_failure(proc, log_path)
            assert operation(uncertain) == "running:1"
            assert operation(uncertain, "(last_error IS NULL)::text") == "true"
            assert sql(f"SELECT status::text FROM render_jobs WHERE id='{render}' AND lease_owner IS NOT NULL") == "running"
            assert sql(f"SELECT status FROM dubbing_jobs WHERE id='{dubbing}' AND lease_owner IS NOT NULL") == "rendering"
            out = list((ROOT / f"v2/dubbing/{task}").glob("historical-*.mp4"))
            assert len(out) == 1 and not out[0].name.endswith(".partial.mp4") and out[0].stat().st_size > 0
            assert sql(f"SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='video_dubbed'") == "0"
            key = literal(out[0].relative_to(ROOT).as_posix())
            assert sql(f"SELECT count(*) FROM storage_objects WHERE storage_key={key}") == "0"
            assert sql(f"SELECT count(*) FROM storage_object_refs WHERE storage_key={key}") == "0"
            stop(proc, timeout=3)
    print("historical P2 resident gates, cadence, renewal, signal drain, expiry and all three COMMIT failures PASS", flush=True)


def main():
    video_path = ROOT / "p2-source-fixture.mp4"
    audio_path = ROOT / "p2-audio-fixture.m4a"
    subprocess.run(
        ["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
         "color=c=blue:s=128x96:d=1", "-c:v", "mpeg4", "-y", str(video_path)],
        check=True,
        timeout=30,
    )
    subprocess.run(
        ["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
         "sine=frequency=440:duration=1", "-c:a", "aac", "-y", str(audio_path)],
        check=True,
        timeout=30,
    )
    video, audio = video_path.read_bytes(), audio_path.read_bytes()
    srt = b"1\n00:00:00,000 --> 00:00:00,800\nP2 fixture\n\n"
    sql(
        "INSERT INTO app_settings(key,value_json,version) "
        "VALUES('workflow.global_pause','{\"paused\":false,\"samples\":[]}'::jsonb,1) "
        "ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json,"
        "version=app_settings.version+1,updated_at=now()"
    )

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    base = f"http://127.0.0.1:{port}"
    api_log_path = ROOT / "historical-p2-api.log"
    environment = {
        **os.environ,
        "DATABASE_URL": DATABASE_URL,
        "VIDEOROLL_V2_STORAGE_ROOT": str(ROOT),
        "VIDEOROLL_V2_INTERNAL_TOKEN": TOKEN,
        "VIDEOROLL_V2_BIND": f"127.0.0.1:{port}",
        "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY": "true",
        "VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE": "true",
        "VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL": "false",
        "VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH": "false",
        "VIDEOROLL_V2_COMPAT_WRITE": "false",
        "VIDEOROLL_V2_SOURCE_SCANNER": "false",
        "VIDEOROLL_V2_REMOTE_RENDER": "false",
    }
    with api_log_path.open("wb") as api_log:
        api = subprocess.Popen(
            [str(BINARY), "api"],
            env=environment,
            stdout=api_log,
            stderr=api_log,
        )
    try:
        for _ in range(100):
            if api.poll() is not None:
                raise RuntimeError(f"C API exited with status {api.returncode}")
            try:
                with urllib.request.urlopen(base + "/ready", timeout=1) as response:
                    if response.status == 200:
                        break
            except (urllib.error.URLError, TimeoutError):
                time.sleep(0.2)
        else:
            raise RuntimeError("C API did not become ready")

        good = seed(video, audio, srt)
        execution = good[3]
        detail = call(base, "GET", f"/api/v1/render-management/executions/{execution}")
        assert detail["requeue_supported"] and not detail["cancel_supported"], detail
        response = call(
            base,
            "POST",
            f"/api/v1/render-management/executions/{execution}/requeue",
            {"reason": "C historical P2 integration"},
        )
        assert response["job_status"] == "queued"
        assert response["historical_recovery_status"] == "pending"
        subprocess.run([str(BINARY), "historical-p2-tick"], env=environment, check=True, timeout=45)
        verify(good, "completed")
        assert call(
            base,
            "POST",
            f"/api/v1/render-management/executions/{execution}/requeue",
            {"reason": "idempotent completed retry"},
        )["historical_recovery_status"] == "completed"

        bad = seed(video, audio, srt, corrupt_srt=True)
        call(
            base,
            "POST",
            f"/api/v1/render-management/executions/{bad[3]}/requeue",
            {"reason": "corrupt pinned subtitle"},
        )
        subprocess.run([str(BINARY), "historical-p2-tick"], env=environment, check=True, timeout=45)
        verify(bad, "failed")
        assert sql(
            f"SELECT count(*) FROM operation_inbox "
            f"WHERE operation_key='rust-historical-p2-render:{bad[1]}' AND last_error IS NOT NULL"
        ) == "1"
        print("historical P2 C admission, FFmpeg settlement and corrupt-evidence failure PASS", flush=True)
        if os.environ.get("VIDEOROLL_C_TEST_RESIDENT") == "1":
            run_resident_fixture(base, environment, video, audio, srt)
    except Exception:
        print(api_log_path.read_text(errors="replace"), flush=True)
        raise
    finally:
        api.terminate()
        try:
            api.wait(timeout=5)
        except subprocess.TimeoutExpired:
            api.kill()
            api.wait(timeout=5)


if __name__ == "__main__":
    main()
