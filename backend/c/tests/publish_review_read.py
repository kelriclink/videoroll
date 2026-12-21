"""Read-only publish review fingerprint compatibility checks."""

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


def seed():
    task = str(uuid.uuid4())
    sql(f"""insert into tasks(id,source_type,source_url,source_license,status,runtime_owner)
      values('{task}','youtube','https://youtu.be/abcdefghijk','own','downloaded','rust')""")
    return task


def call(task, *, expected=200):
    request = Request(
        f"http://127.0.0.1:18080/api/v1/tasks/{task}/publish_review",
        headers={"x-videoroll-v2-internal-token": token},
    )
    try:
        response = urlopen(request, timeout=15)
    except HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        assert response.status == expected, (response.status, expected, value)
        return value


def default_review(enabled):
    return {
        "enabled": enabled, "checked": False, "ok": None, "reason": None,
        "matched_blocked_words": [], "review_mode": None, "risk_tags": [],
        "title": None, "summary": None, "subtitle_chars": 0, "checked_at": None,
    }


task = seed()
meta = {
    "title": "title", "typeid": 21, "tags": ["测试"], "copyright": 1,
    "source": "", "desc": "说明", "desc_format_id": 9999, "no_reprint": 1,
    "web_os": 3, "subtitle": {"open": 0, "lan": ""}, "dynamic": "",
}
metadata_key = f"meta/{task}/publish_meta.json"
metadata_path = root / metadata_key
metadata_path.parent.mkdir(parents=True, exist_ok=True)
metadata_path.write_text(json.dumps(meta, ensure_ascii=False, indent=2), encoding="utf-8")
subtitle = "1\n00:00:00,000 --> 00:00:01,000\n<b>你好</b>{\\an8}字幕\\N危险\n"
subtitle_key = f"sub/{task}/subtitle_zh_fixture.srt"
subtitle_path = root / subtitle_key
subtitle_path.parent.mkdir(parents=True, exist_ok=True)
subtitle_path.write_text(subtitle, encoding="utf-8")
settings = {"enabled": True, "blocked_words": ["bad", "BAD"], "ai_rules": " rules "}
normalized_settings = {"enabled": True, "blocked_words": ["bad"], "ai_rules": "rules"}
sql(f"""insert into assets(id,task_id,kind,storage_key,size_bytes)
  values(gen_random_uuid(),'{task}','subtitle_srt','{subtitle_key}',{len(subtitle.encode())});
  insert into app_settings(key,value_json,version) values
    ('publish.review.settings','{json.dumps(settings, ensure_ascii=False)}'::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json,version=app_settings.version+1""")
clean_subtitle = "你好字幕 危险"
fingerprint_input = {
    "revision": 3, "meta": meta, "rules": normalized_settings, "subtitle": clean_subtitle,
}
fingerprint = hashlib.sha256(json.dumps(
    fingerprint_input, ensure_ascii=False, separators=(",", ":"), sort_keys=True,
).encode()).hexdigest()
result = {
    "enabled": True, "checked": True, "ok": True, "reason": "approved",
    "matched_blocked_words": [], "review_mode": "ai", "risk_tags": [],
    "title": "title", "summary": "说明", "subtitle_chars": len(clean_subtitle),
    "checked_at": "2026-01-01T00:00:00Z", "batches_total": 1, "batches_checked": 1,
}
sql(f"""update tasks set publish_meta_json='{json.dumps(meta, ensure_ascii=False)}'::jsonb,
  publish_meta_sha256='{hashlib.sha256(json.dumps(meta,ensure_ascii=False,separators=(",",":"),sort_keys=True).encode()).hexdigest()}',
  publish_meta_revision=1,publish_review_fingerprint='{fingerprint}',publish_review_approved=true,
  publish_review_result='{json.dumps(result, ensure_ascii=False)}'::jsonb,
  publish_review_checked_at=now() where id='{task}'""")
assert call(task) == result

# A subtitle asset row whose file is missing is a storage I/O error in Rust.
subtitle_path.unlink()
call(task, expected=500)
subtitle_path.write_text(subtitle, encoding="utf-8")

# A changed subtitle invalidates the saved result even when the review row exists.
subtitle_path.write_text(subtitle + "new ending\n", encoding="utf-8")
assert call(task) == default_review(True)

assert call(seed()) == default_review(True)
disabled = {"enabled": False, "blocked_words": [], "ai_rules": ""}
sql(f"""insert into app_settings(key,value_json,version)
  values('publish.review.settings','{json.dumps(disabled)}'::jsonb,1)
  on conflict(key) do update set value_json=EXCLUDED.value_json,version=app_settings.version+1""")
assert call(seed()) == default_review(False)
call(str(uuid.uuid4()), expected=404)
print("publish review read PASS", flush=True)
