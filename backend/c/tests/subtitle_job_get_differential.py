#!/usr/bin/env python3
"""Actual read-only subtitle job UUID path parity on private synthetic PG18."""
import pathlib
import subprocess
import tempfile
from uuid import uuid4

import source_recovery_differential as fixture
import subtitle_dictionary_differential as read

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


def seed():
    fixture.sql(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner)
        VALUES('{TASK}','youtube','https://example.invalid/fixture','authorized','created','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{FLOW}','{TASK}',1,'running','subtitle','{{}}');
        INSERT INTO subtitle_jobs(id,task_id,status,progress,logs_key,error_message,created_at,updated_at)
        VALUES('{LEGACY}','{TASK}','failed',37,'fixture/legacy-log','synthetic failure','{CREATED}','{UPDATED}');""")
    for i, (job, status, generation, error) in enumerate((
        (LEGACY, "succeeded", 1, "NULL"),
        (NATIVE, "succeeded", 2, "NULL"),
        (RUNNING, "running", 3, "'synthetic native error'"),
    )):
        fixture.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,workflow_id,
            task_id,stage,generation,status,last_error,created_at,updated_at)
            VALUES('{job}','fixture:{job}','rust-v2','{FLOW}','{TASK}','subtitle',
                   {generation},'{status}',{error},'{CREATED}','{UPDATED}');""")
    for i, kind in enumerate((*KINDS, "video_raw")):
        fixture.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,created_at)
            VALUES('{uuid4()}','{TASK}','{kind}','fixture/{kind}','2026-01-01T00:00:{i:02d}Z');""")


def fingerprint():
    return fixture.sql("""SELECT jsonb_build_object(
        'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
        'jobs',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM operation_inbox t),
        'legacy',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM subtitle_jobs t),
        'assets',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM assets t))::text""")


def dto(job, status, progress, logs=None, error=None):
    return 200, {"job_id":job, "task_id":TASK, "status":status, "progress":progress,
                 "artifacts":ARTIFACTS, "logs_key":logs, "error_message":error,
                 "created_at":CREATED, "updated_at":UPDATED}


def forms(job):
    # Ordinary literal segments only; no percent encodings, dot/slash aliases.
    return (job, job.upper(), job.replace("-", ""), "urn:uuid:" + job,
            "UrN:UuId:" + job.upper())


def main():
    instances = []
    try:
        db = fixture.initialize()
        seed()
        before = fingerprint()
        with tempfile.TemporaryDirectory(prefix="vr-subtitle-job-get-") as tmp:
            root = pathlib.Path(tmp)
            for binary in (fixture.RUST, fixture.C):
                instances.append(fixture.start(binary, root, db))
            for binary in (fixture.RUST, fixture.C):
                instances.append(read.service(binary, root, db))
            endpoints = [(i[2], p, h) for i,p,h in zip(instances,
                ("/api/v1", "/api/v1", "", ""), (read.API,read.API,read.HEADER,read.HEADER))]
            expected = (
                (LEGACY, dto(LEGACY,"failed",37,"fixture/legacy-log","synthetic failure")),
                (NATIVE, dto(NATIVE,"succeeded",100)),
                (RUNNING, dto(RUNNING,"running",0,error="synthetic native error")),
                (MISSING, (404, {"detail":"resource not found: subtitle job not found"})),
            )
            count = 0
            for job, want in expected:
                for form in forms(job):
                    actual = [read.call(port,p+"/subtitle/jobs/"+form,h) for port,p,h in endpoints]
                    assert all(a == want for a in actual), (form,want,actual)
                    count += 1
            for port,p,h in endpoints:
                assert read.call(port,p+"/subtitle/jobs/"+LEGACY,{})[0] == 401
            assert fingerprint() == before, "GET changed synthetic DB rows"
            print(f"PASS {count} actual Rust/C dual-entry subtitle job GET forms/DTO; legacy precedence, whitelist, missing, auth, unchanged rows")
    finally:
        for inst in reversed(instances):
            fixture.stop(inst)
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)


if __name__ == "__main__":
    main()
