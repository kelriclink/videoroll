#!/usr/bin/env python3
"""Rust/C read API differential, isolated PG18 and randomly bound API ports."""
import collections
from datetime import datetime
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4

import source_recovery_differential as fixture


def request(port, path, authenticated=True, raw_response=False, method="GET", payload=None):
    headers = {"x-videoroll-v2-internal-token": fixture.TOKEN} if authenticated else {}
    if payload is not None:
        headers["Content-Type"] = "application/json"
    req = Request(f"http://127.0.0.1:{port}/api/v1{path}", headers=headers,
                  method=method, data=None if payload is None else json.dumps(payload).encode())
    try:
        response = urlopen(req, timeout=20)
    except HTTPError as error:
        response = error
    with response:
        raw = response.read()
        if raw_response:
            return response.status, response.headers.get("Content-Type"), raw
        try:
            data = json.loads(raw)
        except (ValueError, UnicodeError):
            data = raw.decode(errors="replace")
        return response.status, response.headers.get_content_type(), data


def normalize(value, field=None):
    if isinstance(value, dict):
        return {key: normalize(item, key) for key, item in value.items()}
    if isinstance(value, list):
        return [normalize(item) for item in value]
    if isinstance(value, str) and field in ("created_at", "updated_at", "started_at", "finished_at"):
        return datetime.fromisoformat(value)
    return value


def shape(value):
    if isinstance(value, dict):
        return {key: shape(item) for key, item in value.items()}
    if isinstance(value, list):
        return [shape(item) for item in value]
    return type(value)


def main():
    counts = collections.Counter()
    try:
        db = fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="videoroll-read-precision-") as tmp:
            directory = Path(tmp)
            instances = []
            try:
                for binary in (fixture.RUST, fixture.C):
                    instances.append(fixture.start(binary, directory, db))
                entry = fixture.seed(directory, hashlib.sha256(b"fixture").hexdigest(), 7, object_state="live")
                task, flow = entry["task"], entry["flow"]
                base = f"/tasks/{task}"
                missing = "/tasks/00000000-0000-0000-0000-000000000099"
                paths = ["/settings/api", "/settings/review", "/settings/storage", "/settings/youtube",
                         "/settings/publish/platforms", "/settings/dubbing/jobs/summary", "/operations/ai-usage",
                         "/operations/ai-usage/pricing", "/operations/alerts", "/render-management/enrollments",
                         "/render-management/executions", "/render-management/workers", "/tasks", "/videos/converted",
                         "/remote/auto/youtube"]
                paths += [base + suffix for suffix in ("", "/assets", "/dubbing_jobs", "/playout-assets",
                    "/publish_batches", "/publish_jobs", "/publish_meta", "/publish_meta/draft", "/publish_review",
                    "/subtitle_jobs", "/youtube_download_progress", "/youtube_meta")]
                paths += [missing, "/tasks/not-a-uuid"]

                def compare(path, *, authenticated=True, expected=None, exact_required=False):
                    rust, c = [request(instance[2], path, authenticated) for instance in instances]
                    if expected is not None:
                        assert rust[0] == c[0] == expected, (path, rust, c)
                    if exact_required:
                        assert rust == c and shape(rust[2]) == shape(c[2]), (path, rust, c)

                    assert rust[:2] == c[:2] and shape(rust[2]) == shape(c[2]), (path, rust, c)
                    if rust != c:
                        assert normalize(rust[2]) == normalize(c[2]), (path, rust, c)
                    category = "exact" if rust == c else "timestamp_format"
                    counts[category] += 1
                    print("PASS", category, path.replace(task, "{task_id}"), flush=True)
                    return rust[2]

                for path in paths:
                    compare(path, exact_required=path in ("/tasks", base, base + "/assets", base + "/youtube_download_progress"))

                # Download progress uses Chrono to_rfc3339, unlike serde Z.
                # Exercise native lifecycle states and historic operation
                # overrides while leaving the stored legacy JSON untouched.
                for state, expected_status, date, expected_date in (
                    ("pending", "queued", "2026-01-01T00:00:00Z", "2026-01-01T00:00:00+00:00"),
                    ("failed", "failed", "2026-01-01T08:00:00.120+08:00", "2026-01-01T00:00:00.120+00:00"),
                    ("succeeded", "completed", "2025-12-31T19:00:00.123450-05:00", "2026-01-01T00:00:00.123450+00:00"),
                ):
                    fixture.sql(f"UPDATE operation_inbox SET status='{state}',updated_at='{date}' WHERE id='{entry['job']}'")
                    current = compare(base + "/youtube_download_progress", expected=200, exact_required=True)
                    assert (current["status"], current["updated_at"]) == (expected_status, expected_date), current
                legacy_id = str(uuid4())
                legacy_path = f"/tasks/{legacy_id}/youtube_download_progress"
                legacy_key = f"youtube.download_progress.{legacy_id}"
                fixture.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,created_at)
                  VALUES('{legacy_id}','youtube','own','created','python','2025-01-01T00:00:00Z');
                  INSERT INTO app_settings(key,value_json)
                  VALUES('{legacy_key}','{{"updated_at":"legacy opaque value","progress":41}}')""")
                saved = fixture.sql(f"SELECT value_json::text FROM app_settings WHERE key='{legacy_key}'")
                assert compare(legacy_path, expected=200, exact_required=True)["updated_at"] == "legacy opaque value"
                fixture.sql(f"""INSERT INTO operation_inbox(id,operation_key,status,updated_at)
                  VALUES(gen_random_uuid(),'youtube-download:{legacy_id}','queued','2026-01-01T00:00:00Z')""")
                for state, expected_status, date, expected_date, lease in (
                    ("queued", "queued", "2026-01-01T00:00:00Z", "2026-01-01T00:00:00+00:00", "NULL"),
                    ("pending", "queued", "2026-01-01T08:00:00.120+08:00", "2026-01-01T00:00:00.120+00:00", "NULL"),
                    ("processing", "queued", "2025-12-31T19:00:00.123450-05:00", "2026-01-01T00:00:00.123450+00:00", "now()-interval '1 minute'"),
                    ("processing", "idle", "2026-01-01T00:00:00Z", "legacy opaque value", "now()+interval '5 minutes'"),
                    ("failed", "failed", "2026-01-01T00:00:00Z", "legacy opaque value", "NULL"),
                    ("completed", "completed", "2026-01-01T00:00:00Z", "legacy opaque value", "NULL"),
                ):
                    fixture.sql(f"UPDATE operation_inbox SET status='{state}',updated_at='{date}',lease_until={lease} WHERE operation_key='youtube-download:{legacy_id}'")
                    current = compare(legacy_path, expected=200, exact_required=True)
                    assert (current["status"], current["updated_at"]) == (expected_status, expected_date), current
                assert fixture.sql(f"SELECT value_json::text FROM app_settings WHERE key='{legacy_key}'") == saved

                # Explicit precision boundaries: whole seconds, millisecond and
                # microsecond precision, timezone offsets and chronological
                # ordering around the exact second. The database retains dates.
                second = str(uuid4())
                fixture.sql(f"""UPDATE tasks SET created_at='2026-01-01T00:00:00+00:00',
                  updated_at='2026-01-01T08:00:00.120+08:00' WHERE id='{task}';
                  UPDATE assets SET created_at='2026-01-01T08:00:00.123450+08:00' WHERE task_id='{task}';
                  INSERT INTO tasks(id,source_type,source_license,status,created_at,updated_at)
                  VALUES('{second}','local','own','created','2026-01-01T00:00:00.001Z','2026-01-01T00:00:00.001Z')""")
                listed = compare("/tasks?limit=2", expected=200, exact_required=True)
                assert [row["id"] for row in listed] == [second, task]
                row = compare(base, expected=200, exact_required=True)
                assert row["created_at"] == "2026-01-01T00:00:00Z"
                assert row["updated_at"] == "2026-01-01T00:00:00.120Z"
                assets = compare(base + "/assets", expected=200, exact_required=True)
                assert assets[0]["created_at"] == "2026-01-01T00:00:00.123450Z"

                # Localized missing-resource envelopes, with no global HTTP
                # reformatting or change to access-control behavior.
                missing_errors = (
                    (missing + "/youtube_meta", "task not found"),
                    (missing + "/youtube_download_progress", "task not found"),
                    ("/render-management/executions/00000000-0000-0000-0000-000000000099",
                     "render execution not found"),
                )
                for path, detail in missing_errors:
                    assert compare(path, expected=404) == {"detail": "resource not found: " + detail}
                    rust, c = [request(p[2], path, False) for p in instances]
                    assert rust[0] == c[0] == 401, (path, rust, c)
                    print("PASS missing-resource auth status", path)

                # Read-only task UUID extraction follows Rust accepted
                # canonical, simple, braced and URN spellings. The error
                # response is the exact Axum text, with authorization first.
                for suffix, status in (("", 200), ("/youtube_meta", 404), ("/youtube_download_progress", 200)):
                    canonical = compare(base + suffix, expected=status, exact_required=True)
                    for spelling in (task.upper(), task.replace("-", ""), "%7B" + task + "%7D",
                                     "URN:UUID:" + task.upper()):
                        assert compare("/tasks/" + spelling + suffix, expected=status, exact_required=True) == canonical
                    for malformed in ("not-a-uuid", "bad", "0"*31, "0"*33, "0"*36,
                                      "00000000-0000-0000-0000-00000000009g",
                                      "00000000-0000-0000-0000-00000000009",
                                      "00000000-0000-0000-00000000-00000099",
                                      "00000000-0000-0000-000000000000",
                                      "%7B00000000-0000-0000-0000-00000000009g%7D",
                                      "urn:uuid:00000000-0000-0000-0000-00000000009",
                                      "0"*50+"g", "bad%E4%B8%AD", "%6eot-a-uuid"):
                        path = "/tasks/" + malformed + suffix
                        rust, c = [request(p[2],path,raw_response=True) for p in instances]
                        assert rust == c, (path,rust,c)
                        assert rust[:2] == (400,"text/plain; charset=utf-8")
                        assert rust[2].startswith(b"Invalid URL: Cannot parse `id`")
                        counts["exact"] += 1
                        print("PASS exact raw UUID error",path,flush=True)
                    path = "/tasks/not-a-uuid" + suffix
                    rust,c = [request(p[2],path,False) for p in instances]
                    assert rust == c == (401,"application/json",{"detail":"not authorized"})
                # Render detail uses a different Path key but the same UUID parser.
                # Exercise real legacy execution and missing IDs, including
                # typed UTC dates with precise response equality.
                render_prefix = "/render-management/executions/"
                render_job, execution, render_worker = (str(uuid4()) for _ in range(3))
                fixture.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,version,protocol_version,
                    render_spec_versions,capabilities,resources,labels,status,enabled,draining,max_concurrency,active_jobs,last_seen_at)
                  VALUES('{render_worker}','precision-render-worker','Precision Render','linux','1',1,'[1]','{{}}','{{}}','{{}}','online',true,false,1,0,'2099-01-01T08:00:00.010+08:00');
                  INSERT INTO render_jobs(id,task_id,status)
                  VALUES('{render_job}','{task}','running');
                  INSERT INTO render_executions(id,render_job_id,worker_id,attempt,state,
                    transfer_mode,progress,render_spec,metrics,log_tail,started_at)
                  VALUES('{execution}','{render_job}','{render_worker}',1,'running','http',47,
                    '{{"schema_version":1}}','{{"fps":18.5}}','frame 47','2026-01-01T00:00:00.123450Z')""")
                for target,status in ((execution,200),("00000000-0000-0000-0000-000000000099",404)):
                    canonical_path=render_prefix+target
                    canonical=[request(p[2],canonical_path) for p in instances]
                    assert canonical[0][0] == canonical[1][0] == status, canonical
                    if status == 200:
                        assert canonical[0][2]["id"] == execution
                        assert canonical[0][2]["progress"] == 47
                    compare(canonical_path, expected=status, exact_required=True)
                    for spelling in (target.upper(),target.replace("-",""),"%7B"+target+"%7D",
                                     "URN:UUID:"+target.upper()):
                        path=render_prefix+spelling
                        assert [request(p[2],path) for p in instances] == canonical
                        compare(path,expected=status,exact_required=True)
                # Dates are typed Chrono fields; raw DB timestamps still
                # drive order, and opaque nested fields must stay untouched.
                second_worker, second_execution, second_job, active_invite, used_invite = (str(uuid4()) for _ in range(5))
                opaque_date = "2026-01-01T08:00:00.123450+08:00"
                fixture.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,last_seen_at,resources,labels)
                  VALUES('{second_worker}','precision-second-worker','Second','linux','2098-12-31T19:00:00.123450-05:00',
                    '{{"created_at":"{opaque_date}"}}','{{"last_seen_at":"{opaque_date}"}}');
                  INSERT INTO render_worker_enrollments(id,token_hash,label,status,expires_at,consumed_at,worker_id,created_at)
                  VALUES('{active_invite}',repeat('a',64),'active','active','2099-01-01T09:00:00+08:00',NULL,NULL,'2026-01-01T00:00:00.001Z'),
                    ('{used_invite}',repeat('b',64),'used','consumed','2099-01-01T00:00:00.010Z',
                     '2025-12-31T19:00:00.123450-05:00','{second_worker}','2026-01-01T00:00:00.001001Z');
                  INSERT INTO render_jobs(id,task_id,status) VALUES('{second_job}','{task}','succeeded');
                  INSERT INTO render_executions(id,render_job_id,worker_id,attempt,state,transfer_mode,progress,
                    render_spec,metrics,log_tail,started_at,finished_at,heartbeat_at,lease_until,created_at)
                  VALUES('{second_execution}','{second_job}','{second_worker}',1,'succeeded','http',100,
                    '{{"started_at":"{opaque_date}"}}','{{"finished_at":"{opaque_date}"}}','done',
                    '2025-12-31T19:00:00-05:00','2026-01-01T08:00:00.010+08:00',
                    '2026-01-01T00:00:00.123450Z','2026-01-01T08:00:00.123456+08:00','2099-01-01T00:00:00Z')""")
                workers = compare("/render-management/workers", expected=200, exact_required=True)
                assert [w["id"] for w in workers] == [second_worker, render_worker]
                assert workers[0]["last_seen_at"] == "2099-01-01T00:00:00.123450Z"
                assert workers[1]["last_seen_at"] == "2099-01-01T00:00:00.010Z"
                assert workers[0]["resources"]["created_at"] == workers[0]["labels"]["last_seen_at"] == opaque_date
                invites = compare("/render-management/enrollments", expected=200, exact_required=True)
                assert [i["id"] for i in invites] == [used_invite,active_invite]
                assert invites[0]["expires_at"] == "2099-01-01T00:00:00.010Z"
                assert invites[0]["consumed_at"] == "2026-01-01T00:00:00.123450Z"
                assert invites[0]["created_at"] == "2026-01-01T00:00:00.001001Z"
                assert invites[1]["consumed_at"] is None and invites[1]["worker_id"] is None
                assert invites[1]["expires_at"] == "2099-01-01T01:00:00Z"
                executions = compare(render_prefix[:-1], expected=200, exact_required=True)
                assert [e["id"] for e in executions] == [second_execution,execution]
                detail = compare(render_prefix+second_execution, expected=200, exact_required=True)
                assert detail == executions[0]
                assert detail["started_at"] == "2026-01-01T00:00:00Z"
                assert detail["finished_at"] == "2026-01-01T00:00:00.010Z"
                assert detail["heartbeat_at"] == "2026-01-01T00:00:00.123450Z"
                assert detail["lease_until"] == "2026-01-01T00:00:00.123456Z"
                assert detail["render_spec"]["started_at"] == detail["metrics"]["finished_at"] == opaque_date
                assert all(executions[1][k] is None for k in ("finished_at","heartbeat_at","lease_until"))
                assert compare(render_prefix[:-1]+"?limit=1", expected=200, exact_required=True) == [detail]
                for malformed in ("not-a-uuid", "bad", "0"*31, "0"*33, "0"*36,
                                  "00000000-0000-0000-0000-00000000009g",
                                  "00000000-0000-0000-0000-00000000009",
                                  "00000000-0000-0000-00000000-00000099",
                                  "00000000-0000-0000-000000000000",
                                  "%7B00000000-0000-0000-0000-00000000009g%7D",
                                  "urn:uuid:00000000-0000-0000-0000-00000000009",
                                  "0"*50+"g", "bad%E4%B8%AD", "%6eot-a-uuid"):
                    path=render_prefix+malformed
                    rust,c=[request(p[2],path,raw_response=True) for p in instances]
                    assert rust==c,(path,rust,c)
                    assert rust[:2]==(400,"text/plain; charset=utf-8")
                    assert rust[2].startswith(b"Invalid URL: Cannot parse `execution_id`")
                    counts["exact"] += 1
                    print("PASS exact raw render UUID error",path,flush=True)
                for target in ("not-a-uuid",execution,execution.replace("-","")):
                    rust,c=[request(p[2],render_prefix+target,False) for p in instances]
                    assert rust==c==(401,"application/json",{"detail":"not authorized"})

                # Nonempty real rows exercise actual implementation, not simply
                # an empty response from a handler.
                final = uuid4()
                cover = uuid4()
                fixture.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,size_bytes,created_at)
                  VALUES('{final}','{task}','video_final','v2/final/{task}/final.mp4',7,'2026-01-01T00:00:00.123456Z'),
                    ('{cover}','{task}','cover_image','v2/cover/{task}/cover.jpg',7,'2025-12-31T19:00:00.010-05:00')""")
                conversion = compare("/videos/converted", expected=200, exact_required=True)
                assert conversion[0]["final_asset"]["created_at"] == "2026-01-01T00:00:00.123456Z"
                assert conversion[0]["cover_asset"]["created_at"] == "2026-01-01T00:00:00.010Z"

                for stage, status in (("subtitle", "pending"), ("publish", "succeeded")):
                    job = uuid4()
                    fixture.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,
                      generation,status,result_json) VALUES('{job}','fixture:{job}','rust-v2','{flow}','{task}',
                      '{stage}',1,'{status}','{{}}')""")
                for path in ("/videos/converted", base + "/publish_jobs", base + "/subtitle_jobs"):
                    rows = compare(path + "?limit=1", expected=200)
                    assert len(rows) == 1
                    compare(path + "?limit=0", expected=200)
                # Native job and SAU intent timestamps are typed Chrono UTC;
                # the historic/mixed/subtitle branches are PostgreSQL JSON
                # Value projections and must keep their original +00:00 form.
                second_flow, newer_publish, native_dub = [str(uuid4()) for _ in range(3)]
                social, social_account, history, old_dub, old_sub = [str(uuid4()) for _ in range(5)]
                mix_task, mix_batch, mix_publish = [str(uuid4()) for _ in range(3)]
                fixture.sql(f"""
                  UPDATE operation_inbox SET created_at='2026-01-01T00:00:00Z',
                    updated_at='2026-01-01T08:00:00.120+08:00',
                    started_at='2026-01-01T00:00:00Z',finished_at='2026-01-01T00:00:00.123450Z'
                    WHERE task_id='{task}' AND stage='publish';
                  UPDATE operation_inbox SET created_at='2026-01-01T00:00:00.120Z',
                    updated_at='2026-01-01T00:00:00.123450Z'
                    WHERE task_id='{task}' AND stage='subtitle';
                  INSERT INTO vr2_workflows(id,task_id,state,generation,current_stage)
                    VALUES('{second_flow}','{task}','failed',2,'publish');
                  INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,
                    generation,status,result_json,created_at,updated_at)
                    VALUES('{newer_publish}','fixture:{newer_publish}','rust-v2','{second_flow}','{task}',
                    'publish',2,'pending','{{}}','2026-01-01T00:00:00.001Z','2026-01-01T00:00:00.001Z'),
                    ('{native_dub}','fixture:{native_dub}','rust-v2','{flow}','{task}',
                    'dubbing',1,'pending','{{}}','2026-01-01T00:00:00.001Z','2026-01-01T00:00:00.123450Z');
                  UPDATE operation_inbox SET request_json='{{"created_at":"keep-original-format"}}'
                    WHERE id='{native_dub}';
                  INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,stage,generation,
                    sau_platform,sau_account_id,sau_video_key,sau_fingerprint,status,
                    attempt_count,max_attempts,sau_dispatched_at,finished_at,created_at,updated_at)
                    VALUES('{social}','fixture:{social}','rust-v2','{task}','sau_publish',0,
                      'douyin','{social_account}','fixture.mp4','fixture','published',1,1,
                      '2025-12-31T19:00:00.010-05:00','2026-01-01T00:00:00.123456Z',
                      '2026-01-01T00:00:00Z','2026-01-01T00:00:00.120Z');
                  INSERT INTO publish_jobs(id,task_id,platform,state,created_at,updated_at)
                    VALUES('{history}','{task}','bilibili','published','2026-01-01T00:00:00.120Z','2026-01-01T00:00:00.123450Z');
                  INSERT INTO dubbing_jobs(id,task_id,status,output_json,created_at,updated_at)
                    VALUES('{old_dub}','{task}','succeeded','{{"video_key":"fixture.mp4"}}',
                      '2026-01-01T00:00:00.120Z','2026-01-01T00:00:00.123450Z');
                  INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,result_json)
                    VALUES(gen_random_uuid(),'fixture:history:{old_dub}','rust-historical-p2-render','{task}',
                      'completed','{{"historical_dubbing_id":"{old_dub}","video_key":"fixture.mp4"}}');
                  INSERT INTO subtitle_jobs(id,task_id,status,created_at,updated_at)
                    VALUES('{old_sub}','{task}','succeeded','2026-01-01T00:00:00.001Z','2026-01-01T00:00:00.123450Z');
                  INSERT INTO tasks(id,source_type,source_license,status)
                    VALUES('{mix_task}','local','own','created');
                  INSERT INTO publish_batches(id,task_id,state,request_json)
                    VALUES('{mix_batch}','{mix_task}','succeeded','{{"runtime":"rust-mixed-v1"}}');
                  INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,created_at,updated_at)
                    VALUES('{mix_publish}','{mix_task}','{mix_batch}','bilibili','failed',
                      '2026-01-01T00:00:00.120Z','2026-01-01T00:00:00.123450Z')
                """)
                pubs = compare(base + "/publish_jobs", expected=200, exact_required=True)
                assert len(pubs) == 4
                assert pubs[0]["id"] == newer_publish and pubs[0]["started_at"] is None
                assert pubs[1]["created_at"] == "2026-01-01T00:00:00Z"
                assert pubs[1]["finished_at"] == "2026-01-01T00:00:00.123450Z"
                assert pubs[2]["id"] == social and pubs[2]["started_at"] == "2026-01-01T00:00:00.010Z"
                assert pubs[2]["finished_at"] == "2026-01-01T00:00:00.123456Z"
                assert pubs[3]["id"] == history and pubs[3]["created_at"] == "2026-01-01T00:00:00.12+00:00"
                mix = compare(f"/tasks/{mix_task}/publish_jobs", expected=200, exact_required=True)
                assert mix[0]["created_at"] == "2026-01-01T00:00:00.12+00:00"
                dubs = compare(base + "/dubbing_jobs", expected=200, exact_required=True)
                assert len(dubs) == 2 and dubs[0]["id"] == native_dub
                assert dubs[0]["updated_at"] == "2026-01-01T00:00:00.123450Z"
                assert dubs[0]["request"]["created_at"] == "keep-original-format"
                assert dubs[1]["id"] == old_dub and dubs[1]["created_at"] == "2026-01-01T00:00:00.12+00:00"
                subs = compare(base + "/subtitle_jobs", expected=200, exact_required=True)
                assert len(subs) == 2 and all(row["updated_at"] == "2026-01-01T00:00:00.12345+00:00" for row in subs)
                for tail in ("/publish_jobs", "/subtitle_jobs"):
                    # compare error code; Rust's extractor/detail body differs.
                    rust, c = [request(p[2], missing + tail) for p in instances]
                    assert rust[0] == c[0] == 404
                    print("PASS missing task status", tail)
                for path in ("/videos/converted", base + "/publish_jobs", base + "/subtitle_jobs"):
                    rust, c = [request(p[2], path, False) for p in instances]
                    assert rust[0] == c[0] == 401
                    print("PASS auth status", path.replace(task, "{task_id}"))

                # C's list reconcile refresh uses a separate SELECT; prove
                # the typed serializer is applied after that mutation too.
                repair = str(uuid4())
                fixture.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,created_at)
                  VALUES('{repair}','local','own','rendered','rust','2026-01-02T00:00:00.001Z');
                  INSERT INTO publish_jobs(id,task_id,platform,state,external_id,response_json,finished_at,updated_at)
                  VALUES(gen_random_uuid(),'{repair}','bilibili','published','BV-fixture',
                    '{{"fixture":"keep"}}',now()-interval '2 hours',now()-interval '2 hours')""")
                assert fixture.sql(f"SELECT status FROM tasks WHERE id='{repair}'") == "rendered"
                response = request(instances[1][2], "/tasks?limit=500")
                assert response[0] == 200
                row = next(row for row in response[2] if row["id"] == repair)
                assert row["status"] == "PUBLISHED", row
                assert row["created_at"] == "2026-01-02T00:00:00.001Z"
                assert fixture.sql(f"SELECT status FROM tasks WHERE id='{repair}'") == "published"
                # Compare both runtimes on the now-reconciled DB state.
                compare("/tasks?limit=500", expected=200, exact_required=True)
                # All four single-ID asset/job list routes use Path<Uuid>
                # before optional Query extraction. Use populated actual rows.
                for suffix in ("/assets","/subtitle_jobs","/dubbing_jobs","/publish_jobs"):
                    canonical=compare(base+suffix,expected=200,exact_required=True)
                    assert canonical,(suffix,"expected populated fixture")
                    for value in (task.upper(),task.replace("-",""),"%7B"+task+"%7D","URN:UUID:"+task.upper()):
                        assert compare("/tasks/"+value+suffix,expected=200,exact_required=True)==canonical
                    if suffix != "/assets":
                        assert compare("/tasks/"+task.replace("-","")+suffix+"?limit=1",expected=200,exact_required=True) == compare(base+suffix+"?limit=1",expected=200,exact_required=True)
                    missing_id=missing.rsplit("/",1)[1]
                    for value in (missing_id,missing_id.replace("-",""),"%7B"+missing_id+"%7D","URN:UUID:"+missing_id):
                        assert compare("/tasks/"+value+suffix,expected=404,exact_required=True)=={"detail":"resource not found: task not found"}
                    bads = ("not-a-uuid","bad","0"*31,"0"*33,"0"*36,
                            "00000000-0000-0000-0000-00000000009g",
                            "00000000-0000-0000-0000-00000000009",
                            "00000000-0000-0000-00000000-00000099",
                            "00000000-0000-0000-000000000000",
                            "%7B00000000-0000-0000-0000-00000000009g%7D",
                            "urn:uuid:00000000-0000-0000-0000-00000000009",
                            "0"*50+"g","bad%E4%B8%AD","%6eot-a-uuid")
                    paths=["/tasks/"+value+suffix for value in bads]
                    if suffix!="/assets":
                        paths.append("/tasks/not-a-uuid"+suffix+"?limit=oops")
                    for path in paths:
                        rust,c=[request(p[2],path,raw_response=True) for p in instances]
                        assert rust==c,(path,rust,c)
                        assert rust[:2]==(400,"text/plain; charset=utf-8")
                        assert rust[2].startswith(b"Invalid URL: Cannot parse `id`")
                        counts["exact"]+=1
                    for value in ("not-a-uuid",task,task.replace("-","")):
                        rust,c=[request(p[2],"/tasks/"+value+suffix,False) for p in instances]
                        assert rust==c==(401,"application/json",{"detail":"not authorized"})
                    print("PASS task list exact UUID spelling, populated response, missing and raw errors",suffix,flush=True)

                # Read visible historical and native task ownership. Real
                # ready links, two batch receipts, canonical metadata storage
                # and checked review fingerprint; staging links stay hidden.
                old_task, new_task, old_asset, new_asset, old_link, excluded_link, old_batch, newer_batch, batch_job = (str(uuid4()) for _ in range(9))
                opaque_date = "2026-01-01T08:00:00.123450+08:00"
                meta = {"title":"precision metadata","tags":["测试"],"typeid":21,"custom_date":opaque_date}
                rules = {"enabled":True,"blocked_words":["bad"],"ai_rules":"rules"}
                fingerprint=hashlib.sha256(json.dumps({"revision":3,"meta":meta,"rules":rules,"subtitle":""},
                    ensure_ascii=False,sort_keys=True,separators=(",",":")).encode()).hexdigest()
                saved_review={"enabled":True,"checked":True,"ok":True,"reason":"fixture","matched_blocked_words":[],
                              "checked_at":opaque_date}
                meta_text=json.dumps(meta,ensure_ascii=False)
                source_meta=directory/"meta"/old_task/"publish_meta.json"
                source_meta.parent.mkdir(parents=True,exist_ok=True)
                source_meta.write_text(meta_text,encoding="utf-8")
                fixture.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
                  VALUES('{old_task}','local','own','downloaded','python'),('{new_task}','local','own','downloaded','rust');
                  INSERT INTO app_settings(key,value_json,version) VALUES('publish.review.settings','{json.dumps(rules)}'::jsonb,1)
                  ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json,version=app_settings.version+1;
                  UPDATE tasks SET publish_meta_json='{meta_text}'::jsonb,publish_meta_revision=1,
                    publish_meta_sha256='{hashlib.sha256(meta_text.encode()).hexdigest()}',publish_meta_updated_at=now()
                    WHERE id='{new_task}';
                  UPDATE tasks SET publish_review_fingerprint='{fingerprint}',publish_review_approved=true,
                    publish_review_result='{json.dumps(saved_review)}'::jsonb,publish_review_checked_at=now() WHERE id='{old_task}';
                  INSERT INTO assets(id,task_id,kind,storage_key,size_bytes)
                  VALUES('{old_asset}','{old_task}','video_final','v2/final/{old_task}/fixture.mp4',7),
                        ('{new_asset}','{new_task}','video_final','v2/final/{new_task}/fixture.mp4',9);
                  INSERT INTO playout_asset_links(id,task_id,asset_id,source_asset_id,ffplayout_channel_id,
                    relative_media_path,transfer_mode,status,runtime_engine,created_at,updated_at)
                  VALUES('{old_link}','{old_task}','{old_asset}','{old_asset}',1,'precision/{old_task}.mp4','copy','ready','python',
                    '2026-01-01T08:00:00.123450+08:00','2026-01-01T00:00:00.010Z'),
                    ('{excluded_link}','{old_task}',NULL,'{old_asset}',2,'precision/staging.mp4',NULL,'staging','rust-v2',
                    '2026-01-01T00:00:01Z','2026-01-01T00:00:01Z');
                  INSERT INTO publish_batches(id,task_id,state,expected_targets,outcomes_json,cleanup_enqueued_at,finished_at,created_at,updated_at)
                  VALUES('{old_batch}','{old_task}','succeeded','[]','{{"opaque":{{"created_at":"{opaque_date}"}}}}',
                    '2026-01-01T08:00:00.001+08:00',NULL,'2025-12-31T19:00:00-05:00','2026-01-01T00:00:00.123450Z'),
                    ('{newer_batch}','{old_task}','failed','[]','{{}}',NULL,'2026-01-01T00:00:00.123456Z',
                    '2026-01-01T00:00:00.001Z','2026-01-01T00:00:00Z');
                  INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,response_json,created_at,updated_at)
                  VALUES('{batch_job}','{old_task}','{old_batch}','bilibili','failed','{{"error":" failed ","code":12}}',
                    '2026-01-01T00:00:00Z','2026-01-01T00:00:00Z')""")
                # No read side-effect to metadata file, task rows, links, receipts.
                def state_snapshot():
                    return fixture.sql(f"""SELECT jsonb_build_object(
                      'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t WHERE id IN ('{old_task}','{new_task}')),
                      'links',(SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM playout_asset_links p WHERE task_id='{old_task}'),
                      'batches',(SELECT jsonb_agg(to_jsonb(b) ORDER BY id) FROM publish_batches b WHERE task_id='{old_task}'))::text""")
                snapshot_before=state_snapshot()
                for suffix in ("/playout-assets","/publish_batches","/publish_meta","/publish_review"):
                    old_path="/tasks/"+old_task+suffix
                    canonical=compare(old_path,expected=200,exact_required=True)
                    assert canonical
                    for value in (old_task.upper(),old_task.replace("-",""),"%7B"+old_task+"%7D","URN:UUID:"+old_task.upper()):
                        assert compare("/tasks/"+value+suffix,expected=200,exact_required=True)==canonical
                    new_path="/tasks/"+new_task+suffix
                    native=compare(new_path,expected=200,exact_required=True)
                    assert compare("/tasks/"+new_task.replace("-","")+suffix,expected=200,exact_required=True)==native
                    if suffix=="/playout-assets":
                        assert [item["id"] for item in canonical]==[old_link] and native==[]
                        # Original PG JSON values must remain in PG format.
                        assert canonical[0]["created_at"]=="2026-01-01T00:00:00.12345+00:00"
                    elif suffix=="/publish_batches":
                        assert [item["id"] for item in canonical]==[newer_batch,old_batch] and native==[]
                        assert canonical[0]["finished_at"]=="2026-01-01T00:00:00.123456Z"
                        assert canonical[0]["cleanup_enqueued_at"] is None
                        assert canonical[1]["cleanup_enqueued_at"]=="2026-01-01T00:00:00.001Z"
                        assert canonical[1]["created_at"]=="2026-01-01T00:00:00Z"
                        assert canonical[1]["updated_at"]=="2026-01-01T00:00:00.123450Z" and canonical[1]["finished_at"] is None
                        assert canonical[1]["outcomes"]["opaque"]["created_at"]==opaque_date
                        assert canonical[1]["outcomes"]["bilibili:default"]=={"state":"failed","detail":"failed (code=12)","job_id":batch_job}
                        assert compare("/tasks/"+old_task.replace("-","")+suffix+"?limit=1",expected=200,exact_required=True)==canonical[:1]
                        for limit in (0,101,-1):
                            assert compare(old_path+"?limit="+str(limit),expected=400,exact_required=True)=={"detail":"invalid input: limit must be between 1 and 100"}
                    elif suffix=="/publish_meta":
                        assert canonical==native==meta
                    else:
                        assert canonical==saved_review and not native["checked"]
                    missing_id=missing.rsplit("/",1)[1]
                    for value in (missing_id,missing_id.replace("-",""),"%7B"+missing_id+"%7D","URN:UUID:"+missing_id):
                        assert compare("/tasks/"+value+suffix,expected=404,exact_required=True)=={"detail":"resource not found: task not found"}
                    errors=("not-a-uuid","bad","0"*31,"0"*33,"0"*36,
                            "00000000-0000-0000-0000-00000000009g",
                            "00000000-0000-0000-0000-00000000009",
                            "00000000-0000-0000-00000000-00000099",
                            "00000000-0000-0000-000000000000",
                            "%7B00000000-0000-0000-0000-00000000009g%7D",
                            "urn:uuid:00000000-0000-0000-0000-00000000009","0"*50+"g","bad%E4%B8%AD","%6eot-a-uuid")
                    paths=["/tasks/"+value+suffix for value in errors]
                    if suffix=="/publish_batches":
                        paths.append("/tasks/not-a-uuid"+suffix+"?limit=oops")
                    key=b"task_id" if suffix=="/publish_batches" else b"id"
                    for path in paths:
                        rust,c=[request(p[2],path,raw_response=True) for p in instances]
                        assert rust==c and rust[:2]==(400,"text/plain; charset=utf-8"),(path,rust,c)
                        assert rust[2].startswith(b"Invalid URL: Cannot parse `"+key+b"`")
                        counts["exact"]+=1
                    for value in ("not-a-uuid",old_task,old_task.replace("-","")):
                        rust,c=[request(p[2],"/tasks/"+value+suffix,False) for p in instances]
                        assert rust==c==(401,"application/json",{"detail":"not authorized"})
                assert state_snapshot()==snapshot_before and source_meta.read_text(encoding="utf-8")==meta_text
                # Original file has precedence over DB fallback; stale fingerprints
                # never survive a changed metadata snapshot.
                source_meta.write_text(json.dumps(dict(meta,title="changed"),ensure_ascii=False),encoding="utf-8")
                assert not compare("/tasks/"+old_task.replace("-","")+"/publish_review",expected=200,exact_required=True)["checked"]
                source_meta.write_text("{broken",encoding="utf-8")
                assert compare("/tasks/"+old_task.replace("-","")+"/publish_meta",expected=400,exact_required=True)=={"detail":"invalid input: original publish metadata corrupt"}
                source_meta.write_text(meta_text,encoding="utf-8")
                print("PASS task playout/batch/meta/review UUID ownership, receipt/date, metadata/fingerprint and no mutation",flush=True)

                # Run native management on the same disposable database, with
                # the legacy services stopped. A real awaiting native render
                # uses updated_at as its derived heartbeat; opaque values stay literal.
                for instance in reversed(instances):
                    fixture.stop(instance)
                instances.clear()
                old_env = fixture.env_for
                try:
                    fixture.env_for = lambda root, db: dict(old_env(root,db),
                        VIDEOROLL_V2_RENDER_MANAGEMENT_NATIVE="true")
                    for binary in (fixture.RUST,fixture.C):
                        instances.append(fixture.start(binary,directory,db))
                finally:
                    fixture.env_for = old_env
                native_task,native_run,native_render_job,native_execution,native_worker,native_invite = (str(uuid4()) for _ in range(6))
                fixture.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,last_seen_at,runtime_engine)
                  VALUES('{native_worker}','native-precision-worker','Native Precision','linux','2099-01-01T08:00:00.000+08:00','rust-v2');
                  INSERT INTO render_worker_enrollments(id,token_hash,label,status,expires_at,created_at,runtime_engine)
                  VALUES('{native_invite}',repeat('c',64),'native','active','2099-01-01T01:00:00.001+01:00','2026-01-01T00:00:00.000Z','rust-v2');
                  INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{native_task}','local','own','subtitle_ready','rust');
                  INSERT INTO pipeline_runs(id,task_id,generation,engine,workflow_name,state,current_stage)
                  VALUES('{native_run}','{native_task}',1,'rust-v2','videoroll.rust.pipeline','running','render');
                  INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,workflow_id,stage,generation,status,external_ticket)
                  VALUES('{native_render_job}','native-precision:{native_render_job}','rust-v2','{native_task}','{native_run}','render',1,'awaiting','{native_execution}');
                  INSERT INTO render_executions(id,job_id,task_id,workflow_id,worker_id,runtime_engine,state,attempt,lease_until,started_at,
                    updated_at,heartbeat_at,created_at,metrics)
                  VALUES('{native_execution}','{native_render_job}','{native_task}','{native_run}','{native_worker}','rust-v2','running',1,
                    '2099-01-01T00:00:00.123450Z','2026-01-01T00:00:00.010Z','2026-01-01T08:00:00.123456+08:00',
                    '2026-01-01T00:00:00Z','2099-01-02T00:00:00Z','{{"heartbeat_at":"{opaque_date}"}}')""")
                native_workers = compare("/render-management/workers", expected=200, exact_required=True)
                assert [w["id"] for w in native_workers] == [native_worker]
                assert native_workers[0]["last_seen_at"] == "2099-01-01T00:00:00Z"
                native_enrollments = compare("/render-management/enrollments", expected=200, exact_required=True)
                assert native_enrollments[0]["id"] == native_invite and native_enrollments[0]["expires_at"] == "2099-01-01T00:00:00.001Z"
                native_detail = compare(render_prefix+native_execution, expected=200, exact_required=True)
                assert native_detail["heartbeat_at"] == "2026-01-01T00:00:00.123456Z"
                assert native_detail["metrics"]["heartbeat_at"] == opaque_date and native_detail["finished_at"] is None
                assert native_detail["lease_until"] == "2099-01-01T00:00:00.123450Z"
                assert compare(render_prefix[:-1], expected=200, exact_required=True)[0] == native_detail
                # Mutation responses sharing the same typed DTO projection:
                # repeated idempotent update/revoke on identical stored values.
                for path,method,payload in (
                    ("/render-management/workers/"+native_worker,"PATCH",{"draining":True}),
                    ("/render-management/enrollments/"+native_invite,"DELETE",None)):
                    rust,c=[request(p[2],path,method=method,payload=payload) for p in instances]
                    assert rust==c and rust[0]==200,(path,rust,c)
                    counts["exact"] += 1
                # Creation has independent random ID/token/clock on each runtime:
                # verify its typed timestamp against that runtime's exact DB projection.
                for p in instances:
                    status,_,created=request(p[2],"/render-management/enrollments",method="POST",
                                            payload={"label":"disposable precision","ttl_minutes":30})
                    assert status==200 and created["expires_at"].endswith("Z")
                    status,_,rows=request(p[2],"/render-management/enrollments")
                    item=next(row for row in rows if row["id"]==created["id"])
                    assert status==200 and created["expires_at"]==item["expires_at"]
                print("PASS native typed render dates; worker update, revoke and independent invitation creation",flush=True)
            finally:
                for instance in reversed(instances):
                    fixture.stop(instance)
        print("PASS read precision differential", dict(counts))
    finally:
        if fixture.created:
            subprocess.run(["docker", "rm", "-f", "-v", fixture.CONTAINER], check=True,
                           stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
