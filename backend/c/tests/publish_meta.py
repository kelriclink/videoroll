"""Publish metadata write compatibility checks for disposable PostgreSQL."""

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


def seed(*, owner="rust", status="downloaded"):
    task = str(uuid.uuid4())
    sql(f"""insert into tasks(id,source_type,source_url,source_license,status,runtime_owner,
      publish_review_fingerprint,publish_review_approved,publish_review_result,publish_review_checked_at)
      values('{task}','youtube','https://youtu.be/abcdefghijk','own','{status}','{owner}',
      repeat('a',64),true,'{{"state":"approved"}}'::jsonb,now())""")
    return task


def put_raw(task, raw, *, expected=200):
    request = Request(
        f"http://127.0.0.1:18080/api/v1/tasks/{task}/publish_meta",
        data=raw, method="PUT",
        headers={"x-videoroll-v2-internal-token": token,
                 "Content-Type": "application/json"},
    )
    try:
        response = urlopen(request, timeout=12)
    except HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        assert response.status == expected, (response.status, expected, value)
        return value


def put(task, meta, *, expected=200):
    return put_raw(task, json.dumps(meta, ensure_ascii=False).encode(), expected=expected)


def get(task):
    request = Request(
        f"http://127.0.0.1:18080/api/v1/tasks/{task}/publish_meta",
        headers={"x-videoroll-v2-internal-token": token},
    )
    with urlopen(request, timeout=12) as response:
        return json.load(response)


task = seed()
response = put(task, {
    "title": "　测试发布标题  ", "tid": 17, "tag": "猫，视频,猫",
    "desc": "中" * 1000, "copyright": 2,
    "source": "  https://youtu.be/abcdefghijk  ", "dynamic": "fixture dynamic",
})
meta = response["meta"]
assert response["stored"] is True
assert response["key"] == f"meta/{task}/publish_meta.json"
assert meta["title"] == "测试发布标题"
assert meta["typeid"] == 17 and "tid" not in meta
assert meta["tags"] == ["猫", "视频"] and "tag" not in meta
assert meta["source"] == "https://youtu.be/abcdefghijk"
assert len(meta["desc"]) == 900 and meta["desc"].endswith("…")
assert meta["desc_format_id"] == 9999 and meta["no_reprint"] == 1 and meta["web_os"] == 3
assert meta["subtitle"] == {"open": 0, "lan": ""}
assert sql(f"select publish_meta_revision from tasks where id='{task}'") == "1"
assert sql(f"select publish_review_fingerprint is null and publish_review_approved is null and publish_review_result is null and publish_review_checked_at is null from tasks where id='{task}'") == "t"
stored = json.loads((root / response["key"]).read_text(encoding="utf-8"))
assert stored == meta
assert get(task) == meta
assert (root / response["key"]).stat().st_mode & 0o777 == 0o600
canonical = json.dumps(meta, ensure_ascii=False, separators=(",", ":"), sort_keys=True).encode()
assert hashlib.sha256(canonical).hexdigest() == sql(f"select publish_meta_sha256 from tasks where id='{task}'")
assert json.loads(sql(f"select publish_meta_json::text from tasks where id='{task}'")) == meta

updated = put(task, {
    "title": "second", "typeid": 21, "tags": ["技术"], "copyright": 1,
    "source": "", "topic_id": None,
})
assert updated["meta"]["title"] == "second"
assert sql(f"select publish_meta_revision from tasks where id='{task}'") == "2"

duplicate = put_raw(seed(), b'{"title":"discarded","title":"last value","typeid":21,"tags":["x"],"subtitle":{"open":1,"open":0,"lan":""}}')
assert duplicate["meta"]["title"] == "last value"
assert duplicate["meta"]["subtitle"] == {"open": 0, "lan": ""}

put(seed(), {"title": "bad", "typeid": 21, "tags": ["x"], "api_key": "secret"}, expected=400)
put(seed(), {"title": "bad", "typeid": 21, "tags": ["x"], "copyright": 2}, expected=400)
put(seed(), {"title": "bad", "typeid": 21, "tags": ["x"], "topic_id": 0}, expected=400)
put(seed(), {"title": "bad", "typeid": 21, "tags": ["x"], "activity_name": "x" * 121}, expected=400)
put(seed(owner="python"), {"title": "valid", "typeid": 21, "tags": ["x"]}, expected=404)
put(seed(status="published"), {"title": "valid", "typeid": 21, "tags": ["x"]}, expected=409)

symlink_task = seed()
outside = root / "publish-meta-outside"
outside.mkdir(parents=True, exist_ok=True)
link = root / "meta" / symlink_task
link.parent.mkdir(parents=True, exist_ok=True)
link.symlink_to(outside, target_is_directory=True)
put(symlink_task, {"title": "valid", "typeid": 21, "tags": ["x"]}, expected=400)
assert not (outside / "publish_meta.json").exists()
assert sql(f"select publish_meta_revision from tasks where id='{symlink_task}'") == "0"

busy = seed()
flow, job = str(uuid.uuid4()), str(uuid.uuid4())
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage)
  values('{flow}','{busy}',1,'running','publish');
  insert into vr2_jobs(id,task_id,workflow_id,stage,state,generation,operation_key)
  values('{job}','{busy}','{flow}','publish','pending',1,'vr2:{flow}:publish:1')""")
put(busy, {"title": "valid", "typeid": 21, "tags": ["x"]}, expected=409)
put(str(uuid.uuid4()), {"title": "valid", "typeid": 21, "tags": ["x"]}, expected=404)
print("publish metadata write PASS", flush=True)
