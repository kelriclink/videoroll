"""Cached YouTube metadata compatibility checks for the disposable PG fixture."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
from urllib.error import HTTPError
from urllib.request import Request, urlopen
import uuid


root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
container = os.environ.get("VIDEOROLL_TEST_PG_CONTAINER", "videoroll-worker-test")
base_url = os.environ.get("VIDEOROLL_TEST_API_URL", "http://127.0.0.1:18080")


def sql(query):
    return subprocess.check_output(
        ["docker", "exec", container, "psql", "-U", "postgres",
         "-Atq", "-v", "ON_ERROR_STOP=1", "-c", query], text=True
    ).strip()


def call(task, *, expected=200):
    request = Request(
        f"{base_url}/api/v1/tasks/{task}/youtube_meta",
        headers={"x-videoroll-v2-internal-token": token},
    )
    try:
        response = urlopen(request, timeout=12)
    except HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        assert response.status == expected, (response.status, expected, value)
        return value


def call_fetch(task, *, expected=200):
    request = Request(
        f"{base_url}/api/v1/tasks/{task}/actions/youtube_meta",
        data=b"", method="POST",
        headers={"x-videoroll-v2-internal-token": token},
    )
    try:
        response = urlopen(request, timeout=20)
    except HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        assert response.status == expected, (response.status, expected, value)
        return value


def seed(source_type="youtube", info=None, source_url="https://youtu.be/abcdefghijk"):
    task = str(uuid.uuid4())
    sql(f"""insert into tasks(id,source_type,source_url,source_license,runtime_owner,status)
      values('{task}','{source_type}','{source_url}','own','rust','downloaded')""")
    if info is not None:
        key = f"meta/{task}/youtube.json"
        path = root / key
        path.parent.mkdir(parents=True, exist_ok=True)
        content = json.dumps(info, ensure_ascii=False).encode()
        path.write_bytes(content)
        digest = hashlib.sha256(content).hexdigest()
        sql(f"""insert into assets(id,task_id,kind,storage_key,sha256,size_bytes)
          values(gen_random_uuid(),'{task}','metadata_json','{key}','{digest}',{len(content)})""")
    return task


task = seed(info={
    "title": "\u00a0 视频标题 \u3000",
    "description": "😀" * 30005,
    "uploader": "频道",
    "upload_date": "20250102",
    "duration": 61.9,
})
metadata = call(task)
assert metadata == {
    "title": "视频标题",
    "description": "😀" * 30000,
    "webpage_url": "https://youtu.be/abcdefghijk",
    "uploader": "频道",
    "upload_date": "20250102",
    "duration": 61,
}, metadata

task_with_webpage = seed(info={
    "title": "Cached title", "webpage_url": "https://www.youtube.com/watch?v=abcdefghijk",
    "duration": -1,
})
metadata_with_webpage = call(task_with_webpage)
assert metadata_with_webpage == {
    "title": "Cached title", "description": "",
    "webpage_url": "https://www.youtube.com/watch?v=abcdefghijk",
    "uploader": None, "upload_date": None, "duration": None,
}, metadata_with_webpage

call(seed(source_type="local", info={"title": "Local"}), expected=400)
call(seed(info=None), expected=404)
call(seed(info={"title": "  \u00a0 "}), expected=400)
call(seed(info={"title": "x" * 1001}), expected=400)
call(seed(info={"title": "Bad URL", "webpage_url": "https://example.com/video"}), expected=400)
call(str(uuid.uuid4()), expected=404)

call_log = Path(os.environ["VIDEOROLL_YT_META_CALL_LOG"])
call_log.parent.mkdir(parents=True, exist_ok=True)
call_log.write_text("", encoding="utf-8")
fetch_task = seed(info=None)
fetched = call_fetch(fetch_task)
assert fetched["metadata"] == {
    "title": "Extracted 视频",
    "description": "metadata from offline yt-dlp fixture",
    "webpage_url": "https://youtu.be/abcdefghijk",
    "uploader": "Fixture uploader",
    "upload_date": "20250102",
    "duration": 61,
}, fetched
asset = fetched["metadata_asset"]
assert asset["task_id"] == fetch_task and asset["kind"] == "metadata_json", asset
asset_path = root / asset["storage_key"]
content = asset_path.read_bytes()
assert asset_path.stat().st_mode & 0o777 == 0o600
assert hashlib.sha256(content).hexdigest() == asset["sha256"]
assert sql(f"select count(*) from storage_objects where storage_key='{asset['storage_key']}' and checksum_sha256='{asset['sha256']}' and size_bytes={len(content)}") == "1"
assert sql(f"select count(*) from storage_object_refs where storage_key='{asset['storage_key']}' and owner_type='task' and owner_id='{fetch_task}' and role='metadata_json'") == "1"
assert json.loads(content)["title"] == "\u00a0  Extracted 视频  \u3000"
assert sql(f"select count(*) from assets where task_id='{fetch_task}' and kind='metadata_json'") == "1"
assert sql(f"select value_json->>'source_title' from app_settings where key='task.title.{fetch_task}'") == "Extracted 视频"
cached = call_fetch(fetch_task)
assert cached == fetched, (cached, fetched)
logged = [json.loads(line) for line in call_log.read_text(encoding="utf-8").splitlines() if line]
assert len(logged) == 1, logged
assert all(flag in logged[0] for flag in (
    "--ignore-config", "--no-playlist", "--skip-download", "--dump-single-json", "--no-warnings", "--"
)), logged
wrong_id_task = seed(info=None, source_url="https://youtu.be/zyxwvutsrqp")
call_fetch(wrong_id_task, expected=400)
assert sql(f"select count(*) from assets where task_id='{wrong_id_task}' and kind='metadata_json'") == "0"
call_fetch(seed(source_type="local", info=None), expected=400)
missing_url = str(uuid.uuid4())
sql(f"insert into tasks(id,source_type,source_license,runtime_owner,status) values('{missing_url}','youtube','own','rust','downloaded')")
call_fetch(missing_url, expected=400)
print("youtube metadata and fetch PASS", flush=True)
