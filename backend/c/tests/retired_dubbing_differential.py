#!/usr/bin/env python3
"""Retired V1 YouDub confirm/rerun use Rust's exact 410 refusal, never mutate.

Original: rust/src/legacy_reliability_v1.rs::retired, merged into protected
core_router and API authorize middleware. The only extractor is
Path<(Uuid, Uuid)>; query/body are deliberately ignored. This regression
compares real Rust and C against a disposable, full-schema isolated PG18,
including before/after task, workflow, job, asset and setting state.
"""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4

import source_recovery_differential as f


DETAIL = "Legacy previews and sentence rewriting have been removed. Create a new native YouDub job."


def request(port, task, job, action, auth, data, query=""):
    headers = {"Content-Type": "application/json"}
    if auth:
        headers["x-videoroll-v2-internal-token"] = f.TOKEN
    url = f"http://127.0.0.1:{port}/api/v1/tasks/{task}/dubbing_jobs/{job}/{action}{query}"
    try:
        response = urlopen(Request(url, data=data, method="POST", headers=headers),
                           timeout=10)
    except HTTPError as error:
        response = error
    with response:
        content_type = response.headers.get("Content-Type")
        raw = response.read()
        return (response.status, content_type,
                json.loads(raw) if content_type == "application/json" else raw)


def check(ports, expected, *args):
    rust, c = [request(port, *args) for port in ports]
    assert rust == c == expected, (args, rust, c, expected)


def snapshot():
    # Database writes must not occur even when matching an existing task and
    # when the body attempts to activate legacy rewriting.
    return f.sql("""SELECT jsonb_build_object(
        'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
        'workflows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM vr2_workflows w),
        'operations',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o),
        'dubbing',(SELECT jsonb_agg(to_jsonb(d) ORDER BY id) FROM dubbing_jobs d),
        'outbox',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM outbox_events o),
        'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a),
        'settings',(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s)
    )::text""")


def main():
    try:
        db = f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-retired-dubbing-") as directory:
            root = Path(directory)
            instances = []
            try:
                for binary in (f.RUST, f.C):
                    instances.append(f.start(binary, root, db))
                ports = [x[2] for x in instances]
                seeded = f.seed(root, hashlib.sha256(b"fixture").hexdigest(), 7,
                                object_state="live")
                task = seeded["task"]
                job = str(uuid4())
                f.sql(f"INSERT INTO dubbing_jobs(id,task_id,status,progress,request_json) "
                      f"VALUES('{job}','{task}','failed',25,'{{\"legacy\":true}}'::jsonb)")
                before = snapshot()
                gone = (410, "application/json", {"detail": DETAIL})
                denied = (401, "application/json", {"detail": "not authorized"})
                for action in ("confirm", "rerun"):
                    for t, j in ((task, job), (str(uuid4()), str(uuid4())),
                                 (task.replace("-", ""), job),
                                 ("%7B" + task + "%7D", job),
                                 (task, "URN:UUID:" + job.upper())):
                        for data, query in ((b"", ""), (b'{"confirm":true}', "?regenerate=true"),
                                            (b"invalid-json", "?regenerate=invalid")):
                            check(ports, gone, t, j, action, True, data, query)
                    check(ports, denied, task, job, action, False, b"{}")
                    check(ports, denied, "not-a-uuid", job, action, False, b"{}")
                    invalid = (
                        ("task_id", "bad", "invalid length: found 3"),
                        ("task_id", "0" * 31, "invalid length: found 31"),
                        ("task_id", "0" * 33, "invalid length: found 33"),
                        ("task_id", "not-a-uuid", "invalid character: found `n` at 0"),
                        ("job_id", "oops", "invalid character: found `o` at 0"),
                        ("job_id", "00000000-0000-0000-0000-00000000009g",
                         "invalid character: found `g` at 35"),
                        ("job_id", "00000000-0000-0000-0000-00000000009",
                         "invalid group length in group 4: expected 12, found 11"),
                        ("job_id", "00000000-0000-0000-00000000-00000099",
                         "invalid group length in group 3: expected 4, found 8"),
                        ("job_id", "0000-0000", "invalid group count: expected 5, found 2"),
                    )
                    for field, value, reason in invalid:
                        body = f"Invalid URL: Cannot parse `{field}` with value `{value}`: UUID parsing failed: {reason}".encode()
                        check(ports, (400, "text/plain; charset=utf-8", body),
                              value if field == "task_id" else task,
                              value if field == "job_id" else job,
                              action, True, b"{}")
                assert snapshot() == before, "retired behaviour mutated database"
                print("PASS retired confirm/rerun 52 actual Rust/C cases and no database changes")
            finally:
                for instance in reversed(instances):
                    f.stop(instance)
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER],
                           check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
