#!/usr/bin/env python3
"""Same local C-API task through resident media stages and OFFLINE P1.

Two fixture-only boundaries: local raw registration + Download enqueue,
and attachment of an already-leased direct P1 ledger to the existing Publish
operation. No upload API, production publish admission, or Cleanup consumer.
From backend/c: bash tests/publish_bili_native_fixture.sh <CMake build> --media
"""
from hashlib import sha256
from http.server import HTTPServer, ThreadingHTTPServer
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from threading import Thread
from urllib.request import Request, urlopen
from uuid import UUID, uuid4

from publish_bili_native_fixture import Platform, STEPS, direct_payload, f, init, isolated_loopback, js
from download_ordinary_reuse_differential import wait
from native_media_pipeline import resident
from native_subtitle_lease_differential import setting
from render_local_differential import media, receipt
from render_worker import expect, worker as render_worker
from subtitle_external_tick import TRANSCRIPT, Whisper, job, verify_request

sql = f.sql


def source(task):
    return sql(f"SELECT source_type,source_license,source_url IS NULL,runtime_owner,runtime_origin "
               f"FROM tasks WHERE id='{task}'")


def local_input(root, port):
    req = Request(f"http://127.0.0.1:{port}/api/v1/tasks", data=b'{"source_type":"local"}',
                  headers={"Content-Type": "application/json", "x-videoroll-v2-internal-token": f.TOKEN})
    with urlopen(req, timeout=15) as response:
        body = json.load(response)
        assert response.status == 201 and body["status"] == "CREATED", body
    task, flow, download = str(UUID(body["id"])), str(uuid4()), str(uuid4())
    assert source(task) == "local|own|t|rust|local_upload"
    assert sql(f"SELECT count(*) FROM vr2_workflows WHERE task_id='{task}'") == "0"
    assert sql(f"SELECT count(*) FROM assets WHERE task_id='{task}'") == "0"

    # Fixture boundary 1: media belongs to the API-created task from the start.
    key = f"v2/raw/{task}/source.mp4"
    raw = root / key
    raw.parent.mkdir(parents=True)
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:d=3",
                    "-f", "lavfi", "-i", "sine=frequency=440:duration=3", "-c:v", "libx264",
                    "-threads", "1", "-c:a", "aac", "-shortest", str(raw)], check=True, timeout=20)
    size, digest = raw.stat().st_size, sha256(raw.read_bytes()).hexdigest()
    sql(f"""BEGIN;
      INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
        VALUES(gen_random_uuid(),'{task}','video_raw','{key}','{digest}',{size});
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{flow}','{task}',1,'running','download','{{"auto_publish":false,"auto_dub_p2":false}}');
      INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)
        VALUES('{download}','{flow}','{task}','download',1,'vr2:{flow}:download:1','{{}}',4,'rust-v2');
      COMMIT;""")
    return task, flow, download, raw, key, digest, size


def stages(root, db, data):
    task, flow, download, raw, key, digest, size = data
    env = dict(f.env_for(root, db), SUBTITLE_EXTERNAL_WHISPER_API_KEY="test-whisper-key")
    profile = {"translate_enabled": False, "asr_language": "en", "youtube_subtitle_mode": "off",
               "formats": ["srt", "ass"], "auto_publish": False, "auto_dub_p2": False,
               "burn_in": True, "video_crf": 20, "video_preset": "veryfast"}
    setting("subtitle.auto_profile", profile)
    setting("workflow.global_pause", {"paused": False})
    with resident(root, env, "download-worker"):
        wait(lambda: sql(f"SELECT state FROM vr2_jobs WHERE id='{download}'") == "succeeded")
    result = json.loads(sql(f"SELECT result FROM vr2_jobs WHERE id='{download}'"))
    assert (result["storage_key"], result["sha256"], result["size_bytes"]) == (key, digest, size), result
    assert sql(f"SELECT count(*) FROM storage_object_refs WHERE owner_id='{flow}' AND role='video_raw' "
               f"AND storage_key='{key}'") == "1"

    subtitle = sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='subtitle' AND state='pending'")
    ids = task, flow, subtitle
    with ThreadingHTTPServer(("127.0.0.1", 0), Whisper) as asr:
        asr.requests, asr.replies, asr.on_request = [], [(200, TRANSCRIPT)], None
        setting("subtitle.asr", {"default_engine": "external-whisper", "default_model": "large-v3",
                                "external_whisper": {"base_url": f"http://127.0.0.1:{asr.server_port}/v1"}})
        thread = Thread(target=asr.serve_forever)
        thread.start()
        try:
            with resident(root, env, "subtitle-worker"):
                wait(lambda: job(ids)[0] == "succeeded", seconds=25)
            result = job(ids)[2]
            assert result["cues"] == 1 and result["no_speech"] is False, result
            assert "This is a test." in (root / result["srt_key"]).read_text()
            assert (root / result["ass_key"]).is_file()
            assert len(asr.requests) == 1
            verify_request(asr.requests[0], True)
        finally:
            asr.shutdown()
            thread.join()

    render = sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='render' AND state='pending'")
    entry = {"root": root, "ids": ids, "render": render}
    with render_worker(root, env) as proc:
        expect(proc, entry, "succeeded")
    rendered, final = receipt(entry, "dubbing")
    source_media, final_media = media(raw), media(final)
    assert key != rendered["storage_key"] and source_media[1] != final_media[1]
    assert source_media[2] == final_media[2], "render changed the decoded audio"
    with resident(root, dict(env, VIDEOROLL_V2_C_DUBBING_SKIP_ONLY="true"), "dubbing-worker"):
        wait(lambda: sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{flow}'") == "publish", seconds=12)
    assert sql(f"SELECT string_agg(stage,',' ORDER BY stage) FROM vr2_jobs WHERE workflow_id='{flow}' "
               "AND state='succeeded' AND attempts=1") == "download,dubbing,render,subtitle"
    assert json.loads(sql(f"SELECT result FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='dubbing'")) == {
        "skipped": "automatic P2 dubbing is disabled"}
    assert sql(f"SELECT count(*) FROM publish_jobs WHERE task_id='{task}'") == "0"
    print(f"PASS single C API local task {task} workflow {flow}: resident Download reuse, Subtitle, CPU Render, Dubbing skip", flush=True)
    return rendered, final


def lease_p1(task, flow, key, marker):
    # Fixture boundary 2: attach test-only direct ledger to the pending stage;
    # add the required task pin to the already registered rendering (no copy).
    job_id = str(UUID(sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}' AND stage='publish' "
                          "AND state='pending' AND attempts=0 AND max_attempts=1")))
    publish, lease = str(uuid4()), str(uuid4())
    meta, request, config = direct_payload(key, publish)
    sql(f"""BEGIN;
      INSERT INTO app_settings(key,value_json) VALUES
        ('b137.synthetic.bili-worker',to_jsonb('{marker}'::text)),
        ('bilibili.publish','{{"subtitle_sync_enabled":false,"upload_workers":1}}')
        ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json;
      UPDATE tasks SET status='publishing',publish_meta_json={js(meta)} WHERE id='{task}' AND status='rendered';
      UPDATE vr2_workflows SET configuration=configuration||{js(config)} WHERE id='{flow}' AND current_stage='publish';
      UPDATE vr2_jobs SET state='running',attempts=1,lease_token='{lease}',lease_until=now()+interval '5 minutes'
        WHERE id='{job_id}' AND state='pending' AND attempts=0;
      INSERT INTO publish_jobs(id,task_id,platform,state,meta_json,operation_key,lease_owner,lease_until)
        VALUES('{publish}','{task}','bilibili','submitting',{js(request)},'publish-job:{publish}','rust-v2',now()+interval '5 minutes');
      INSERT INTO operation_inbox(id,operation_key,status,request_json,lease_owner,lease_until,runtime_engine)
        VALUES(gen_random_uuid(),'publish-job:{publish}','processing','{{}}','rust-v2',now()+interval '5 minutes','python');
      INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
        VALUES({f.literal(key)},'task','{task}','video_final');
      COMMIT;""")
    return task, flow, job_id, lease, publish


def settlement(ids):
    task, flow, job_id, _, publish = ids
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task', t.status, 'flow', jsonb_build_array(w.state,w.current_stage),
      'stage', jsonb_build_array(j.state,j.attempts,j.result,j.lease_token IS NULL,j.finished_at IS NOT NULL),
      'publish', jsonb_build_array(p.state,p.aid,p.bvid,p.external_id,p.response_json,p.started_at IS NOT NULL,
                                      p.lease_owner IS NULL AND p.lease_until IS NULL,p.finished_at IS NOT NULL),
      'inbox', jsonb_build_array(i.status,i.result_json,i.completed_at IS NOT NULL,
                                      i.lease_owner IS NULL AND i.lease_until IS NULL),
      'events', (SELECT jsonb_agg(e.details) FROM workflow_events e WHERE e.job_id=j.id AND e.kind='job.succeeded'),
      'cleanup', (SELECT jsonb_agg(jsonb_build_array(c.task_id,c.generation,c.operation_key,c.status,
                      c.attempt_count,c.max_attempts,c.runtime_engine,c.lease_token,c.started_at,c.result_json))
                    FROM operation_inbox c WHERE c.workflow_id=w.id AND c.stage='cleanup'))
      FROM tasks t JOIN vr2_workflows w ON w.task_id=t.id JOIN vr2_jobs j ON j.workflow_id=w.id
      JOIN publish_jobs p ON p.task_id=t.id JOIN operation_inbox i ON i.operation_key=p.operation_key
      WHERE t.id='{task}' AND w.id='{flow}' AND j.id='{job_id}' AND p.id='{publish}';"""))


def stored(root, task):
    """Compare all registered assets, their bytes, objects and pins."""
    assets = json.loads(sql(f"""SELECT jsonb_agg(jsonb_build_object(
      'asset',to_jsonb(a), 'object',to_jsonb(o),
      'refs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY owner_type,owner_id,role)
              FROM storage_object_refs r WHERE r.storage_key=a.storage_key)) ORDER BY a.id)
      FROM assets a LEFT JOIN storage_objects o USING(storage_key) WHERE a.task_id='{task}';"""))
    return assets, {e["asset"]["storage_key"]: sha256((root / e["asset"]["storage_key"]).read_bytes()).hexdigest()
                    for e in assets}


def submit(binaries, db, root, task, flow, rendered, final):
    fixture, ordinary = binaries
    marker = str(uuid4())
    ids = lease_p1(task, flow, rendered["storage_key"], marker)
    storage = stored(root, task)
    before = settlement(ids)
    assert before["task"] == "publishing" and before["flow"] == ["running", "publish"]
    assert before["stage"] == ["running", 1, None, False, False], before
    assert before["publish"] == ["submitting", None, None, None, None, False, False, False], before
    assert before["inbox"] == ["processing", None, False, False], before
    assert before["cleanup"] is None and before["events"] is None

    with HTTPServer(("127.0.0.1", 0), Platform) as server:
        server.ids, server.mode, server.calls, server.errors = ids, "confirmed", [], []
        server.media, server.filename = final.read_bytes(), final.name
        assert 32 < len(server.media) < 1024 * 1024
        assert rendered["sha256"] == sha256(server.media).hexdigest()
        assert rendered["size_bytes"] == len(server.media)

        def before_ack():
            marked = settlement(ids)  # separate PostgreSQL connection while /create is in flight
            assert marked["publish"][5] is True
            marked["publish"][5] = False
            assert marked == before, marked

        server.before_ack = before_ack
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            def invoke(binary, expected):
                proc = subprocess.run([binary, db, root, str(server.server_port), marker, *ids[:4], "--rendered-media"],
                                      env={"VIDEOROLL_V2_BILIBILI_SUBTITLES": "false"},
                                      text=True, capture_output=True, timeout=20)
                assert (proc.returncode, proc.stdout.strip()) == (0, str(expected)) and not server.errors, (proc, server.errors)

            invoke(ordinary, 0)
            assert not server.calls and settlement(ids) == before
            invoke(fixture, 1)
            assert server.calls == STEPS
            after = settlement(ids)  # all transactional effects in one SQL snapshot
            response = after["publish"][4]
            result = after["stage"][2]
            assert after["task"] == "published" and after["flow"] == ["running", "cleanup"], after
            assert after["stage"] == ["succeeded", 1, result, True, True], after
            assert after["publish"] == ["published", "12345", "BVfixture", "BVfixture", response, True, True, True], after
            assert response["confirmed"] is True and response["aid"] == "12345" and response["bvid"] == "BVfixture", response
            assert result["aid"] == 12345 and result["bvid"] == "BVfixture", result
            assert after["inbox"] == ["completed", response, True, True], after
            assert after["events"] == [{"stage": "publish", "result": result}], after
            assert after["cleanup"] == [[task, 1, f"vr2:{flow}:cleanup:1", "pending", 0, 5, "rust-v2", None, None, None]], after
            invoke(fixture, 0)
            assert server.calls == STEPS and settlement(ids) == after
        finally:
            server.shutdown()
            thread.join()
    assert stored(root, task) == storage, "P1 or Cleanup changed/deleted a registered asset or pin"
    assert source(task) == "local|own|t|rust|local_upload" and sql("SELECT count(*) FROM tasks") == "1"
    print(f"PASS offline P1 used the registered final sha256={rendered['sha256']} size={len(server.media)}", flush=True)
    print("PASS ordinary hard-off, one atomic simulated receipt, no replay; only Cleanup pending, assets retained", flush=True)


def main():
    isolated_loopback()
    assert len(sys.argv) == 3
    binaries = [Path(arg).resolve(strict=True) for arg in sys.argv[1:]]
    with tempfile.TemporaryDirectory(prefix="vr-bili-native-", dir="/tmp") as tmp:
        root = Path(tmp)
        try:
            db = init(root)
            api = f.start(f.C, root, db)
            try:
                data = local_input(root, api[2])
            finally:
                f.stop(api)
            submit(binaries, db, root, *data[:2], *stages(root, db, data))
        finally:
            if f.created:
                subprocess.run(["docker", "rm", "-f", f.CONTAINER], stdout=subprocess.DEVNULL, check=True)


if __name__ == "__main__":
    main()
