"""Exercise task cover and local video uploads against disposable PostgreSQL."""

import hashlib
import json
import os
import subprocess
import urllib.error
import urllib.request
import uuid
from pathlib import Path


token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
storage_root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
storage_root.mkdir(parents=True, exist_ok=True)
fixture_root = Path("/dev/shm/videoroll-task-upload-test")
fixture_root.mkdir(parents=True, exist_ok=True)
container = os.environ.get("VIDEOROLL_TEST_PG_CONTAINER", "videoroll-worker-test")
base_url = os.environ.get("VIDEOROLL_TEST_API_URL", "http://127.0.0.1:18080")


def sql(statement):
    return subprocess.check_output(
        [
            "docker",
            "exec",
            container,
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


def multipart(filename, body, field="file"):
    boundary = "videoroll-test-" + uuid.uuid4().hex
    wire = (
        f"--{boundary}\r\n"
        f'Content-Disposition: form-data; name="{field}"; filename="{filename}"\r\n'
        "Content-Type: application/octet-stream\r\n\r\n"
    ).encode() + body + f"\r\n--{boundary}--\r\n".encode()
    return boundary, wire


def upload(task_id, suffix, filename, body, expected):
    boundary, wire = multipart(filename, body)
    request = urllib.request.Request(
        f"{base_url}/api/v1/tasks/{task_id}/upload/{suffix}",
        data=wire,
        headers={
            "Authorization": "Bearer " + token,
            "x-videoroll-v2-internal-token": token,
            "Content-Type": f"multipart/form-data; boundary={boundary}",
        },
        method="POST",
    )
    try:
        response = urllib.request.urlopen(request, timeout=80)
    except urllib.error.HTTPError as error:
        response = error
    payload = json.load(response)
    assert response.status == expected, (suffix, response.status, payload)
    return payload


def task(source, owner="rust"):
    task_id = str(uuid.uuid4())
    sql(
        f"insert into tasks(id,source_type,source_license,status,runtime_owner) "
        f"values('{task_id}','{source}','own','created','{owner}')"
    )
    return task_id


local_task = task("local")
youtube_task = task("youtube")
python_task = task("local", "python")
tasks = [local_task, youtube_task, python_task]
asset_ids = []
storage_keys = []

video_path = fixture_root / "source.mp4"
cover_path = fixture_root / "source.png"
subprocess.run(
    [
        "ffmpeg",
        "-hide_banner",
        "-loglevel",
        "error",
        "-y",
        "-f",
        "lavfi",
        "-i",
        "color=c=red:size=64x64:rate=10:duration=0.3",
        "-c:v",
        "libx264",
        "-preset",
        "ultrafast",
        "-pix_fmt",
        "yuv420p",
        "-movflags",
        "+faststart",
        str(video_path),
    ],
    check=True,
)
subprocess.run(
    [
        "ffmpeg",
        "-hide_banner",
        "-loglevel",
        "error",
        "-y",
        "-f",
        "lavfi",
        "-i",
        "color=c=blue:size=64x64:duration=0.1",
        "-frames:v",
        "1",
        str(cover_path),
    ],
    check=True,
)
video_bytes = video_path.read_bytes()
cover_bytes = cover_path.read_bytes()

try:
    video = upload(local_task, "video", "clip.MP4", video_bytes, 201)
    assert video["task_id"] == local_task and video["kind"] == "video_raw"
    assert video["sha256"] == hashlib.sha256(video_bytes).hexdigest()
    assert video["size_bytes"] == len(video_bytes)
    assert video["storage_key"].startswith(f"v2/artifacts/{local_task}/")
    video_path_on_disk = storage_root / video["storage_key"]
    assert video_path_on_disk.read_bytes() == video_bytes
    assert sql(f"select status::text from tasks where id='{local_task}'") == "ingested"
    asset_ids.append(video["id"])
    storage_keys.append(video["storage_key"])

    cover = upload(local_task, "cover", "untrusted.exe", cover_bytes, 200)
    assert cover["task_id"] == local_task and cover["kind"] == "cover_image"
    assert cover["storage_key"].endswith(".png")
    canonical_cover = storage_root / cover["storage_key"]
    canonical_bytes = canonical_cover.read_bytes()
    assert canonical_bytes
    assert cover["sha256"] == hashlib.sha256(canonical_bytes).hexdigest()
    assert cover["size_bytes"] == len(canonical_bytes)
    asset_ids.append(cover["id"])
    storage_keys.append(cover["storage_key"])

    wrong_source = upload(youtube_task, "video", "clip.mp4", video_bytes, 400)
    assert wrong_source["detail"] == "invalid input: manual video upload requires a local V2 task"
    wrong_extension = upload(local_task, "video", "clip.avi", video_bytes, 400)
    assert wrong_extension["detail"] == "invalid input: unsupported local video extension"
    wrong_field_boundary, wrong_field_body = multipart("clip.mp4", video_bytes, "other")
    wrong_field_request = urllib.request.Request(
        f"{base_url}/api/v1/tasks/{local_task}/upload/video",
        data=wrong_field_body,
        headers={
            "Authorization": "Bearer " + token,
            "x-videoroll-v2-internal-token": token,
            "Content-Type": f"multipart/form-data; boundary={wrong_field_boundary}",
        },
        method="POST",
    )
    try:
        wrong_field_response = urllib.request.urlopen(wrong_field_request, timeout=10)
    except urllib.error.HTTPError as error:
        wrong_field_response = error
    wrong_field = json.load(wrong_field_response)
    assert wrong_field_response.status == 400
    assert wrong_field["detail"] == "invalid input: expected multipart field named file"

    malformed_cover = upload(local_task, "cover", "cover.jpg", b"not an image", 400)
    assert malformed_cover["detail"] == "invalid input: cover must decode as JPEG, PNG, or WebP"
    hidden_task = upload(python_task, "cover", "cover.png", cover_bytes, 404)
    assert hidden_task["detail"] == "resource not found: V2 task not found"
    print("task upload PASS")
finally:
    if asset_ids:
        ids = ",".join(f"'{identifier}'" for identifier in asset_ids)
        keys = ",".join(literal(key) for key in storage_keys)
        sql(f"delete from storage_object_refs where owner_id in ({ids}) or storage_key in ({keys})")
        sql(f"delete from assets where id in ({ids})")
    if tasks:
        task_list = ",".join(f"'{identifier}'" for identifier in tasks)
        sql(f"delete from storage_object_refs where owner_id in ({task_list})")
        sql(f"delete from tasks where id in ({task_list})")
    for key in storage_keys:
        quoted = "'" + key.replace("'", "''") + "'"
        sql(f"delete from storage_objects where storage_key={quoted} and not exists "
            f"(select 1 from storage_object_refs where storage_key={quoted})")
        (storage_root / key).unlink(missing_ok=True)
    video_path.unlink(missing_ok=True)
    cover_path.unlink(missing_ok=True)
