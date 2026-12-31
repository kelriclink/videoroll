#!/usr/bin/env python3
"""Exercise the offline C historical task cutover on a private PG18 container."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time

from knowledge_canonical_get_differential import Fixture, PATH, ROOT, namespace_check
from task_ownership_audit_differential import snapshot, uid


def verify(f, binary, storage, rust):
    env = dict(f.env, DATABASE_URL=f.db, VIDEOROLL_V2_STORAGE_ROOT=str(storage),
               VIDEOROLL_V2_INTERNAL_TOKEN=f.token, VIDEOROLL_V2_C_TASK_OWNERSHIP_ADOPT="true", VIDEOROLL_V2_STANDALONE="true",
               VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true")

    def run(*args, failure=None, **override):
        result = subprocess.run([binary, "task-ownership-" + args[0], *args[1:]],
                                env=dict(env, **override), capture_output=True, text=True, timeout=12)
        if failure is not None:
            assert result.returncode and not result.stdout and failure in result.stderr, (args, result)
            return result
        assert result.returncode == 0, (args, result)
        return json.loads(result.stdout)

    def adopt(i, *args, **kwargs):
        return run("adopt", "--task", uid(i), "--quiesced", *args, **kwargs)

    def task(i, status, license_="own", owner="python"):
        f.sql(f"INSERT INTO tasks(id,source_type,source_license,source_url,status,runtime_owner) VALUES "
              f"('{uid(i)}','youtube','{license_}','https://www.youtube.com/watch?v=fixture0000','{status}','{owner}')")

    def workflow(i, run_id):
        f.sql(f"INSERT INTO pipeline_runs(id,task_id,engine,workflow_name,state,external_run_id) VALUES "
              f"('{uid(run_id)}','{uid(i)}','hatchet','fixture','running','external-{run_id}')")

    def asset(i, a, kind, data, checksum=None):
        key = f"legacy-{a}"
        (storage / key).write_bytes(data)
        sha = checksum if checksum is not None else hashlib.sha256(data).hexdigest()
        f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES "
              f"('{uid(a)}','{uid(i)}','{kind}','{key}','{sha}',{len(data)})")

    def apply(token, **kwargs):
        return run("bulk", "--limit=8", "--apply", "--quiesced", "--plan-token", token, **kwargs)

    assert 180000 <= int(f.sql("SHOW server_version_num")) < 190000
    for i, status in enumerate(["failed", "canceled", "published", "failed", "created", "ready_for_review",
                                "published", "failed", "downloaded", "subtitle_ready", "downloaded", "created",
                                "created", "downloaded", "failed"], 1):
        task(i, status, "unknown" if i == 13 else "own", "rust" if i == 15 else "python")
    workflow(4, 104)
    workflow(14, 114)
    f.sql(f"""
        INSERT INTO publish_jobs(id,task_id,platform,state,bvid) VALUES
            ('{uid(103)}','{uid(3)}','bilibili','published','BV-fixture');
        INSERT INTO operation_inbox(id,operation_key,request_json) VALUES
            ('{uid(105)}','youtube-download:{uid(5)}',jsonb_build_object('task_id','{uid(5)}'));
        INSERT INTO outbox_events(id,aggregate_type,aggregate_id,event_type,task_name,args_json,operation_key)
            VALUES ('{uid(108)}','task','{uid(8)}','fixture','fixture','{{}}','fixture-outbox');
        INSERT INTO render_jobs(id,task_id,status,lease_owner) VALUES ('{uid(119)}','{uid(14)}','completed','fixture');
        INSERT INTO subtitle_jobs(id,task_id,status,lease_owner) VALUES ('{uid(120)}','{uid(14)}','completed','fixture');
    """)
    initial = snapshot(f)
    audit = run("audit", "--limit=8")
    plan = run("bulk", "--limit", "8")
    if rust:
        reference = subprocess.run([rust, "task-ownership-bulk", "--limit", "8"], env=env,
                                   capture_output=True, text=True, check=True, timeout=20)
        assert json.loads(reference.stdout[reference.stdout.index("{"):]) == plan
    assert snapshot(f) == initial
    assert audit["python_owned_total"] == plan["python_owned_total"] == 14
    assert audit["next_after"] == plan["next_after"] == uid(8)
    assert run("bulk", "--after", uid(8), "--limit", "6")["next_after"] is None
    assert plan["counts"] == {"safe_terminal": 3, "requires_reconciliation": 4, "manual_review": 1}, plan
    for audited, planned in zip(audit["items"], plan["items"], strict=True):
        assert audited["task_id"] == planned["task_id"]
        assert planned["blockers"][:len(audited["blockers"])] == audited["blockers"]
    assert audit["items"][4]["resume_candidate"] == "download"
    assert "pending_download_requires_explicit_resume" in plan["items"][4]["blockers"]
    assert plan["items"][6]["blockers"] == ["published_without_confirmed_receipt"]
    assert plan["items"][7]["blockers"] == ["outbox_unsettled"]
    page = {k: plan[k] for k in ("after", "items", "limit", "next_after")}
    assert hashlib.sha256(json.dumps(page, sort_keys=True, separators=(",", ":")).encode()).hexdigest() == plan["plan_token"]
    run("bulk", "--limit=501", failure="Usage")
    run("bulk", "--apply", "--quiesced", failure="Usage")
    run("adopt", "--task", uid(1), failure="Usage")
    adopt(1, failure="writes require", VIDEOROLL_V2_C_TASK_OWNERSHIP_ADOPT="")
    adopt(1, failure="writes require", VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="false")
    apply(plan["plan_token"], failure="complete verified migrations")
    f.sql("CREATE TABLE _sqlx_migrations(version bigint PRIMARY KEY, success boolean, checksum bytea)")
    rows = [(p.name.split("_")[0], hashlib.sha384(p.read_bytes()).hexdigest())
            for p in sorted((ROOT / "rust/migrations").glob("*.sql"))]
    f.sql("INSERT INTO _sqlx_migrations VALUES " + ",".join(f"({v},true,decode('{h}','hex'))" for v, h in rows))
    version, checksum = rows[0]
    f.sql(f"UPDATE _sqlx_migrations SET checksum=decode('00','hex') WHERE version={version}")
    apply(plan["plan_token"], failure="complete verified migrations")
    f.sql(f"UPDATE _sqlx_migrations SET checksum=decode('{checksum}','hex') WHERE version={version}")
    apply(plan["plan_token"], failure="standalone configuration", VIDEOROLL_V2_STANDALONE="false")
    with subprocess.Popen(f.docker("exec", "-i", f.container, "psql", "-U", "postgres", "-Atq",
                                   "-v", "ON_ERROR_STOP=1"), env=f.env, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as holder:
        try:
            holder.stdin.write("BEGIN; LOCK assets IN ROW EXCLUSIVE MODE; SELECT 'locked';\n")
            holder.stdin.flush()
            assert select.select([holder.stdout], [], [], 5)[0] and holder.stdout.readline().strip() == "locked"
            start = time.monotonic()
            adopt(1, failure="NOWAIT")
            apply(plan["plan_token"], failure="NOWAIT")
            assert time.monotonic() - start < 2
        finally:
            holder.stdin.close()
            holder.wait(timeout=5)
    assert snapshot(f) == initial
    f.sql(f"UPDATE tasks SET updated_at=updated_at+interval '1 millisecond' WHERE id='{uid(1)}'")
    apply(plan["plan_token"], failure="plan changed")
    plan = run("bulk", "--limit=8")
    before = snapshot(f)
    f.sql(f"""CREATE FUNCTION reject_test_receipt() RETURNS trigger LANGUAGE plpgsql AS $$
         BEGIN IF NEW.task_id='{uid(2)}' AND NEW.runtime_engine='rust-task-cutover' THEN
         RAISE EXCEPTION 'test receipt refusal'; END IF; RETURN NEW; END $$;
         CREATE TRIGGER reject_test_receipt BEFORE INSERT ON operation_inbox FOR EACH ROW
         EXECUTE FUNCTION reject_test_receipt();""")
    apply(plan["plan_token"], failure="did not produce")
    assert snapshot(f) == before
    f.sql("DROP TRIGGER reject_test_receipt ON operation_inbox; DROP FUNCTION reject_test_receipt()")
    applied = apply(plan["plan_token"])
    assert applied["adopted_task_ids"] == [uid(1), uid(2), uid(3)] and applied["python_owned_remaining"] == 11
    apply(plan["plan_token"], failure="plan changed")
    assert adopt(1)["workflow_id"] is None
    assert adopt(1, "--resume") == adopt(1)
    adopt(4, failure="active_workflow")
    adopt(5, failure="must be explicitly resumed")
    download = adopt(5, "--resume")
    assert download["retired_unattempted_downloads"] == 1 and download["resumed_stage"] == "download"
    assert adopt(5) == download
    assert adopt(6)["workflow_id"] is None
    adopt(8, failure="outbox_unsettled")
    adopt(13, "--resume", failure="license or checkpoint")
    adopt(14, "--stopped-run", uid(114), failure="subtitle_job_unsettled, render_job_unsettled")
    assert f.sql(f"SELECT state FROM pipeline_runs WHERE id='{uid(114)}'") == "running"
    adopt(15, failure="did not produce")
    adopt(4, "--stopped-run", uid(114), failure="must exactly match")
    stopped = adopt(4, "--stopped-run", uid(104), "--stopped-run", uid(104))
    assert stopped["retired_hatchet_runs"] == [uid(104)]
    assert f.sql(f"SELECT state||':'||external_run_id FROM pipeline_runs WHERE id='{uid(104)}'") == "superseded:external-104"
    video = storage / "fixture.mp4"
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i", "color=black:s=64x64:d=1",
                    "-c:v", "mpeg4", str(video)], check=True, env=f.env, timeout=10)
    raw = video.read_bytes()
    asset(9, 109, "video_raw", raw)
    asset(10, 110, "video_raw", raw)
    asset(11, 111, "video_raw", raw, "bad-checksum")
    asset(12, 112, "video_raw", raw)
    adopt(10, "--resume", failure="historical media")
    adopt(11, "--resume", failure="historical media")
    adopt(12, "--resume", failure="historical media")
    asset(10, 116, "subtitle_srt", b"1\n00:00:00,000 --> 00:00:01,000\nfixture\n")
    subtitle = adopt(9, "--resume")
    render = adopt(10, "--resume")
    assert subtitle["resumed_stage"] == "subtitle" and subtitle["verified_assets"][0]["asset_id"] == uid(109)
    assert render["resumed_stage"] == "render" and len(render["verified_assets"]) == 2
    assert f.sql("SELECT string_agg(stage,',' ORDER BY stage) FROM operation_inbox WHERE runtime_engine='rust-v2' AND status='pending'") == "download,render,subtitle"
    assert f.sql("SELECT count(*) FROM workflow_events WHERE kind='workflow.historical_adopted'") == "3"
    assert f.sql("SELECT count(*) FROM vr2_workflows WHERE configuration @> "
                 "'{\"historical_adoption\":true,\"auto_publish\":false,\"auto_dub_p2\":false}'") == "3"
    assert f.sql("SELECT count(*) FROM operation_inbox WHERE runtime_engine='rust-task-cutover'") == "8"
    assert f.sql(f"SELECT status FROM outbox_events WHERE id='{uid(108)}'") == "pending"
    assert f.sql(f"SELECT bvid FROM publish_jobs WHERE id='{uid(103)}'") == "BV-fixture"
    assert (storage / "legacy-109").read_bytes() == raw

    # Some older schemas retain the optional task lease columns. Bulk must retain them.
    f.sql("ALTER TABLE tasks ADD COLUMN IF NOT EXISTS lock_owner text")
    task(16, "failed")
    f.sql(f"UPDATE tasks SET lock_owner='historical-worker' WHERE id='{uid(16)}'")
    plan = run("bulk", "--after", uid(15))
    assert plan["items"][0]["blockers"] == ["task_lease_present"]

    # The untouched batch exception permits ownership transfer but never rewrites the event.
    task(17, "failed")
    f.sql(f"""INSERT INTO publish_batches(id,task_id,state) VALUES ('{uid(117)}','{uid(17)}','failed');
        INSERT INTO outbox_events(id,aggregate_type,aggregate_id,event_type,task_name,args_json,operation_key)
        VALUES ('{uid(118)}','publish_batch','{uid(117)}','workflow.publish.finished',
        'subtitle_service.push_publish_workflow_event','{{}}','workflow-publish-finished:{uid(117)}:failed');""")
    assert adopt(17)["runtime_owner"] == "rust"
    assert f.sql(f"SELECT status FROM outbox_events WHERE id='{uid(118)}'") == "pending"
    print("PASS PG18 historical ownership: audit, bulk token and atomic apply, lease/blocker checks, NOWAIT, idempotent receipts, Hatchet and media resume")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--c", required=True, type=Path)
    parser.add_argument("--rust", type=Path, help="Compare the complete read-only bulk plan with Rust")
    parser.add_argument("--parent-netns", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError("assertions required")
    env = {"PATH": PATH, "LC_ALL": "C"}
    binary = args.c.resolve(strict=True)
    rust = args.rust.resolve(strict=True) if args.rust else None
    if not args.parent_netns:
        os.execvpe("unshare", ["unshare", "-mn", "--", sys.executable, "-B", __file__,
                               "--c", str(binary), "--parent-netns", os.readlink("/proc/self/ns/net"),
                               *(["--rust", str(rust)] if rust else [])], env)
    namespace_check(env, args.parent_netns)
    with tempfile.TemporaryDirectory(prefix="vr-ownership-cutover-") as tmp:
        env.update(HOME=tmp, TMPDIR=tmp)
        storage = Path(tmp) / "storage"
        storage.mkdir()
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            verify(f, binary, storage, rust)
        finally:
            f.close()


if __name__ == "__main__":
    main()
