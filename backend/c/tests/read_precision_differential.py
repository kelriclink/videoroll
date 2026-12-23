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


def request(port, path, authenticated=True, raw_response=False):
    headers = {"x-videoroll-v2-internal-token": fixture.TOKEN} if authenticated else {}
    req = Request(f"http://127.0.0.1:{port}/api/v1{path}", headers=headers)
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
                # Exercise real legacy execution and missing IDs. Timestamp format
                # of the populated render DTO is independently compared by instant.
                render_prefix = "/render-management/executions/"
                render_job, execution, render_worker = (str(uuid4()) for _ in range(3))
                fixture.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,version,protocol_version,
                    render_spec_versions,capabilities,resources,labels,status,enabled,draining,max_concurrency,active_jobs,last_seen_at)
                  VALUES('{render_worker}','precision-render-worker','Precision Render','linux','1',1,'[1]','{{}}','{{}}','{{}}','online',true,false,1,0,now());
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
                    compare(canonical_path, expected=status, exact_required=status == 404)
                    for spelling in (target.upper(),target.replace("-",""),"%7B"+target+"%7D",
                                     "URN:UUID:"+target.upper()):
                        path=render_prefix+spelling
                        assert [request(p[2],path) for p in instances] == canonical
                        compare(path,expected=status,exact_required=status == 404)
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
