#!/usr/bin/env python3
"""Actual read-only subtitle job UUID path parity on private synthetic PG18."""
from uuid import uuid4

from knowledge_canonical_get_differential import API_HEADER, SERVICE_HEADER
from paired_read_fixture import JSON, paired_readers, request, same, snapshot

TABLES = ("tasks", "subtitle_jobs", "assets", "vr2_workflows", "vr2_jobs",
          "operation_inbox", "vr2_events", "outbox_events")
TASK = str(uuid4())
FLOW = str(uuid4())
LEGACY = "abcdef01-1111-4111-8111-000000000001"
NATIVE = "abcdef01-2222-4222-8222-000000000002"
RUNNING = "abcdef01-2222-4222-8222-000000000003"
MISSING = "abcdef01-3333-4333-8333-000000000004"
CREATED = '2026-01-02T03:04:05Z'
UPDATED = '2026-01-02T03:04:06.123Z'
KINDS = ("audio_wav", "segments_json", "subtitle_srt", "subtitle_ass", "video_final", "log")
ARTIFACTS = [{"kind": kind, "key": f"fixture/{kind}"} for kind in KINDS]


def seed(fixture):
    fixture.sql(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner)
        VALUES('{TASK}','youtube','https://example.invalid/fixture','authorized','created','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{FLOW}','{TASK}',1,'running','subtitle','{{}}');
        INSERT INTO subtitle_jobs(id,task_id,status,progress,logs_key,error_message,created_at,updated_at)
        VALUES('{LEGACY}','{TASK}','failed',37,'fixture/legacy-log','synthetic failure','{CREATED}','{UPDATED}');""")
    for job, status, generation, error in (
        (LEGACY, "succeeded", 1, "NULL"),
        (NATIVE, "succeeded", 2, "NULL"),
        (RUNNING, "running", 3, "'synthetic native error'"),
    ):
        fixture.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,
            task_id,stage,generation,status,last_error,created_at,updated_at)
            VALUES('{job}','fixture:{job}','rust-v2','{FLOW}','{TASK}','subtitle',
                   {generation},'{status}',{error},'{CREATED}','{UPDATED}');""")
    for i, kind in enumerate((*KINDS, "video_raw")):
        fixture.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,created_at)
            VALUES('{uuid4()}','{TASK}','{kind}','fixture/{kind}','2026-01-01T00:00:{i:02d}Z');""")


def dto(job, status, progress, logs=None, error=None):
    return 200, {"job_id":job, "task_id":TASK, "status":status, "progress":progress,
                 "artifacts":ARTIFACTS, "logs_key":logs, "error_message":error,
                 "created_at":CREATED, "updated_at":UPDATED}


def forms(job):
    # Ordinary literal segments only; no percent encodings, dot/slash aliases.
    return (job, job.upper(), "{" + job + "}", job.replace("-", ""), "urn:uuid:" + job,
            "UrN:UuId:" + job.upper())


def verify(ports, prefix, headers):
    count = 0

    def pair(path, status, media=JSON, auth=headers):
        nonlocal count
        a, b = [request(p, prefix + path, auth, "GET") for p in ports]
        assert same(a, b) and a[:2] == (status, media), (prefix, path, a, b)
        count += 1
        return a[2]

    expected = (
        (LEGACY, dto(LEGACY,"failed",37,"fixture/legacy-log","synthetic failure")),
        (NATIVE, dto(NATIVE,"succeeded",100)),
        (RUNNING, dto(RUNNING,"running",0,error="synthetic native error")),
        (MISSING, (404, {"detail":"resource not found: subtitle job not found"})),
    )
    for job, (status, body) in expected:
        for form in forms(job):
            actual = pair("/subtitle/jobs/" + form, status)
            assert actual == body, (form, body, actual)

    # Job detail prefers a legacy ID collision; quality selects the latest
    # native receipt at equal timestamps. Context only consults legacy jobs.
    for task in forms(TASK):
        base = "/subtitle/tasks/" + task
        assert pair(base + "/quality", 200) == {
            "available": False, "job_id": RUNNING, "report": None,
        }
        assert pair(base + "/translation-context", 200) == {
            "available": False, "job_id": LEGACY, "summary": "", "affected_indices": [],
            "memory": {"version": 1, "topic": "", "style_notes": "", "characters": [],
                       "terminology": [], "ambiguities": []},
        }
    for suffix in ("/quality", "/translation-context"):
        assert pair("/subtitle/tasks/" + MISSING + suffix, 404) == {
            "detail": "resource not found: task not found",
        }

    for template, key in (("/subtitle/jobs/{}", "job_id"),
                          ("/subtitle/tasks/{}/quality", "task_id"),
                          ("/subtitle/tasks/{}/translation-context", "task_id")):
        for bad in ("invalid", "abc", "ab-cd", "abcd" + LEGACY[8:], "a" * 46):
            path = template.format(bad)
            if prefix and key == "task_id":
                assert pair(path, 404) == {"detail": "subtitle browser operation not found"}
            else:
                body = pair(path, 400, "text/plain; charset=utf-8")
                assert body.startswith(f"Invalid URL: Cannot parse `{key}`".encode())
        for value in (LEGACY if key == "job_id" else TASK, "invalid"):
            pair(template.format(value), 401, auth={})
            pair(template.format(value), 401 if prefix else 403, auth={next(iter(headers)): "wrong"})
    print(f"PASS {prefix or 'service'}: {count} job, quality and translation-context GET pairs")


def main():
    with paired_readers("subtitle-service", TABLES, seed) as (f, api, service, _, _args):
        before = snapshot(f, TABLES)
        for ports, prefix, headers in ((api, "/api/v1", {API_HEADER: f.token}),
                                       (service, "", {SERVICE_HEADER: f.hmac})):
            verify(ports, prefix, headers)
            assert before == snapshot(f, TABLES), "GET changed synthetic DB rows"


if __name__ == "__main__":
    main()
