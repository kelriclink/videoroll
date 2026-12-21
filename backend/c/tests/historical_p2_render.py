"""Exercise C historical P2 admission and its durable FFmpeg worker.

Run only against the disposable videoroll-worker-test PostgreSQL database.
"""

import hashlib
import json
import os
from pathlib import Path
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
