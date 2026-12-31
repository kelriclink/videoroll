#!/usr/bin/env python3
"""Run the installed worker's DB and wire libraries; substitute only loopback HTTP."""

import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from threading import Event, Lock, Thread
from urllib.parse import parse_qs, urlsplit
from urllib.request import Request, urlopen
from uuid import uuid4

from publish_bili_native_fixture import f, init, isolated_loopback, js, seed

CSRF = "TestMixedCase0123456789" * 3
COOKIE = f"SESSDATA=synthetic-native; bili_jct={CSRF}"


class Platform(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        try:
            self.dispatch()
        except Exception as error:
            self.server.errors.append(error)
            self.send_error(500)

    do_POST = do_PUT = do_GET

    def dispatch(self):
        s = self.server
        u = urlsplit(self.path)
        q = parse_qs(u.query, keep_blank_values=True)
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        status = 200
        if u.path == "/x/vupre/web/archive/view":
            assert self.headers["Cookie"] == COOKIE and q["aid"] == ["12345"]
            s.calls.append("owner")
            response = {"code": 0, "data": {"archive": {"aid": 12345, "bvid": "BV_fixture", "title": "Original",
                        "copyright": 1, "tid": 21, "tag": "sample", "desc": "example"}, "videos": s.videos}}
        elif u.path == "/x/vu/web/edit":
            assert self.headers["Cookie"] == COOKIE and q["csrf"] == [CSRF]
            data = json.loads(body)
            assert data["csrf"] == CSRF and data["aid"] == 12345 and data["title"] == "Original"
            assert [v["cid"] for v in data["videos"]] == [41001, 41002]
            assert data["videos"][1]["title"] == "Dubbed"
            s.videos = data["videos"]
            s.calls.append("edit")
            response = {"code": 0}
        elif u.path == "/x/web-interface/view":
            assert self.headers["Cookie"] == COOKIE and q["aid"] == ["12345"]
            s.calls.append("view")
            response = {"code": 0, "data": {"aid": 12345, "bvid": "BV_fixture", "pages": s.videos}}
        elif u.path == "/x/upload/web/image":
            assert self.headers["Cookie"] == COOKIE and q["csrf"] == [CSRF]
            assert b'filename="videoroll.' in body and b"00:00:00,000 --> 00:00:00,500" in body
            s.calls.append("upload-srt")
            response = {"code": 0, "data": {"location": "/bfs/subtitle/sample.srt"}}
        elif u.path == "/x/v2/dm/subtitle/draft/preSave":
            form = parse_qs(body.decode())
            assert form["csrf"] == [CSRF] and form["oid"] == [str(s.videos[-1]["cid"])]
            lan = json.loads(form["files"][0])[0]["lan"]
            s.calls.append("preSave-" + lan)
            response = {"code": 0}
        elif u.path == "/x/vupre/web/topic/search":
            assert self.headers["Cookie"] == COOKIE
            s.calls.append("activity")
            response = {"code": 0, "data": {"result": {"topics": [
                {"topic_id": "19", "mission_id": 20, "topic_name": "Fixture topic",
                 "act_protocol": "允许转载，欢迎参加活动"}], "page_info": {"has_more": False}}}}
        elif u.path == "/x/vu/web/cover/up":
            assert self.headers["Cookie"] == COOKIE
            form = parse_qs(body.decode())
            assert form["csrf"] == [CSRF] and form["cover"][0].startswith("data:image/png;base64,")
            s.calls.append("cover")
            response = {"code": 0, "data": {"url": "https://i0.hdslb.com/bfs/fixture.png"}}
        elif u.path == "/x/vupre/web/archive/types/predict":
            assert self.headers["Cookie"] == COOKIE and q["csrf"] == [CSRF]
            assert b'name="upload_id"' in body and b'fixture-upload' in body
            s.calls.append("predict")
            response = {"code": 0, "data": [{"id": 21}]}
        elif u.path == "/preupload":
            assert self.headers["Cookie"] == COOKIE
            assert q["size"] == [str(len(s.media))]
            s.calls.append("preupload")
            second = "owner" in s.calls or s.calls.count("preupload") == 2
            response = {"OK": 1, "endpoint": "//fixture.bilivideo.com", "upos_uri": "upos://bucket/second.mp4" if second else "upos://bucket/fixture.mp4",
                        "auth": "synthetic-upos", "biz_id": 41002 if second else 41001, "chunk_size": s.chunk}
        elif u.path in ("/bucket/fixture.mp4", "/bucket/second.mp4"):
            assert self.headers.get("Cookie") is None and self.headers["x-upos-auth"] == "synthetic-upos"
            if self.command == "POST" and "uploads" in q:
                s.calls.append("init")
                response = {"OK": 1, "upload_id": "fixture-upload"}
            elif self.command == "PUT":
                index = int(q["partNumber"][0])
                assert body == s.media[(index - 1) * s.chunk:index * s.chunk]
                with s.lock:
                    s.attempts[index] = s.attempts.get(index, 0) + 1
                    attempt = s.attempts[index]
                if index == 1 and attempt == 1:
                    assert s.part_two.wait(5), "part two never overlapped stalled part one"
                    status = 503
                if index == 2:
                    s.part_two.set()
                s.calls.append("part")
                response = None
            else:
                s.calls.append("complete")
                assert json.loads(body)["parts"] == [
                    {"partNumber": i, "eTag": f"etag-{i}"} for i in range(1, s.chunks + 1)]
                response = {"OK": 1}
        else:
            assert u.path == "/x/vu/web/add/v3" and self.command == "POST", u.path
            assert self.headers["Cookie"] == COOKIE and q["csrf"] == [CSRF]
            data = json.loads(body)
            assert data["csrf"] == CSRF and data["videos"][0]["cid"] == 41001
            if s.mode == "youtube":
                assert [v['cid'] for v in data['videos']] == s.expected_cids
                assert data['title'] == '【测试】Original' and data['tid'] == 21
                assert data['copyright'] == 2 and data['source'] == 'https://www.youtube.com/watch?v=UIKmSQqp8wY'
                assert 'Fixture summary' in data['desc']
            if s.mode == "shorten":
                assert data["cover"] == "https://i0.hdslb.com/bfs/fixture.png" and data["mission_id"] == 20
            if s.mode == "task-action":
                assert data["tid"] == 21
            s.calls.append("create")
            if s.mode == "disconnect":
                self.connection.shutdown(socket.SHUT_RDWR)
                self.close_connection = True
                return
            if s.mode == "rejected":
                response = {"code": -400, "message": "synthetic explicit rejection"}
            elif s.mode == "shorten" and s.calls.count("create") == 1:
                assert len(data["desc"]) == 1800
                response = {"code": "21010", "message": "简介过长"}
            else:
                if s.mode == "shorten":
                    assert len(data["desc"]) == 1599 and data["desc"].endswith("…")
                response = {"code": 0, "data": {"aid": "12345", "bvid": "BV_fixture"}}
        raw = b"" if response is None else json.dumps(response).encode()
        self.send_response(status)
        if self.command == "PUT" and status == 200:
            self.send_header("ETag", f'"etag-{index}"')
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)


def seed_native(root, media, with_options):
    task, workflow, job, lease, publish = seed(root, str(uuid4()))
    key = f"v2/render/{task}/fixture.mp4"
    (root / key).write_bytes(media)
    f.sql(f"""DELETE FROM app_settings WHERE key='b137.synthetic.bili-worker';
      INSERT INTO app_settings(key,value_json) VALUES
        ('bilibili.auth',{js({'cookie_enc': 'dbplain:v1:' + COOKIE})}),
        ('publish.review.settings',{js({'enabled': False, 'blocked_words': [], 'ai_rules': ''})})
         ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json;
      UPDATE app_settings SET value_json='{{"subtitle_sync_enabled":true,"upload_workers":4}}' WHERE key='bilibili.publish';
      UPDATE vr2_jobs SET state='pending',attempts=0,lease_token=NULL,lease_until=NULL WHERE id='{job}';
      UPDATE storage_objects SET checksum_sha256='{hashlib.sha256(media).hexdigest()}',size_bytes={len(media)} WHERE storage_key='{key}';""")
    if with_options:
        cover, srt = f"v2/artifacts/{task}/cover.png", f"v2/sub/{task}/subtitle.srt"
        patch = {"desc": "X" * 1800, "topic_id": 19, "mission_id": 20, "activity_name": "Fixture topic"}
        timeline = json.dumps({"source_language": "en", "target_language": "zh", "translation": True,
                               "source": [{"start_ms": 0, "end_ms": 500, "text": "sample"}],
                               "translated": [{"start_ms": 0, "end_ms": 500, "text": "测试"}]}).encode()
        for path, kind, raw in [(cover, "cover_image", b"\x89PNG\r\n\x1a\nsynthetic"),
                                (srt.replace("subtitle.srt", "segments.json"), "segments_json", timeline),
                                (srt, "subtitle_srt", b"1\n00:00:00,000 --> 00:00:00,500\nfixture\n")]:
            file = root / path
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(raw)
            f.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
                VALUES(gen_random_uuid(),'{task}','{kind}','{path}','{hashlib.sha256(raw).hexdigest()}',{len(raw)});
              INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
                VALUES('{path}','{hashlib.sha256(raw).hexdigest()}',{len(raw)},'live',now()+interval '1 hour');
              INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{path}','task','{task}','{kind}');""")
        f.sql(f"""UPDATE vr2_workflows SET configuration=jsonb_set(jsonb_set(configuration,
                '{{bilibili_direct_v1,meta}}',configuration#>'{{bilibili_direct_v1,meta}}'||{js(patch)}),
                '{{bilibili_direct_v1,cover_key}}',to_jsonb('{cover}'::text)) WHERE id='{workflow}';
              UPDATE publish_jobs SET meta_json=jsonb_set(meta_json,'{{meta}}',meta_json->'meta'||{js(patch)}) WHERE id='{publish}';""")
    return job, publish


def admit_task(root, db, media):
    task, account = str(uuid4()), str(uuid4())
    key = f"v2/render/{task}/p1.mp4"
    (root / key).parent.mkdir(parents=True)
    (root / key).write_bytes(media)
    f.sql(f"""DELETE FROM app_settings WHERE key LIKE 'runtime.bilibili.throttle.%';
      INSERT INTO accounts(id,platform,name,is_active,secrets_encrypted,rotated_at)
        VALUES ('{account}','bilibili','fixture-only',true,'dbplain:v1:{COOKIE}','2025-01-01Z');
      INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','authorized','rendered','rust');
      INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
        VALUES(gen_random_uuid(),'{task}','video_final','{key}','{hashlib.sha256(media).hexdigest()}',{len(media)});""")
    api = f.start(f.C, root, db, extra_env={"VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI": "true"})
    try:
        payload = {"platform": "bilibili", "account_id": account, "video_key": key,
                   "typeid_mode": "bilibili_predict", "meta": {"title": "Fixture", "typeid": 171,
                   "tags": ["sample"], "copyright": 1}}
        req = Request(f"http://127.0.0.1:{api[2]}/api/v1/tasks/{task}/actions/publish",
                      data=json.dumps(payload).encode(), headers={"x-videoroll-v2-internal-token": f.TOKEN,
                      "Content-Type": "application/json"})
        with urlopen(req, timeout=10) as res:
            assert res.status == 200
            original = json.load(res)["job_id"]
    finally:
        f.stop(api)
    return f.sql(f"SELECT id FROM vr2_jobs WHERE task_id='{task}' AND stage='publish'"), original


def admit_p2(root, db, job, media):
    task = f.sql(f"SELECT task_id FROM vr2_jobs WHERE id='{job}'")
    workflow, dub = str(uuid4()), str(uuid4())
    video, raw, sub = f"v2/dubbing/{task}/{dub}.mp4", f"v2/raw/{task}/raw.mp4", f"v2/sub/{task}/subtitle.srt"
    (root / video).parent.mkdir(parents=True)
    (root / video).write_bytes(media)
    f.sql(f"""DELETE FROM app_settings WHERE key LIKE 'runtime.bilibili.throttle.%';
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
          VALUES('{workflow}','{task}',2,'succeeded','dubbing','{{}}');
        INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result,available_at)
          VALUES('{dub}','{workflow}','{task}','dubbing',2,'fixture:{dub}','succeeded','{{}}',now());
        INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{task}','video_raw','{raw}'),
          (gen_random_uuid(),'{task}','video_dubbed','{video}');
        INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
          VALUES('{video}','{hashlib.sha256(media).hexdigest()}',{len(media)},'live',now()+interval '2 days');
        UPDATE operation_inbox SET dubbing_source_video_key='{raw}',dubbing_source_srt_key='{sub}',
          dubbing_output_video_key='{video}',dubbing_model_job_id=gen_random_uuid(),dubbing_model_status='succeeded',
          dubbing_run_created_at=now() WHERE id='{dub}';""")
    api = f.start(f.C, root, db, extra_env={"VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI": "true"})
    try:
        from bilibili_p2_admission_differential import call
        response = call(api[2], (task, job), {"dubbing_job_id": dub, "title": "Dubbed"})
        assert response[0] == 200, response
    finally:
        f.stop(api)


def run(binary, root, db):
    path = root / "synthetic.mp4"
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=160x96:rate=10",
                    "-t", "1", "-c:v", "mpeg4", str(path)], check=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Platform) as s:
        s.media = path.read_bytes()
        s.chunk = (len(s.media) + 3) // 4
        s.chunks = (len(s.media) + s.chunk - 1) // s.chunk
        assert s.chunks == 4
        s.lock = Lock()
        thread = Thread(target=s.serve_forever)
        thread.start()
        try:
            for mode, expected in [("shorten", "succeeded|published|12345|pending"),
                                   ("rejected", "failed|failed||"), ("disconnect", "unknown|unknown||"),
                                   ("task-action", "succeeded|published|12345|")]:
                s.mode, s.calls, s.errors, s.attempts, s.part_two = mode, [], [], {}, Event()
                s.videos = [{"cid": 41001, "title": "Original", "filename": "original"}]
                job, original = (admit_task(root, db, s.media) if mode == "task-action" else
                                 seed_native(root, s.media, mode == "shorten"))
                args = [binary, db, root, str(s.server_port)]
                env = {"PATH": os.defpath, "BILIBILI_PUBLISH_SUBMIT_BASE_SECONDS": "1", "BILIBILI_PUBLISH_SUBMIT_MAX_SECONDS": "1"}
                def tick():
                    return subprocess.run(args, capture_output=True, text=True, timeout=30, env=env)
                child = tick()
                state = f.sql(f"""SELECT j.state,p.state,COALESCE(p.aid,''),COALESCE(i.bili_sync_state,'')
                    FROM vr2_jobs j JOIN operation_inbox i ON i.id=j.id JOIN publish_jobs p ON p.task_id=j.task_id
                    WHERE j.id='{job}' AND p.id='{original}'""")
                assert (child.returncode, child.stdout.strip(), state) == (0, "1", expected), (
                    mode, child.stderr, state, s.calls, s.errors)
                assert not s.errors and s.attempts == {1: 2, 2: 1, 3: 1, 4: 1}
                assert s.calls.count("create") == (2 if mode == "shorten" else 1)
                if mode == "shorten":
                    assert s.calls.count("activity") == 2 and s.calls.count("cover") == 1
                    f.sql(f"UPDATE vr2_bilibili_subtitle_syncs SET next_attempt_at=now() WHERE publish_job_id='{job}'")
                    args.append("subtitles")
                    child = tick()
                    result = f.sql(f"SELECT state,last_error FROM vr2_bilibili_subtitle_syncs WHERE publish_job_id='{job}'")
                    assert child.returncode == 0 and result == "submitted|", (result, child.stderr, s.calls, s.errors)
                    assert s.calls.count("preSave-zh") == 1 and s.calls.count("preSave-en") == 1
                    assert tick().stdout.strip() == "0"
                    admit_p2(root, db, job, s.media)
                    args[-1] = "p2"
                    child = tick()
                    state = f.sql(f"SELECT p2_state,p2_uploaded_cid,p2_last_error FROM operation_inbox WHERE id='{job}'")
                    assert child.returncode == 0 and state == 'published|41002|', (state, child.stderr, s.calls, s.errors)
                    assert tick().stdout.strip() == "0" and s.calls.count("edit") == 1 and s.calls.count("owner") == 3
                    args[-1] = "subtitles"
                    child = tick()
                    sync = f.sql(f"SELECT bili_sync_state,bili_sync_parts FROM operation_inbox WHERE id='{job}'")
                    assert sync == 'submitted|2' and child.returncode == 0, (sync, child.stderr, s.calls, s.errors)
                    assert s.calls.count("preSave-zh") == 2 and s.calls.count("preSave-en") == 1 and not s.errors
                    assert tick().stdout.strip() == "0"
                    print("P2: admitted, uploaded, edited, owner CID confirmed, only new subtitle submitted", flush=True)
                    args.pop()
                if mode == "task-action":
                    assert s.calls.count("predict") == 1
                    assert f.sql(f"""SELECT b.state,(SELECT count(*) FROM outbox_events e WHERE e.aggregate_id=b.id::text),
                        p.response_json#>>'{{typeid,selected}}' FROM publish_jobs p JOIN publish_batches b ON b.id=p.batch_id
                        WHERE p.id='{original}'""") == "succeeded|2|21"
                    assert f.sql(f"""SELECT w.state,c.state,e.status,e.available_at>=b.finished_at+interval '24 hours'
                        FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN vr2_jobs c ON c.workflow_id=w.id
                        JOIN publish_batches b ON b.task_id=w.task_id JOIN outbox_events e ON e.aggregate_id=b.id::text
                        WHERE j.id='{job}' AND c.stage='cleanup' AND c.result->>'delegated_to'=e.operation_key
                        AND e.task_name='rust.publish.cleanup'""") == 'succeeded|succeeded|native_pending|t'
                elif mode in ('rejected', 'disconnect'):
                    assert f.sql(f"""SELECT count(*) FROM vr2_jobs c JOIN vr2_jobs j ON j.workflow_id=c.workflow_id
                        WHERE j.id='{job}' AND c.stage='cleanup'""") == '0'
                before = list(s.calls)
                child = tick()
                assert child.returncode == 0 and child.stdout.strip() == "0" and before == s.calls
                print(f"{mode}: production claim, credential, four concurrent parts and no false replay", flush=True)
        finally:
            s.shutdown()
            thread.join()


if __name__ == "__main__":
    isolated_loopback()
    with tempfile.TemporaryDirectory(prefix="vr-bili-native-") as tmp:
        root = Path(tmp)
        try:
            run(Path(sys.argv[1]).resolve(strict=True), root, init(root))
        finally:
            if f.created:
                subprocess.run(["docker", "rm", "-f", f.CONTAINER], stdout=subprocess.DEVNULL, check=True)
