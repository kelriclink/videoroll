#!/usr/bin/env python3
"""Exercise C local/remote ASS recovery after an actual settlement COMMIT rollback."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

# Only the shared differential fixture reads this variable; no Rust process runs.
os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY", "/bin/false")

import source_recovery_differential as f
from native_subtitle_snapshot_differential import hash_, setting, sql
from render_dispatch_differential import dispatch, job_state, seed
from render_local_differential import c_tick


def count_records(x):
    key = f.literal(x["prepared"])
    return json.loads(sql(f"SELECT jsonb_build_array((SELECT count(*) FROM assets WHERE storage_key={key}),"
                          f"(SELECT count(*) FROM subtitles WHERE storage_key={key}),"
                          f"(SELECT count(*) FROM storage_objects WHERE storage_key={key}),"
                          f"(SELECT count(*) FROM storage_object_refs WHERE storage_key={key}))::text"))


def test_case(root, env, raw, remote, matches):
    x = seed(root, env, raw)
    task, workflow, _ = x["ids"]
    job = x["render"]
    path = root / x["prepared"]
    tick = dispatch if remote else c_tick
    mode = "remote" if remote else "local"
    target = "awaiting" if remote else "succeeded"
    active_env = dict(env, VIDEOROLL_V2_REMOTE_RENDER="true") if remote else env
    # The deferred PostgreSQL trigger fires during COMMIT, after the files are
    # linked and synced. The entire settlement rolls back but C must retain the
    # file as it cannot generally distinguish a rollback from a lost COMMIT reply.
    sql("CREATE FUNCTION fail_render_subtitle_commit() RETURNS trigger LANGUAGE plpgsql AS $$ "
        "BEGIN RAISE EXCEPTION 'fixture rollback during render settlement COMMIT'; END $$; "
        "CREATE CONSTRAINT TRIGGER fail_render_subtitle_commit AFTER INSERT ON workflow_events "
        "DEFERRABLE INITIALLY DEFERRED FOR EACH ROW "
        f"WHEN (NEW.job_id='{job}'::uuid AND NEW.kind='job.{target}') "
        "EXECUTE FUNCTION fail_render_subtitle_commit()")
    try:
        tick(active_env, x, None)
        assert job_state(x)[:4] == ["running", 1, None, None], job_state(x)
        assert count_records(x) == [0, 0, 0, 0]
        assert sql(f"SELECT count(*) FROM render_executions WHERE job_id='{job}'") == "0"
        expected = path.read_bytes()
        assert expected.startswith(b"[Script Info]") and expected
    finally:
        sql("DROP TRIGGER fail_render_subtitle_commit ON workflow_events; DROP FUNCTION fail_render_subtitle_commit()")

    # Expire the lease without resetting attempts. Same-length corruption
    # proves the recovery validates SHA-256, not merely existence or length.
    sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 sec' WHERE id='{job}'")
    if not matches:
        path.write_bytes(b"!" + expected[1:])
    before = (path.stat().st_dev, path.stat().st_ino, path.stat().st_mtime_ns, path.read_bytes())
    if matches:
        tick(active_env, x)
        assert job_state(x)[:2] == [target, 2], job_state(x)
        assert count_records(x) == [1, 1, 1, 1]
        assert sql(f"SELECT sha256||':'||size_bytes FROM assets WHERE task_id='{task}' "
                   f"AND kind='subtitle_ass' AND storage_key={f.literal(x['prepared'])}") == f"{hash_(expected)}:{len(expected)}"
        if remote:
            assert sql(f"SELECT state FROM render_executions WHERE job_id='{job}'") == "queued"
        else:
            assert sql(f"SELECT current_stage FROM vr2_workflows WHERE id='{workflow}'") == "dubbing"
            assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{workflow}' AND stage='dubbing'") == "1"
    else:
        diagnostic = tick(active_env, x, None)
        assert "ASS requires reconciliation" in diagnostic, diagnostic
        status = job_state(x)
        assert status[:3] == ["unknown", 2, None] and status[4:] == [None, None], status
        assert sql(f"SELECT state||':'||current_stage FROM vr2_workflows WHERE id='{workflow}'") == "unknown:render"
        assert count_records(x) == [0, 0, 0, 0]
        assert sql(f"SELECT count(*) FROM render_executions WHERE job_id='{job}'") == "0"
        assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{job}' AND kind='job.failed_attempt'") == "0"
        details = sql(f"SELECT details::text FROM workflow_events WHERE job_id='{job}' "
                      "AND kind='render.subtitle_reconciliation_required'")
        assert json.loads(details) == {"stage": "render", "storage_key": x["prepared"],
                                       "reason": "content_or_identity_mismatch", "expected_sha256": hash_(expected),
                                       "expected_size_bytes": len(expected), "attempts": 2}, details
    assert (path.stat().st_dev, path.stat().st_ino, path.stat().st_mtime_ns, path.read_bytes()) == before
    state = job_state(x)
    tick(active_env, x, "idle")
    assert job_state(x) == state
    outcome = "matching ASS adopted in place" if matches else "mismatched ASS held for reconciliation without retry"
    print(f"PASS {mode}: post-install COMMIT rollback; {outcome}")


def run(root, db):
    assert int(sql("SHOW server_version_num")) // 10000 == 18
    env = f.env_for(root, db)
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False,
                                      "video_crf": 20, "video_preset": "veryfast"})
    setting("workflow.global_pause", {"paused": False})
    raw = root / "sample.mp4"
    f.sh("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=s=360x640:d=3",
         "-threads", "1", "-c:v", "mpeg4", str(raw))
    for remote in (False, True):
        for matches in (True, False):
            test_case(root, env, raw, remote, matches)


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-render-subtitle-window-") as work:
            run(Path(work), f.initialize())
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
