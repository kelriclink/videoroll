#!/usr/bin/env python3
"""Offline P1 execution against a disposable DB and a loopback wire fixture.

Run from an isolated network and mount namespace, e.g.
unshare -mn -- python3 tests/publish_bili_native_fixture.py /tmp/path/to/fixture
"""

import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from threading import Thread
from urllib.parse import parse_qs, urlsplit
from uuid import uuid4

os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/nonexistent/no-rust-worker")
from bilibili_p2_admission_differential import init, js
import source_recovery_differential as f

MEDIA = b"fixture-media"
STEPS = ["preupload", "init", "part", "complete", "create"]


def direct_payload(key, publish):
    meta = {"copyright": 1, "cover": "", "desc": "Synthetic metadata", "desc_format_id": 9999,
            "dynamic": "", "mission_id": None, "no_reprint": 1, "source": "",
            "subtitle": {"lan": "", "open": 0}, "tags": ["fixture"], "title": "Synthetic P1",
            "topic_id": None, "typeid": 171, "web_os": 3}
    request = {"meta": meta, "video": {"type": "storage", "key": key}, "video_parts": [],
               "account_id": None, "platform": "bilibili", "typeid_mode": "meta"}
    config = {"auto_publish": True, "auto_publish_platforms": ["bilibili"],
              "bilibili_direct_v1": {"publish_job_id": publish, "meta": meta, "cover_key": None,
                  "typeid_mode": "meta", "parts": [{"key": key, "kind": "video_final", "title": ""}]}}
    return meta, request, config


def seed(root, marker):
    task, workflow, job, lease, publish = (str(uuid4()) for _ in range(5))
    key = f"v2/render/{task}/fixture.mp4"
    file = root / key
    file.parent.mkdir(parents=True)
    file.write_bytes(MEDIA)
    sha = hashlib.sha256(MEDIA).hexdigest()
    meta, request, config = direct_payload(key, publish)
    f.sql(f"""DELETE FROM app_settings WHERE key IN ('b137.synthetic.bili-worker', 'bilibili.publish',
        'runtime.bilibili.throttle.upload', 'runtime.bilibili.throttle.submit');
      INSERT INTO app_settings(key,value_json) VALUES
        ('b137.synthetic.bili-worker',to_jsonb('{marker}'::text)),
        ('bilibili.publish','{{"subtitle_sync_enabled":false,"upload_workers":1}}');
      INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,publish_meta_json)
        VALUES('{task}','local','own','publishing','rust',{js(meta)});
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{workflow}','{task}',1,'running','publish',{js(config)});
      INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,attempts,max_attempts,lease_token,lease_until,available_at)
        VALUES('{job}','{workflow}','{task}','publish',1,'vr2:{workflow}:publish:1','running',1,1,'{lease}',now()+interval '1 hour',now());
      INSERT INTO publish_jobs(id,task_id,platform,state,meta_json,operation_key,lease_owner,lease_until)
        VALUES('{publish}','{task}','bilibili','submitting',{js(request)},'publish-job:{publish}','rust-v2',now()+interval '1 hour');
      INSERT INTO operation_inbox(id,operation_key,status,request_json,lease_owner,lease_until,runtime_engine)
        VALUES(gen_random_uuid(),'publish-job:{publish}','processing','{{}}','rust-v2',now()+interval '1 hour','python');
      INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{task}','video_final','{key}');
      INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
        VALUES('{key}','{sha}',{len(MEDIA)},'live',now()+interval '1 hour');
      INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','task','{task}','video_final');""")
    return task, workflow, job, lease, publish


class Platform(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        self.response()

    do_POST = do_PUT = do_GET

    def response(self):
        try:
            self.dispatch()
        except Exception as exc:
            self.server.errors.append(exc)
            self.send_error(500)

    def dispatch(self):
        s = self.server
        req = urlsplit(self.path)
        query = parse_qs(req.query, keep_blank_values=True)
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        media = getattr(s, "media", MEDIA)
        filename = getattr(s, "filename", "fixture.mp4")
        assert f.sql(f"SELECT started_at IS NOT NULL FROM publish_jobs WHERE id='{s.ids[4]}'") == "t"
        if req.path == "/preupload" and self.command == "GET":
            assert query["name"] == [filename] and query["size"] == [str(len(media))]
            step = "preupload"
            response = {"OK": 1, "endpoint": "//fixture.bilivideo.com", "upos_uri": "upos://bucket/fixture.mp4",
                        "auth": "synthetic-upos", "biz_id": 41001, "chunk_size": max(32, len(media))}
        elif req.path == "/bucket/fixture.mp4" and self.command == "POST" and "uploads" in query:
            step, response = "init", {"OK": 1, "upload_id": "fixture-upload"}
            assert query["biz_id"] == ["41001"]
        elif req.path == "/bucket/fixture.mp4" and self.command == "PUT":
            step, response = "part", None
            assert query["partNumber"] == ["1"] and query["uploadId"] == ["fixture-upload"] and body == media
        elif req.path == "/bucket/fixture.mp4" and self.command == "POST":
            step, response = "complete", {"OK": 1}
            assert query["uploadId"] == ["fixture-upload"] and json.loads(body)["parts"] == [
                {"partNumber": 1, "eTag": "fixture-etag"}]
        else:
            assert req.path == "/x/vu/web/add/v3" and self.command == "POST", req.path
            step, response = "create", {"code": 0, "data": {"aid": 12345, "bvid": "BVfixture"}}
            assert json.loads(body)["videos"] == [
                {"filename": "fixture", "title": "Synthetic P1", "desc": "", "cid": 41001}]
            if getattr(s, "before_ack", None):
                s.before_ack()
            if s.mode == "lost-lease":
                f.sql(f"UPDATE vr2_jobs SET lease_token=gen_random_uuid() WHERE id='{s.ids[2]}'")
            if s.mode == "invalid":
                response = {"code": 0, "data": {"bvid": "not-a-valid-bvid"}}
        s.calls.append(step)
        if step == "create" and s.mode == "disconnect":
            self.connection.shutdown(socket.SHUT_RDWR)
            self.close_connection = True
            return
        wire = b"" if response is None else json.dumps(response).encode()
        self.send_response(200)
        if step == "part":
            self.send_header("ETag", "fixture-etag")
        self.send_header("Content-Length", str(len(wire)))
        self.end_headers()
        self.wfile.write(wire)


def run(binary, db, root, ordinary):
    marker = str(uuid4())
    with HTTPServer(("127.0.0.1", 0), Platform) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            cases = [("confirmed", 1), ("disconnect", 2), ("invalid", 2),
                     ("lost-lease", 3), ("late-settlement-rollback", 3)]
            for mode, expected in ([("ordinary-hard-off", 0)] if ordinary else cases):
                server.mode, server.calls, server.errors = mode, [], []
                server.ids = seed(root, marker)
                task, workflow, job, lease, publish = server.ids
                if mode == "late-settlement-rollback":
                    # Fail only the final cursor UPDATE, after writing all
                    # receipts, the success event and the pending Cleanup.
                    f.sql(f"ALTER TABLE pipeline_runs ADD CONSTRAINT fixture_block_cleanup "
                          f"CHECK (id <> '{workflow}' OR current_stage <> 'cleanup')")
                args = [binary, db, root, str(server.server_port), marker, task, workflow, job, lease]
                env = {"VIDEOROLL_V2_BILIBILI_SUBTITLES": "false"}
                def invoke():
                    child = subprocess.run(args, env=env, capture_output=True, text=True, timeout=15)
                    assert child.returncode == 0, (mode, child.returncode, child.stderr)
                    assert not server.errors, (mode, server.errors)
                    return int(child.stdout), child.stderr
                observed, detail = invoke()
                assert observed == expected, (mode, observed, detail, server.calls)
                if ordinary:
                    assert not server.calls
                    assert f.sql(f"SELECT started_at IS NULL FROM publish_jobs WHERE id='{publish}'") == "t"
                    print("ordinary-hard-off: zero wire calls and no start marker", flush=True)
                    break
                assert server.calls == STEPS, (mode, server.calls)
                state = f.sql(f"""SELECT t.status,j.state,p.state,w.current_stage, p.started_at IS NOT NULL,
                      coalesce(p.aid,''),coalesce(p.bvid,''),
                      coalesce(p.response_json->>'confirmed',''),
                      (SELECT count(*) FROM vr2_jobs WHERE workflow_id=w.id AND stage='cleanup'),
                      (SELECT status FROM operation_inbox WHERE operation_key=p.operation_key)
                      FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id JOIN vr2_jobs j ON j.workflow_id=w.id
                      JOIN publish_jobs p ON p.task_id=t.id WHERE j.id='{job}' AND p.id='{publish}';""")
                states = {1: "published|succeeded|published|cleanup|t|12345|BVfixture|true|1|completed",
                          2: "failed|unknown|unknown|publish|t|||false|0|completed",
                          3: "publishing|running|submitting|publish|t||||0|processing"}
                assert state == states[expected], (mode, state)
                if mode == "late-settlement-rollback":
                    assert f.sql(f"""SELECT j.result IS NULL AND j.finished_at IS NULL AND j.lease_token='{lease}'
                      AND p.response_json IS NULL AND p.finished_at IS NULL AND p.external_id IS NULL
                      AND i.result_json IS NULL AND i.completed_at IS NULL
                      AND NOT EXISTS(SELECT 1 FROM workflow_events WHERE job_id=j.id)
                      FROM vr2_jobs j JOIN publish_jobs p ON p.task_id=j.task_id
                      JOIN operation_inbox i ON i.operation_key=p.operation_key
                      WHERE j.id='{job}' AND p.id='{publish}'""") == "t"
                    # Removing the fixture fault must not permit a replay.
                    f.sql("ALTER TABLE pipeline_runs DROP CONSTRAINT fixture_block_cleanup")
                server.calls.clear()
                result, detail = invoke()
                assert result == 0 and not server.calls, (mode, server.calls, result, detail)
                if mode == "lost-lease":
                    # Even the current new lease cannot replay the marked submission.
                    args[-1] = f.sql(f"SELECT lease_token FROM vr2_jobs WHERE id='{job}'")
                    assert args[-1] != lease
                    result, detail = invoke()
                    assert result == 0 and not server.calls, (mode, server.calls, result, detail)
                print(f"{mode}: durable state and fresh-process no replay passed", flush=True)
        finally:
            server.shutdown()
            thread.join()


def isolated_loopback():
    if sys.flags.optimize:
        raise RuntimeError("P1 test fixture requires Python assertions")
    if socket.if_nameindex() != [(1, "lo")] or any(
            os.readlink(f"/proc/self/ns/{ns}") == os.readlink(f"/proc/1/ns/{ns}")
            for ns in ("net", "mnt")):
        raise RuntimeError("P1 test fixture requires separate network and mount namespaces with only lo")
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)


if __name__ == "__main__":
    assert len(sys.argv) == 2 or sys.argv[2:] == ["--ordinary"]
    isolated_loopback()
    with tempfile.TemporaryDirectory(prefix="vr-bili-native-", dir="/tmp") as tmp:
        root = Path(tmp)
        try:
            run(Path(sys.argv[1]).resolve(strict=True), init(root), root, len(sys.argv) == 3)
        finally:
            if f.created:
                subprocess.run(["docker", "rm", "-f", f.CONTAINER], stdout=subprocess.DEVNULL, check=True)
