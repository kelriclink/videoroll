#!/usr/bin/env python3
"""A task-local subtitle admission error must not block the resident worker."""
import os
import subprocess
import tempfile
from pathlib import Path

os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/nonexistent/no-rust-worker")
from native_media_pipeline import resident, wait
from native_subtitle_lease_differential import setting, sql
import source_recovery_differential as f
from subtitle_external_tick import fixture, job


def run(root, db):
    env = dict(f.env_for(root, db), SUBTITLE_EXTERNAL_WHISPER_API_KEY="test-whisper-key")
    # Silent video exercises the real subtitle path without an ASR network call.
    raw = root / "silent.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:d=1",
                    "-c:v", "libx264", "-threads", "1", str(raw)], check=True, timeout=15)
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False})
    setting("subtitle.asr", {"default_engine": "external-whisper", "default_model": "large-v3",
                             "external_whisper": {"base_url": "http://127.0.0.1:1/v1"}})
    bad = fixture(root, raw, config={"render": {"burn_in": "not-a-boolean"}})
    good = [fixture(root, raw) for _ in range(2)]
    sql(f"UPDATE tasks SET priority=900 WHERE id='{bad[0]}'")
    setting("workflow.global_pause", {"paused": False})
    with resident(root, env, "subtitle-worker"):
        try:
            wait(lambda: all(job(ids)[0] == "succeeded" for ids in good), seconds=13)
        except AssertionError as exc:
            exc.add_note(f"queue (bad, then good): {[job(ids) for ids in [bad, *good]]!r}")
            raise
    assert all(job(ids)[:2] == ["succeeded", 1] for ids in good)
    assert job(bad) == ["pending", 0, None, "invalid render profile field burn_in"], job(bad)
    assert sql(f"SELECT available_at>now() AND lease_token IS NULL AND lease_until IS NULL "
               f"FROM vr2_jobs WHERE id='{bad[2]}'") == "t"
    assert sql(f"SELECT string_agg(kind, ',' ORDER BY kind) FROM workflow_events "
               f"WHERE job_id='{bad[2]}'") == "job.configuration_deferred"
    assert sql(f"SELECT details->>'reason' FROM workflow_events WHERE job_id='{bad[2]}'") == job(bad)[3]
    assert "iteration failed" not in (root / "subtitle-worker.log").read_text()
    print("PASS invalid high-priority render override deferred without a claim; two later subtitle jobs succeeded", flush=True)

    # Force a retry to exercise an expired lease and a task-owned font-scale
    # error. A DB failure writing the audit must roll back the whole deferral.
    token = sql("SELECT gen_random_uuid()")
    sql(f"UPDATE vr2_workflows SET configuration=(configuration-'render') || "
        f"'{{\"render\":{{\"primary_font_scale_percent\":999}}}}' WHERE id='{bad[1]}';"
        f"UPDATE vr2_jobs SET state='running',attempts=1,lease_token='{token}',"
        f" lease_until=now()-interval '1 minute' WHERE id='{bad[2]}';"
        f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key,lease_owner,lease_until,logs_key,request_json) "
        f"SELECT id,task_id,'running',operation_key,lease_token::text,lease_until,"
        f" 'log/{bad[0]}/subtitle_{bad[2]}.log',"
        f" jsonb_build_object('input',jsonb_build_object('key','raw/{bad[0]}/original.mp4'))"
        f" FROM vr2_jobs WHERE id='{bad[2]}'")
    later = fixture(root, raw)
    sql(f"ALTER TABLE workflow_events ADD CONSTRAINT reject_config_deferral CHECK "
        f"(job_id<>'{bad[2]}' OR kind<>'job.configuration_deferred') NOT VALID")
    with resident(root, env, "subtitle-worker", "-db-fault"):
        wait(lambda: "iteration failed" in (root / "subtitle-worker-db-fault.log").read_text(), seconds=8)
        assert job(bad) == ["running", 1, None, "invalid render profile field burn_in"], job(bad)
        assert sql(f"SELECT lease_token FROM vr2_jobs WHERE id='{bad[2]}'") == token
        assert sql(f"SELECT status FROM subtitle_jobs WHERE id='{bad[2]}'") == "running"
        assert job(later)[:2] == ["pending", 0]
        sql("ALTER TABLE workflow_events DROP CONSTRAINT reject_config_deferral")
        wait(lambda: job(later)[0] == "succeeded", seconds=13)
    assert job(bad) == ["pending", 1, None, "subtitle font scales must be 25..300"], job(bad)
    assert sql(f"SELECT available_at>now() AND lease_token IS NULL AND lease_until IS NULL "
               f"FROM vr2_jobs WHERE id='{bad[2]}'") == "t"
    assert sql(f"SELECT status='queued' AND lease_owner IS NULL AND lease_until IS NULL "
               f"FROM subtitle_jobs WHERE id='{bad[2]}'") == "t"
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{bad[2]}' "
               f"AND kind='job.configuration_deferred'") == "2"
    print("PASS DB fault rolls back the deferral and reconnects; expired lease is deferred on retry without another attempt", flush=True)

    sql(f"UPDATE vr2_workflows SET configuration=configuration-'render' WHERE id='{bad[1]}';"
        f"UPDATE vr2_jobs SET available_at=now() WHERE id='{bad[2]}'")
    with resident(root, env, "subtitle-worker", "-retry"):
        wait(lambda: job(bad)[0] == "succeeded", seconds=13)
    state, attempts, _, last_error = job(bad)
    assert (state, attempts, last_error) == ("succeeded", 2, None)
    print("PASS corrected job can be retried and clears last_error on success", flush=True)

    shared = fixture(root, raw)
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "primary_font_scale_percent": 999})
    result = subprocess.run([str(f.C), "subtitle-tick", *shared[:2]], env=env,
                            text=True, capture_output=True, timeout=15)
    assert result.returncode != 0 and "subtitle font scales must be 25..300" in result.stderr, result
    assert job(shared) == ["pending", 0, None, None], job(shared)
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{shared[2]}'") == "0"
    print("PASS invalid shared font scale is not classified as a task deferral", flush=True)


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-subtitle-queue-") as tmp:
            db = f.initialize()
            print(f"PostgreSQL server_version_num={sql('SHOW server_version_num')}", flush=True)
            run(Path(tmp), db)
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
