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


def sql(query):
    return subprocess.check_output(
        ["docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
         "-Atq", "-v", "ON_ERROR_STOP=1", "-c", query], text=True
    ).strip()


def call(task, *, expected=200):
    request = Request(
        f"http://127.0.0.1:18080/api/v1/tasks/{task}/youtube_meta",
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
print("youtube metadata PASS", flush=True)
