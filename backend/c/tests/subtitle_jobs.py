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


def call_task_action(task, action, body, *, expected=200):
    req = Request(
        f"http://127.0.0.1:18080/api/v1/tasks/{task}/actions/{action}",
        data=json.dumps(body).encode() if body is not None else None, method="POST",
        headers={"Content-Type": "application/json",
                 "x-videoroll-v2-internal-token": token},
    )
    try:
        response = urlopen(req, timeout=12)
    except HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        assert response.status == expected, (response.status, expected, value)
        return value


def call_action(task, body, *, expected=200):
    return call_task_action(task, "subtitle_retranslate", body, expected=expected)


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
sql(f"update vr2_workflows set state='failed' where task_id='{legacy}'")
resume_action_receipt = call_task_action(legacy, "subtitle_resume", None)
assert resume_action_receipt["status"] == "pending"
resume_action_config = workflow(legacy)["config"]
assert resume_action_config["subtitle_resume_plan"] == plan
assert resume_action_config["auto_publish"] is False
assert resume_action_config["auto_publish_platforms"] == []
assert resume_action_config["auto_dub_p2"] is False
assert resume_action_config["standalone_subtitle_runtime_profile"] is False
assert call_task_action(legacy, "subtitle_resume", None) == resume_action_receipt

resume_without_plan, _, _ = seed()
resume_without_plan_previous = str(uuid.uuid4())
resume_without_plan_config = {
    "preserved": True,
    "subtitle": {"asr_engine": "openvino", "retained": "subtitle"},
    "render": {"video_codec": "h264", "retained": "render"},
    "after_render_publish": {"stale": True},
    "subtitle_resume_plan": {"stale": True},
}
resume_without_plan_sql = json.dumps(resume_without_plan_config).replace("'", "''")
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage,configuration)
  values('{resume_without_plan_previous}','{resume_without_plan}',1,'failed','subtitle',
  '{resume_without_plan_sql}'::jsonb)""")
resume_without_plan_receipt = call_task_action(resume_without_plan, "subtitle_resume", None)
assert resume_without_plan_receipt["status"] == "pending"
resume_without_plan_final = workflow(resume_without_plan)["config"]
assert resume_without_plan_final["preserved"] is True
assert resume_without_plan_final["subtitle"] == resume_without_plan_config["subtitle"]
assert resume_without_plan_final["render"] == resume_without_plan_config["render"]
assert resume_without_plan_final["auto_publish"] is False
assert resume_without_plan_final["auto_publish_platforms"] == []
assert "after_render_publish" not in resume_without_plan_final
assert "subtitle_resume_plan" not in resume_without_plan_final
assert call_task_action(resume_without_plan, "subtitle_resume", None) == resume_without_plan_receipt
resume_without_raw = str(uuid.uuid4())
sql(f"insert into tasks(id,source_type,source_license,runtime_owner,status) "
    f"values('{resume_without_raw}','local','own','rust','downloaded')")
call_task_action(resume_without_raw, "subtitle_resume", None, expected=409)

protected, _, protected_request = seed()
protect_flow = str(uuid.uuid4())
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage)
  values('{protect_flow}','{protected}',1,'failed','publish');
  insert into vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state)
  values(gen_random_uuid(),'{protected}','{protect_flow}',1,'publish','fixture:{protect_flow}','unknown')""")
call(protected_request, expected=409)
assert workflow(protected)["generation"] == 1

pending, _, pending_request = seed()
raw_key = pending_request["input"]["key"]
source_flow, source_job = str(uuid.uuid4()), str(uuid.uuid4())
segments_key = f"v2/sub/{pending}/{source_job}/segments.json"
srt_key = f"v2/sub/{pending}/{source_job}/subtitle.srt"
snapshot = {
    "source": [{"start_ms": 100, "end_ms": 900, "text": "one"},
               {"start_ms": 1000, "end_ms": 1800, "text": "two"},
               {"start_ms": 2000, "end_ms": 2900, "text": "three"}],
    "translated": [{"start_ms": 100, "end_ms": 900, "text": "旧译 one"},
                   {"start_ms": 1000, "end_ms": 1800, "text": "旧译 two"},
                   {"start_ms": 2000, "end_ms": 2900, "text": "旧译 three"}],
    "translation": True,
}
source_config = {
    "subtitle": {"translate_enabled": True, "translate_provider": "openai",
                 "translate_model_provider_id": "legacy",
                 "translate_model_id": "legacy-test-model", "target_lang": "zh"},
    "render": {"burn_in": True, "video_codec": "h264"},
    "auto_publish": False, "auto_publish_platforms": [],
}
snapshot_bytes = json.dumps(snapshot, ensure_ascii=False).encode()
asset(pending, "segments_json", segments_key, snapshot_bytes)
asset(pending, "subtitle_srt", srt_key,
      b"1\n00:00:00,100 --> 00:00:00,900\nold one\n\n")
source_config_sql = json.dumps(source_config, ensure_ascii=False).replace("'", "''")
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage,configuration)
  values('{source_flow}','{pending}',1,'succeeded','cleanup','{source_config_sql}'::jsonb);
  insert into vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state)
  values('{source_job}','{source_flow}','{pending}','subtitle',1,'fixture:{source_job}','succeeded')""")
catalog = {"providers": [{"id": "fixture", "base_url": "http://127.0.0.1:18082/v1",
                          "models": [{"id": "legacy-test-model"}],
                          "api_key_enc": "dbplain:v1:selective-test-key"}]}
profile = {"translate_enabled": True, "translate_provider": "openai",
           "translate_model_provider_id": "fixture", "translate_model_id": "legacy-test-model",
           "auto_publish": False}
for key, value in (("subtitle.model_providers", catalog), ("subtitle.auto_profile", profile)):
    encoded = json.dumps(value, ensure_ascii=False).replace("'", "''")
    sql(f"insert into app_settings(key,value_json,version) values('{key}','{encoded}'::jsonb,1) "
        "on conflict(key) do update set value_json=excluded.value_json")
selective = {"task_id": pending, "input": {"key": raw_key}, "resume": True,
             "runtime_profile": False, "output_prefix": f"sub/{pending}/",
             "selective_retranslate": {"indices": [1, 3],
                                       "base_translated_segments_key": segments_key},
             "artifacts": {"source_segments_key": segments_key,
                           "final_subtitle_segments_key": segments_key}}
selected = call_action(pending, {"indices": [3, 1, 3]})
assert selected["status"] == "queued"
selective_flow = workflow(pending)
assert selective_flow["generation"] == 2
selective_config = selective_flow["config"]
assert selective_config["selective_retranslate"] == {
    "indices": [1, 3], "base_segments_key": segments_key,
    "base_sha256": hashlib.sha256(snapshot_bytes).hexdigest(), "source_job_id": source_job,
}
assert selective_config["subtitle"]["translate_enabled"] is True
assert selective_config["subtitle"]["translate_model_provider_id"] == "legacy"
assert selective_config["subtitle"]["translate_provider"] == "openai"
assert selective_config["render"] == source_config["render"]
assert selective_config["standalone_subtitle_runtime_profile"] is False
assert selective_config["auto_publish"] is False
assert selective_config["auto_publish_platforms"] == []
assert call(selective) == selected
with ThreadPoolExecutor(max_workers=4) as pool:
    replays = list(pool.map(lambda _: call_action(pending, {"indices": [1, 3]}), range(4)))
assert all(replay == selected for replay in replays), replays
call_action(pending, {"indices": [2]}, expected=409)
call_action(pending, {"indices": [999]}, expected=400)
call({**selective, "artifacts": {"source_segments_key": f"v2/sub/{pending}/foreign/segments.json"}},
     expected=400)
assert sql(f"select count(*) from vr2_workflows where task_id='{pending}'") == "2"
call({**pending_request, "after_render": {"publish": True, "publish_payload": {
    "platforms": ["bilibili", "bilibili"]}}}, expected=400)
call({**pending_request, "after_render": {"publish": True, "publish_payload": {
    "platforms": ["bilibili"], "unexpected": True}}}, expected=400)
call({**pending_request, "after_render": {"publish": True, "publish_payload": {
    "platforms": ["bilibili"], "meta": {"title": ""}}}}, expected=400)

explicit_task, explicit_raw, explicit_request = seed()
explicit_meta = {"title": "After render fixture", "typeid": 1,
                 "tags": ["fixture"], "copyright": 1}
explicit_publish = {
    "platforms": ["bilibili"], "meta": explicit_meta,
    "platform_options": {"bilibili": {"typeid_mode": "meta"}},
}
explicit_receipt = call({**explicit_request, "after_render": {
    "publish": True, "publish_payload": explicit_publish,
}})
explicit_flow = workflow(explicit_task)
explicit_config = explicit_flow["config"]
assert explicit_config["after_render_publish"]["platforms"] == ["bilibili"]
assert explicit_config["after_render_publish"]["meta"] == explicit_meta
assert explicit_config["after_render_input"] == {
    "key": explicit_raw, "sha256": hashlib.sha256(b"fixture media bytes").hexdigest(),
}
assert explicit_config["auto_publish"] is True
assert explicit_config["auto_publish_platforms"] == ["bilibili"]
assert explicit_config["auto_dub_p2"] is False
assert explicit_receipt["status"] == "queued"
assert sql(f"select count(*) from publish_batches where task_id='{explicit_task}'") == "0"
assert sql(f"select count(*) from publish_jobs where task_id='{explicit_task}'") == "0"
assert call({**explicit_request, "after_render": {
    "publish": True, "publish_payload": explicit_publish,
}}) == explicit_receipt
call_action(str(uuid.uuid4()), {"indices": [1]}, expected=404)
no_raw_task = str(uuid.uuid4())
sql(f"insert into tasks(id,source_type,source_license,runtime_owner,status) "
    f"values('{no_raw_task}','local','own','rust','downloaded')")
call_action(no_raw_task, {"indices": [1]}, expected=409)
assert sql(f"select count(*) from vr2_workflows where task_id='{no_raw_task}'") == "0"

invalid_snapshot_task, _, _ = seed()
invalid_flow, invalid_job = str(uuid.uuid4()), str(uuid.uuid4())
invalid_segments = f"v2/sub/{invalid_snapshot_task}/{invalid_job}/segments.json"
invalid_srt = f"v2/sub/{invalid_snapshot_task}/{invalid_job}/subtitle.srt"
bad_snapshot = {"source": [{"start_ms": 0, "end_ms": 1000, "text": "source"}],
                "translated": [{"start_ms": 0, "end_ms": 1000, "text": "translation"}],
                "translation": False}
asset(invalid_snapshot_task, "segments_json", invalid_segments,
      json.dumps(bad_snapshot).encode())
asset(invalid_snapshot_task, "subtitle_srt", invalid_srt, b"1\n00:00:00,000 --> 00:00:01,000\ntranslation\n")
invalid_config = {"subtitle": {"translate_provider": "mock"}, "render": {"video_codec": "h264"}}
invalid_config_sql = json.dumps(invalid_config).replace("'", "''")
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage,configuration)
  values('{invalid_flow}','{invalid_snapshot_task}',1,'succeeded','cleanup','{invalid_config_sql}'::jsonb);
  insert into vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state)
  values('{invalid_job}','{invalid_flow}','{invalid_snapshot_task}','subtitle',1,'fixture:{invalid_job}','succeeded')""")
call_action(invalid_snapshot_task, {"indices": [1]}, expected=409)
assert sql(f"select count(*) from vr2_workflows where task_id='{invalid_snapshot_task}'") == "1"
valid_snapshot = {**bad_snapshot, "translation": True}
(root / invalid_segments).write_text(json.dumps(valid_snapshot), encoding="utf-8")
sql(f"update vr2_workflows set configuration=configuration||'{{\"subtitle\":{{\"translate_provider\":\"mock\"}}}}'::jsonb where id='{invalid_flow}'")
call_action(invalid_snapshot_task, {"indices": [1]}, expected=409)
assert sql(f"select count(*) from vr2_workflows where task_id='{invalid_snapshot_task}'") == "1"
sql(f"update vr2_workflows set configuration=jsonb_set(configuration,'{{subtitle,translate_provider}}', '\"index_translate\"'::jsonb) where id='{invalid_flow}'")
index_selected = call_action(invalid_snapshot_task, {"indices": [1]})
assert index_selected["status"] == "queued"
assert workflow(invalid_snapshot_task)["config"]["subtitle"]["translate_provider"] == "index_translate"

oversized_task, _, _ = seed()
oversized_flow, oversized_job = str(uuid.uuid4()), str(uuid.uuid4())
oversized_key = f"v2/sub/{oversized_task}/{oversized_job}/segments.json"
asset(oversized_task, "segments_json", oversized_key, b" " * (8 * 1024 * 1024 + 1))
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage,configuration)
  values('{oversized_flow}','{oversized_task}',1,'succeeded','cleanup','{{}}'::jsonb);
  insert into vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state)
  values('{oversized_job}','{oversized_flow}','{oversized_task}','subtitle',1,'fixture:{oversized_job}','succeeded')""")
call_action(oversized_task, {"indices": [1]}, expected=400)

missing_task, _, _ = seed()
missing_flow, missing_job = str(uuid.uuid4()), str(uuid.uuid4())
missing_key = f"v2/sub/{missing_task}/{missing_job}/segments.json"
sql(f"""insert into assets(id,task_id,kind,storage_key,size_bytes)
  values(gen_random_uuid(),'{missing_task}','segments_json','{missing_key}',0);
  insert into vr2_workflows(id,task_id,generation,state,current_stage,configuration)
  values('{missing_flow}','{missing_task}',1,'succeeded','cleanup','{{}}'::jsonb);
  insert into vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state)
  values('{missing_job}','{missing_flow}','{missing_task}','subtitle',1,'fixture:{missing_job}','succeeded')""")
call_action(missing_task, {"indices": [1]}, expected=500)

manual_task, _, _ = seed()
manual_previous = str(uuid.uuid4())
manual_previous_config = {
    "subtitle": {"asr_engine": "openvino", "asr_language": "en", "retained": "yes"},
    "render": {"burn_in": False, "video_codec": "av1", "retained": "yes"},
    "preserved": True, "after_render_publish": {"stale": True},
    "subtitle_resume_plan": {"stale": True},
}
manual_config_sql = json.dumps(manual_previous_config).replace("'", "''")
sql(f"""insert into vr2_workflows(id,task_id,generation,state,current_stage,configuration)
  values('{manual_previous}','{manual_task}',1,'failed','render','{manual_config_sql}'::jsonb)""")
manual_body = {
    "resume": True, "asr_engine": "openvino", "asr_language": "zh",
    "translate_enabled": True, "translate_provider": "openai",
    "translate_batch_size": 5, "translate_parallelism": 4,
    "formats": ["srt", "ass"], "burn_in": True, "video_codec": "h264",
    "video_crf": 24, "prefer_youtube_subtitles": False,
    "youtube_subtitle_mode": "\u00a0 AUTO_SOURCE \u00a0",
    "translate_glossary": {"PCB-board": "电路板"},
}
manual_receipt = call_task_action(manual_task, "subtitle", manual_body)
assert manual_receipt["status"] == "pending"
manual_flow = workflow(manual_task)
assert manual_flow["generation"] == 2
manual_config = manual_flow["config"]
assert manual_config["preserved"] is True
assert manual_config["subtitle"] == {
    "asr_engine": "openvino", "asr_language": "zh", "retained": "yes",
    "resume": True, "translate_enabled": True, "translate_provider": "openai",
    "translate_batch_size": 5, "translate_parallelism": 4,
    "formats": ["srt", "ass"], "translate_glossary": {"PCB-board": "电路板"},
    "prefer_youtube_subtitles": True, "youtube_subtitle_mode": "auto_source",
}
assert manual_config["render"] == {
    "burn_in": True, "video_codec": "h264", "retained": "yes", "video_crf": 24,
}
assert manual_config["auto_publish"] is False
assert manual_config["auto_publish_platforms"] == []
assert "after_render_publish" not in manual_config
assert "subtitle_resume_plan" not in manual_config
with ThreadPoolExecutor(max_workers=4) as pool:
    manual_replays = list(pool.map(
        lambda _: call_task_action(manual_task, "subtitle", manual_body), range(4)
    ))
assert all(replay == manual_receipt for replay in manual_replays), manual_replays
call_task_action(manual_task, "subtitle", {**manual_body, "video_codec": "h265"}, expected=400)
call_task_action(manual_task, "subtitle", {**manual_body, "translate_batch_size": 51}, expected=400)
call_task_action(manual_task, "subtitle", {
    **manual_body, "translate_glossary": {"PCB-board": "甲", "pcb board": "乙"}
}, expected=400)
call_task_action(manual_task, "subtitle", {**manual_body, "auto_publish": True}, expected=400)
call_task_action(manual_task, "subtitle", {**manual_body, "resume": None}, expected=400)
manual_no_raw = str(uuid.uuid4())
sql(f"insert into tasks(id,source_type,source_license,runtime_owner,status) "
    f"values('{manual_no_raw}','local','own','rust','downloaded')")
call_task_action(manual_no_raw, "subtitle", {}, expected=409)
print("subtitle jobs PASS", flush=True)
