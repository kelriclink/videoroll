"""Run only with the disposable videoroll-worker-test database and local C roles."""

from concurrent.futures import ThreadPoolExecutor
import hashlib
import hmac
import json
import os
from pathlib import Path
import subprocess
from urllib.error import HTTPError
from urllib.request import Request, urlopen
import uuid


root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]
service_secret = os.environ["INTERNAL_API_SECRET"].strip()
service_token = "v1." + hmac.digest(service_secret.encode(), b"videoroll-internal-service:v1", "sha256").hex()


def sql(query):
    return subprocess.check_output(
        ["docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
         "-Atq", "-v", "ON_ERROR_STOP=1", "-c", query], text=True
    ).strip()


def call(body=None, *, job=None, expected=200, service=False, auth=True):
    base = "http://127.0.0.1:18081" if service else "http://127.0.0.1:18080/api/v1"
    headers = {"Content-Type": "application/json"}
    if auth:
        if service:
            headers["x-videoroll-internal-token"] = service_token
        else:
            headers["x-videoroll-v2-internal-token"] = token
    req = Request(
        base + "/subtitle/jobs" + (f"/{job}" if job else ""),
        data=json.dumps(body).encode() if body is not None else None,
        headers=headers,
    )
    try:
        response = urlopen(req, timeout=12)
    except HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        assert response.status == expected, (response.status, expected, value)
        return value


def asset(task, kind, key, content):
    path = root / key
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content)
    sha = hashlib.sha256(content).hexdigest()
    sql(f"""insert into assets(id,task_id,kind,storage_key,sha256,size_bytes)
      values(gen_random_uuid(),'{task}','{kind}','{key}','{sha}',{len(content)})""")
    return sha


def seed(*, native=True, origin="local"):
    task = str(uuid.uuid4())
    key = f"v2/raw/{task}/original.mp4" if native else f"raw/{task}/video.mp4"
    sql(f"""insert into tasks(id,source_type,source_license,runtime_owner,status,origin_kind)
      values('{task}','local','own','rust','downloaded','{origin}')""")
    asset(task, "video_raw", key, b"fixture media bytes")
    return task, key, {"task_id": task, "input": {"key": key}}


def workflow(task):
    return json.loads(sql(f"""select jsonb_build_object('id',id,'generation',generation,'config',configuration)
      from vr2_workflows where task_id='{task}' order by generation desc limit 1"""))


task, raw, request = seed()
call(request, auth=False, expected=401)
call(request, service=True, auth=False, expected=401)
foreign = f"v2/raw/{uuid.uuid4()}/original.mp4"
for invalid in ({"resume": None}, {"output_prefix": "elsewhere/"},
                {"input": {"key": foreign}}, {"input": {"key": "v2/raw/../bad"}},
                {"translate": {"batch_size": 51}}, {"output": {"formats": ["vtt"]}},
                {"asr": {"engine": "auto", "model": "not-allowed"}},
                {"output": {"render": {"primary_font_scale_percent": 301}}}):
    call({**request, **invalid}, expected=400)
assert sql(f"select count(*) from vr2_workflows where task_id='{task}'") == "0"

prior = str(uuid.uuid4())
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage,configuration)
  values('{prior}','{task}',4,'failed','render',
  '{{"after_render_publish":{{}},"subtitle_resume_plan":{{}},"parallel_echo":true,
     "legacy_auto_runtime_profile":true,"subtitle":{{"old":true}},"preserved":"example"}}')""")
manual = {**request, "asr": {"engine": "openvino", "model": "example"},
          "youtube_subtitle_mode": "\u00a0 AUTO_SOURCE \u00a0",
          "translate": {"enabled": True, "batch_size": 8, "bilingual": True},
          "output": {"formats": ["srt", "ass"],
                     "render": {"burn_in": True, "video_codec": "h264", "video_crf": 27}},
          "output_prefix": f"sub/{task}/"}
with ThreadPoolExecutor(max_workers=4) as pool:
    results = list(pool.map(lambda i: call(manual, service=i % 2 == 0), range(6)))
receipt = results[0]
assert all(result == receipt for result in results), results
assert receipt["status"] == "queued"
assert call(job=receipt["job_id"], service=True)["status"] == "queued"
assert call(job=receipt["job_id"])["task_id"] == task
flow = workflow(task)
assert flow["generation"] == 5
config = flow["config"]
assert config == {
    "preserved": "example", "auto_publish": False, "auto_publish_platforms": [],
    "auto_dub_p2": False, "standalone_subtitle_runtime_profile": False,
    "subtitle": {"asr_engine": "openvino", "asr_model": "example", "asr_language": "auto",
                 "formats": ["srt", "ass"], "prefer_youtube_subtitles": True,
                 "youtube_subtitle_mode": "auto_source", "bilingual": True,
                 "translate_enabled": True, "translate_provider": "mock", "target_lang": "zh",
                 "translate_batch_size": 8, "translate_style": "口语自然"},
    "render": {"burn_in": True, "soft_sub": False, "use_intel_gpu": False,
               "ass_style": "clean_white", "video_codec": "h264", "video_crf": 27},
}, config
assert sql(f"select count(*) from workflow_events where workflow_id='{flow['id']}' and kind='workflow.restarted_from_stage'") == "1"
assert sql(f"select operation_key,max_attempts from operation_inbox where id='{receipt['job_id']}'") == f"vr2:{flow['id']}:subtitle:5|5"
assert sql(f"select count(*) from subtitle_jobs where task_id='{task}'") == "0"
asset(task, "subtitle_srt", f"sub/{task}/fixture.srt", b"existing output")
assert call(manual) == receipt
call({**manual, "translate": {"enabled": False}}, expected=409)
sql(f"update vr2_workflows set state='failed' where id='{flow['id']}'")
call(manual, expected=409)

automatic, _, auto_request = seed(origin="youtube_home_scan")
auto_receipt = call({**auto_request, "translate": {"enabled": True},
                     "after_render": {"publish": True, "runtime_profile": True}})
assert workflow(automatic)["config"] == {
    "subtitle": {}, "render": {}, "standalone_subtitle_runtime_profile": True
}
assert call(job=auto_receipt["job_id"])["progress"] == 0

legacy, raw, legacy_request = seed(native=False)
old = str(uuid.uuid4())
sql(f"insert into subtitle_jobs(id,task_id,status,progress) values('{old}','{legacy}','running',47)")
assert call({**legacy_request, "input": {"key": f"raw/{legacy}/older.mp4"}}) == {
    "job_id": old, "status": "running"
}
assert call(job=old)["progress"] == 47
sql(f"""update subtitle_jobs set created_at='2026-01-02T03:04:05.111000Z',
     updated_at='2026-01-02T03:04:06.111222Z' where id='{old}'""")
dated = call(job=old)
assert dated["created_at"] == "2026-01-02T03:04:05.111Z"
assert dated["updated_at"] == "2026-01-02T03:04:06.111222Z"
assert sql(f"select count(*) from vr2_workflows where task_id='{legacy}'") == "0"
sql(f"update subtitle_jobs set status='failed' where id='{old}'")
(root / raw).write_bytes(b"changed media bytes")
call(legacy_request, expected=409)
(root / raw).write_bytes(b"fixture media bytes")
source_bytes = json.dumps([{"start": 0.0, "end": 1.0, "text": "A subtitle"}]).encode()
final_bytes = json.dumps([{"start": 0.0, "end": 1.0, "text": "字幕"}]).encode()
source = f"sub/{legacy}/segments_{hashlib.sha256(source_bytes).hexdigest()[:16]}_0123456789ab.json"
final = f"sub/{legacy}/subtitle_segments_{hashlib.sha256(final_bytes).hexdigest()[:16]}_0123456789ab.json"
source_sha = asset(legacy, "segments_json", source, source_bytes)
final_sha = asset(legacy, "segments_json", final, final_bytes)
asset(legacy, "subtitle_srt", f"sub/{legacy}/fixture.srt", b"history")
old_request = {"input": {"key": raw}, "artifacts": {"source_segments_key": source,
               "final_subtitle_segments_key": final}, "translate": {"enabled": True}}
sql(f"update subtitle_jobs set request_json='{json.dumps(old_request)}' where id='{old}'")
call({**legacy_request, "resume": True, "artifacts": {"source_segments_key": source + ".bad"}},
     expected=409)
(root / final).write_bytes(final_bytes.replace(b"1.0", b"2.0"))
call({**legacy_request, "resume": True}, expected=409)
(root / final).write_bytes(final_bytes)
resumed = call({**legacy_request, "resume": True})
plan = workflow(legacy)["config"]["subtitle_resume_plan"]
assert plan == {
    "original_job": old, "video": {"key": raw, "sha256": hashlib.sha256(b"fixture media bytes").hexdigest()},
    "source": {"key": source, "sha256": source_sha},
    "final_segments": {"key": final, "sha256": final_sha}, "original_translated": True,
}, plan
assert call(job=resumed["job_id"])["status"] == "queued"
old_flow = workflow(legacy)["id"]
sql(f"update vr2_workflows set state='failed' where id='{old_flow}'")
source_only = call({**legacy_request, "resume": True, "artifacts": {"source_segments_key": source}})
assert source_only["job_id"] != resumed["job_id"]
assert workflow(legacy)["config"]["subtitle_resume_plan"] == {**plan, "final_segments": None}

protected, _, protected_request = seed()
protect_flow = str(uuid.uuid4())
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage)
  values('{protect_flow}','{protected}',1,'failed','publish');
  insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state)
  values(gen_random_uuid(),'{protected}','{protect_flow}',1,'publish','fixture:{protect_flow}','unknown')""")
call(protected_request, expected=409)
assert workflow(protected)["generation"] == 1

pending, _, pending_request = seed()
call({**pending_request, "selective_retranslate": {"indices": [1]}}, expected=501)
call({**pending_request, "after_render": {"publish": True, "payload": {"platforms": ["bilibili"]}}},
     expected=501)
assert sql(f"select count(*) from vr2_workflows where task_id='{pending}'") == "0"
print("subtitle jobs PASS", flush=True)
