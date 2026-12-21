"""Integration checks for C publish metadata draft generation."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading
import uuid
from urllib.error import HTTPError
from urllib.request import Request, urlopen


root = Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"])
token = os.environ["VIDEOROLL_V2_INTERNAL_TOKEN"]


def sql(query):
    return subprocess.check_output(
        ["docker", "exec", "videoroll-worker-test", "psql", "-U", "postgres",
         "-Atq", "-v", "ON_ERROR_STOP=1", "-c", query],
        text=True,
    ).strip()


def quote(value):
    return "'" + value.replace("'", "''") + "'"


def seed(source_type="youtube", source_url="https://youtu.be/abcdefghijk"):
    task = str(uuid.uuid4())
    url = "NULL" if source_url is None else quote(source_url)
    sql(f"""insert into tasks(id,source_type,source_url,source_license,status,runtime_owner)
      values('{task}','{source_type}',{url},'own','downloaded','rust')""")
    return task


def call(task, expected=200, payload=None, method="GET"):
    data = None if method == "GET" else json.dumps(payload, ensure_ascii=False).encode()
    request = Request(
        f"http://127.0.0.1:18080/api/v1/tasks/{task}/publish_meta/draft",
        data=data,
        headers={
            "x-videoroll-v2-internal-token": token,
            "content-type": "application/json",
        },
        method=method,
    )
    try:
        response = urlopen(request, timeout=15)
    except HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        assert response.status == expected, (response.status, expected, value)
        return value


class MockTitleHandler(BaseHTTPRequestHandler):
    seen = []

    def do_POST(self):
        length = int(self.headers.get("content-length", "0"))
        body = json.loads(self.rfile.read(length))
        self.seen.append((self.headers.get("authorization"), body))
        content = json.dumps({"translation": (
            "坏标题\n额外行" if len(self.seen) == 1 else "翻译后的标题"
        )}, ensure_ascii=False)
        result = json.dumps({
            "choices": [{"message": {"content": content}}],
            "usage": {"prompt_tokens": 4, "completion_tokens": 2, "total_tokens": 6},
        }, ensure_ascii=False).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(result)))
        self.end_headers()
        self.wfile.write(result)

    def log_message(self, *_args):
        pass


local = seed("local", None)
sql("""insert into app_settings(key,value_json,version) values
  ('bilibili.publish','{}'::jsonb,1)
  on conflict(key) do update set value_json=EXCLUDED.value_json;
  delete from app_settings where key in ('subtitle.auto_profile','subtitle.model_providers','ai.usage.pricing');
""")
default = call(local)["meta"]
assert default["title"] == "示例标题"
assert default["typeid"] == 17
assert default["tags"] == ["视频分享"]
assert default["desc"] == "示例简介（请包含来源/授权说明）"
default_post = call(local, method="POST", payload={
    "mode": "default",
    "meta": {"title": "POST 默认草稿", "tags": [], "custom": {"kept": True}},
})["meta"]
assert default_post["title"] == "POST 默认草稿"
assert default_post["typeid"] == 17
assert default_post["tags"] == ["视频分享"]
assert default_post["custom"] == {"kept": True}
assert call(local, method="POST", payload={"mode": "bad"}, expected=400)["detail"].startswith("invalid input:")
assert call(local, method="POST", payload={"meta": ["invalid"]}, expected=400)["detail"].startswith("invalid input:")
assert call(local, method="POST", payload={"mode": 4}, expected=422)
assert call(local, method="POST", payload=["invalid request"], expected=422)

source_task = seed()
info = {
    "title": "测试标题",
    "description": (
        "原视频：https://youtu.be/oldoldold00\n"
        "博主：旧作者\n"
        "项目地址：https://github.com/kelriclink/videoroll\n\n"
        "原始视频简介"
    ),
    "webpage_url": "https://www.youtube.com/watch?v=abcdefghijk",
    "uploader": "UP   主",
}
info_key = f"info/{source_task}/metadata.json"
info_path = root / info_key
info_path.parent.mkdir(parents=True, exist_ok=True)
info_path.write_text(json.dumps(info, ensure_ascii=False), encoding="utf-8")
sql(f"""insert into assets(id,task_id,kind,storage_key,size_bytes)
  values(gen_random_uuid(),'{source_task}','metadata_json','{info_key}',0);
  insert into app_settings(key,value_json,version) values
    ('bilibili.publish','{{"default_meta":{{"title":"模板标题","typeid":21,"tags":["科技"]}}}}'::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json;
  insert into app_settings(key,value_json,version) values
    ('subtitle.auto_profile','{{"publish_title_prefix":"【源】","publish_enable_reprint":true,"publish_translate_title":true}}'::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json;
""")
source_result = call(source_task)["meta"]
assert source_result["title"] == "【源】测试标题-UP 主", source_result
assert source_result["typeid"] == 21
assert source_result["tags"] == ["科技"]
assert source_result["copyright"] == 2
assert source_result["source"] == info["webpage_url"]
assert source_result["desc"] == (
    "原视频：https://www.youtube.com/watch?v=abcdefghijk\n"
    "博主：UP   主\n"
    "项目地址：https://github.com/kelriclink/videoroll\n\n"
    "原始视频简介"
), source_result["desc"]
source_post = call(source_task, method="POST", payload={
    "mode": "source",
    "meta": {"title": "请求标题", "custom": {"source_mode": True}},
})["meta"]
assert source_post["title"] == source_result["title"], source_post
assert source_post["custom"] == {"source_mode": True}
assert source_post["tags"] == ["科技"]

saved_task = seed()
saved = {
    "title": "保留的草稿",
    "desc": "保存时的描述",
    "tags": [],
    "typeid": 42,
    "copyright": 1,
    "source": "",
    "custom": {"kept": True},
}
saved_key = f"meta/{saved_task}/publish_meta.json"
saved_path = root / saved_key
saved_path.parent.mkdir(parents=True, exist_ok=True)
saved_path.write_text(json.dumps(saved, ensure_ascii=False, indent=2), encoding="utf-8")
saved_result = call(saved_task)["meta"]
assert saved_result["title"] == saved["title"]
assert saved_result["tags"] == ["视频分享"]
assert saved_result["custom"] == {"kept": True}
auto_post = call(saved_task, method="POST", payload={
    "meta": {"title": "POST 覆盖标题", "custom": {"kept": False}},
})["meta"]
assert auto_post["title"] == "POST 覆盖标题"
assert auto_post["desc"] == saved["desc"]
assert auto_post["custom"] == {"kept": False}
default_over_saved = call(saved_task, method="POST", payload={
    "mode": "default",
    "meta": {"title": "默认模式标题", "custom": {"mode": "default"}},
})["meta"]
assert default_over_saved["title"] == "默认模式标题"
assert default_over_saved["desc"] == "示例简介（请包含来源/授权说明）"
assert default_over_saved["custom"] == {"mode": "default"}
source_over_saved = call(saved_task, method="POST", payload={
    "mode": "source",
    "meta": {"custom": {"mode": "source"}},
})["meta"]
assert source_over_saved["title"] == "【源】模板标题", source_over_saved
assert source_over_saved["source"] == "https://youtu.be/abcdefghijk"
assert source_over_saved["custom"] == {"mode": "source"}

server = ThreadingHTTPServer(("127.0.0.1", 0), MockTitleHandler)
thread = threading.Thread(target=server.serve_forever, daemon=True)
thread.start()
model_task = seed()
info = {
    "title": "Original English Title",
    "description": "English description",
    "webpage_url": "https://youtu.be/abcdefghijk",
    "uploader": "Uploader",
}
info_key = f"info/{model_task}/metadata.json"
info_path = root / info_key
info_path.parent.mkdir(parents=True, exist_ok=True)
info_path.write_text(json.dumps(info, ensure_ascii=False), encoding="utf-8")
base = f"http://127.0.0.1:{server.server_port}/v1"
provider_settings = {
    "providers": [{
        "id": "draft-fixture",
        "name": "draft fixture",
        "api_type": "openai",
        "base_url": base,
        "api_key_enc": "dbplain:v1:fixture-title-token",
        "timeout_seconds": 20,
        "models": [{"id": "draft-model"}],
    }],
}
sql(f"""insert into assets(id,task_id,kind,storage_key,size_bytes)
  values(gen_random_uuid(),'{model_task}','metadata_json','{info_key}',0);
  insert into app_settings(key,value_json,version) values
    ('subtitle.auto_profile','{{"publish_title_prefix":"【译】","publish_enable_reprint":false,"translate_model_provider_id":"draft-fixture","translate_model_id":"draft-model"}}'::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json;
  insert into app_settings(key,value_json,version) values
    ('subtitle.model_providers',{quote(json.dumps(provider_settings, ensure_ascii=False))}::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json;
  insert into app_settings(key,value_json,version) values
    ('bilibili.tags.{model_task}', '{{"summary":"标题背景"}}'::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json;
  insert into app_settings(key,value_json,version) values
    ('subtitle.translate', '{{"default_provider":"openai","default_target_lang":"ja","default_style":"简洁自然"}}'::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json;
  insert into app_settings(key,value_json,version) values
    ('ai.usage.pricing', '{{"models":{{"draft-model":{{"input_per_million_usd":2,"output_per_million_usd":3}}}}}}'::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json;
""")
translated = call(model_task)["meta"]
assert translated["title"] == "【译】翻译后的标题-Uploader", translated
assert translated["copyright"] == 1
assert translated["source"] == ""
assert len(MockTitleHandler.seen) == 2
for auth, request_body in MockTitleHandler.seen:
    assert auth == "Bearer fixture-title-token"
    user_content = json.loads(request_body["messages"][1]["content"])
    assert user_content["title"] == "Original English Title"
    assert user_content["target_lang"] == "ja"
    assert user_content["style"] == "简洁自然"
assert json.loads(MockTitleHandler.seen[0][1]["messages"][1]["content"])["context"] == "标题背景"
assert json.loads(MockTitleHandler.seen[1][1]["messages"][1]["content"])["context"] == ""
usage = sql(f"select count(*) from ai_usage_events where task_id='{model_task}' and operation='publish_title'")
assert usage == "2", usage
costs = sql(f"select string_agg(estimated_cost_microusd::text, ',' order by id) from ai_usage_events where task_id='{model_task}' and operation='publish_title'")
assert costs == "14,14", costs

null_prefix_task = seed()
null_prefix_info = {
    "title": "没有标题前缀",
    "description": "简介",
    "webpage_url": "https://youtu.be/abcdefghijk",
}
null_prefix_key = f"info/{null_prefix_task}/metadata.json"
null_prefix_path = root / null_prefix_key
null_prefix_path.parent.mkdir(parents=True, exist_ok=True)
null_prefix_path.write_text(json.dumps(null_prefix_info, ensure_ascii=False), encoding="utf-8")
sql(f"""insert into assets(id,task_id,kind,storage_key,size_bytes)
  values(gen_random_uuid(),'{null_prefix_task}','metadata_json','{null_prefix_key}',0);
  insert into app_settings(key,value_json,version) values
    ('subtitle.auto_profile','{{"publish_title_prefix":null,"publish_translate_title":false}}'::jsonb,1)
    on conflict(key) do update set value_json=EXCLUDED.value_json;
""")
null_prefix_result = call(null_prefix_task)["meta"]
assert null_prefix_result["title"] == "没有标题前缀", null_prefix_result

call(str(uuid.uuid4()), expected=404)
server.shutdown()
server.server_close()
print("publish draft read PASS", flush=True)
