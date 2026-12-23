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


def request(port, path, authenticated=True):
    headers = {"x-videoroll-v2-internal-token": fixture.TOKEN} if authenticated else {}
    req = Request(f"http://127.0.0.1:{port}/api/v1{path}", headers=headers)
    try:
        response = urlopen(req, timeout=20)
    except HTTPError as error:
        response = error
    with response:
        raw = response.read()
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

                def compare(path, *, authenticated=True, expected=None):
                    rust, c = [request(instance[2], path, authenticated) for instance in instances]
                    if expected is not None:
                        assert rust[0] == c[0] == expected, (path, rust, c)
                    if path == "/tasks/not-a-uuid":
                        assert rust[0] == c[0] == 400 and rust[1] == "text/plain" and c[1] == "application/json"
                        assert c[2] == {"detail": "invalid UUID"}
                        category = "known_uuid_error"
                    else:
                        assert rust[:2] == c[:2] and shape(rust[2]) == shape(c[2]) and normalize(rust[2]) == normalize(c[2]), (path, rust, c)
                        category = "exact" if rust == c else "timestamp_format"
                    counts[category] += 1
                    print("PASS", category, path.replace(task, "{task_id}"), flush=True)
                    return rust[2]

                for path in paths:
                    compare(path)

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

                for path in ("/tasks/not-a-uuid/youtube_meta",
                             "/tasks/not-a-uuid/youtube_download_progress",
                             "/render-management/executions/not-a-uuid"):
                    rust, c = [request(p[2], path) for p in instances]
                    assert rust[0] == c[0] == 400, (path, rust, c)
                    assert rust[1] == "text/plain" and c[1] == "application/json"
                    assert c[2] == {"detail": "invalid UUID"}
                    print("PASS known invalid-UUID media/detail-format difference", path)

                # Nonempty real rows exercise actual implementation, not simply
                # an empty response from a handler.
                final = uuid4()
                fixture.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,size_bytes)
                  VALUES('{final}','{task}','video_final','v2/final/{task}/final.mp4',7)""")
                for stage, status in (("subtitle", "pending"), ("publish", "succeeded")):
                    job = uuid4()
                    fixture.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,task_id,stage,
                      generation,status,result_json) VALUES('{job}','fixture:{job}','rust-v2','{flow}','{task}',
                      '{stage}',1,'{status}','{{}}')""")
                for path in ("/videos/converted", base + "/publish_jobs", base + "/subtitle_jobs"):
                    rows = compare(path + "?limit=1", expected=200)
                    assert len(rows) == 1
                    compare(path + "?limit=0", expected=200)
                for tail in ("/publish_jobs", "/subtitle_jobs"):
                    # compare error code; Rust's extractor/detail body differs.
                    rust, c = [request(p[2], missing + tail) for p in instances]
                    assert rust[0] == c[0] == 404
                    print("PASS missing task status", tail)
                for path in ("/videos/converted", base + "/publish_jobs", base + "/subtitle_jobs"):
                    rust, c = [request(p[2], path, False) for p in instances]
                    assert rust[0] == c[0] == 401
                    print("PASS auth status", path.replace(task, "{task_id}"))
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
