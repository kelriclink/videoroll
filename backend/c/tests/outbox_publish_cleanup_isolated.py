#!/usr/bin/env python3
"""Actual C cleanup transaction on disposable PostgreSQL; no app, worker or file I/O."""
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
from uuid import uuid4

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check

ROOT = Path(__file__).resolve().parents[1]
SHA = "a" * 64
TARGET = [{"platform": "bilibili", "key": "bilibili:default"}]


def ident():
    return str(uuid4())


def snapshot(f):
    mapping = {"events": ("outbox_events", "id"), "receipts": ("operation_inbox", "operation_key"),
               "objects": ("storage_objects", "storage_key"), "workdirs": ("storage_workdirs", "path_key"),
               "batches": ("publish_batches", "id"), "tasks": ("tasks", "id"), "jobs": ("publish_jobs", "id"),
               "assets": ("assets", "id"), "subtitles": ("subtitles", "id"), "flows": ("vr2_workflows", "id"),
               "runs": ("pipeline_runs", "id")}
    fields = [f"'{name}',(SELECT coalesce(jsonb_object_agg({key},to_jsonb(r)),'{{}}') FROM {table} r)"
              for name, (table, key) in mapping.items()]
    fields.append("'refs',(SELECT jsonb_agg(r ORDER BY storage_key,owner_type,owner_id,role) FROM storage_object_refs r)")
    return json.loads(f.sql("SELECT jsonb_build_object(" + ",".join(fields) + ")"))


def target_batch(f, task, targets=TARGET, state="succeeded", finish="now()-interval '30 hours'",
                 created="now()"):
    b = ident()
    f.sql(f"""INSERT INTO publish_batches(id,task_id,state,expected_targets,finished_at,created_at)
        VALUES('{b}','{task}','{state}','{json.dumps(targets)}',{finish},{created})""")
    return b


def event(f, task, batch, args=None, available="now()"):
    e = ident()
    args = {"args": [task, batch]} if args is None else args
    f.sql(f"""INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,
        operation_key,status,available_at) VALUES('{e}','publish.cleanup','publish_batch','{batch}',
        'rust.publish.cleanup','{json.dumps(args)}','publish-cleanup:{batch}','native_pending',{available})""")
    return e


def scenario(f, status="published", owner="rust", **kwargs):
    t = ident()
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) "
          f"VALUES('{t}','local','own','{status}','{owner}')")
    b = target_batch(f, t, **kwargs)
    return t, b, event(f, t, b)


def register(f, task, key, kind, *, hold="NULL", digest=SHA):
    f.sql(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,retain_until,manual_hold_until)
       VALUES('{key}','{SHA}',1,now()-interval '1 day',{hold});
       INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
       VALUES(gen_random_uuid(),'{task}','{kind}','{key}','{digest}',1);
       INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','task','{task}','{kind}')""")


def verify(f, exe):
    marker = secrets.token_hex(16)
    f.sql(f"CREATE TABLE vr_cleanup_fixture(marker text PRIMARY KEY);INSERT INTO vr_cleanup_fixture VALUES('{marker}')")

    def run(e, mode="true"):
        proc = subprocess.run([exe, e], text=True, capture_output=True, check=True, timeout=8,
                              env=dict(f.env, FIXTURE_DB=f.db, FIXTURE_MARKER=marker,
                                       VIDEOROLL_V2_C_PUBLISH_CLEANUP="true", VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=mode))
        return proc.stdout.strip(), proc.stderr

    t, b, e = scenario(f, targets=TARGET + [{"platform": "douyin", "account_id": "a"}])
    # A newer partial batch does not supersede all targets of the older batch.
    target_batch(f, t, finish="now()-interval '26 hours'")
    target_batch(f, t, targets=[], state="failed")
    dup = event(f, t, b)
    other, _, _ = scenario(f)
    older, latest, foreign_flow = ident(), ident(), ident()
    f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state) VALUES
       ('{older}','{t}',1,'succeeded'),('{latest}','{t}',2,'succeeded'),('{foreign_flow}','{other}',1,'succeeded');
       INSERT INTO storage_workdirs(path_key,task_id,workflow_id,due_at) VALUES
       ('v2/raw/{t}','{t}','{older}',now()-interval '1 day'),
       ('v2/dubbing/{t}','{t}','{older}',now()+interval '2 days')""")
    raw, previous = f"v2/raw/{t}/new.mp4", f"v2/raw/{t}/old.mp4"
    held, cross_asset, cross_sub = (f"v2/sub/{t}/{n}" for n in ("held", "cross-asset", "cross-sub"))
    protected, no_owner = f"v2/dubbing/{t}/dubbed", f"v2/sub/{t}/workflow-only"
    legacy, mismatch = (f"work/{t}/audio_{SHA[:16]}_{i:012x}.wav" for i in (1, 2))
    ambiguous = f"v2/other/{t}/unverified"
    for key, kind in [(previous, "video_raw"), (raw, "video_raw"), (cross_asset, "subtitle_srt"),
                      (cross_sub, "subtitle_srt"), (protected, "video_dubbed"), (no_owner, "subtitle_srt"),
                      (legacy, "audio_wav"), (ambiguous, "subtitle_srt")]:
        register(f, t, key, kind)
    register(f, t, held, "segments_json", hold="now()+interval '2 days'")
    register(f, t, mismatch, "audio_wav", digest="b" * 64)
    f.sql(f"""INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES
       ('{held}','workflow','{latest}','input'),('{held}','task','{other}','input');
       UPDATE storage_object_refs SET owner_id='{foreign_flow}',owner_type='workflow' WHERE storage_key='{no_owner}';
       INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{other}','subtitle_srt','{cross_asset}');
       INSERT INTO subtitles(id,task_id,format,storage_key) VALUES(gen_random_uuid(),'{other}','srt','{cross_sub}')""")

    before = snapshot(f)
    assert run(e, "false")[0] == "blocked" and snapshot(f) == before
    f.sql("ALTER TABLE outbox_events ADD CONSTRAINT reject_cleanup_ack CHECK(status<>'native_completed')")
    result, error = run(e)
    assert result == "error" and "PostgreSQL rejected a parameterized query" in error, (result, error, snapshot(f)["events"][e])
    f.sql("ALTER TABLE outbox_events DROP CONSTRAINT reject_cleanup_ack")
    assert snapshot(f) == before
    f.sql("""CREATE FUNCTION reject_cleanup_commit() RETURNS trigger LANGUAGE plpgsql AS $$
       BEGIN RAISE EXCEPTION 'fixture rejects cleanup commit'; END $$;
       CREATE CONSTRAINT TRIGGER reject_cleanup_commit AFTER UPDATE ON outbox_events
       DEFERRABLE INITIALLY DEFERRED FOR EACH ROW WHEN (NEW.status='native_completed')
       EXECUTE FUNCTION reject_cleanup_commit()""")
    result, error = run(e)
    assert result == "error" and "unable to commit PostgreSQL transaction" in error, (result, error)
    f.sql("DROP TRIGGER reject_cleanup_commit ON outbox_events; DROP FUNCTION reject_cleanup_commit()")
    assert snapshot(f) == before

    with ThreadPoolExecutor(max_workers=2) as workers:
        outcomes = sorted(workers.map(run, [e, e]))
    assert outcomes == [("ack", ""), ("skip", "")], outcomes
    first = snapshot(f)
    assert run(dup) == ("ack", "")
    after = snapshot(f)
    changed = [field for field in first if first[field] != after[field]]
    assert changed == ["events"], changed
    key = f"publish-cleanup:{b}"
    receipt = after["receipts"][key]
    assert len(after["receipts"]) == 1
    assert receipt["runtime_engine"] == "rust-publish-batch" and receipt["status"] == "completed"
    assert receipt["request_json"] == {"outbox_event_id": e}
    assert receipt["result_json"] == dict(status="scheduled", task_id=t, publish_batch_id=b, released_refs=3)
    for eid, tries in ((e, 1), (dup, 0)):
        row = after["events"][eid]
        assert (row["status"], row["attempt_count"]) == ("native_completed", tries) and row["delivered_at"]
    assert after["batches"][b]["cleanup_delivery_version"] == 2 and after["batches"][b]["cleanup_enqueued_at"]
    assert set(after["objects"]) == set(before["objects"])
    stamp = datetime.fromisoformat(after["batches"][b]["cleanup_enqueued_at"])
    assert after["objects"][held]["retain_until"] == before["objects"][held]["manual_hold_until"]
    for k in (legacy, previous):
        assert datetime.fromisoformat(after["objects"][k]["retain_until"]) == stamp + timedelta(hours=1)
    assert all(o["state"] == "live" for o in after["objects"].values())
    assert [r for r in before["refs"] if not ((r["storage_key"] in (legacy, previous, held)) and
            r["owner_id"] in (latest, t))] == after["refs"]
    assert len(after["workdirs"]) == 4
    for k in ("raw", "dubbing", "render", "sub"):
        d = after["workdirs"][f"v2/{k}/{t}"]
        assert d["state"] == "retained" and d["workflow_id"] == (older if k in ("raw", "dubbing") else latest)
        if k != "dubbing":
            assert datetime.fromisoformat(d["due_at"]) == stamp + timedelta(hours=1)
        else:
            assert d["due_at"] == before["workdirs"][f"v2/{k}/{t}"]["due_at"]
    for field in ("assets", "subtitles", "tasks", "flows", "jobs", "runs"):
        assert after[field] == before[field]
    assert run(e) == run(dup) == ("skip", "") and snapshot(f) == after

    deferrals = {}
    t2, b2, recent = scenario(f)
    b3 = target_batch(f, t2, [{"platform": "kuaishou", "account_id": "other"}], finish="now()-interval '1 hour'")
    deferrals[recent] = "waiting for 24h after latest target"
    _, _, missing = scenario(f, finish="NULL")
    deferrals[missing] = "waiting for 24h after latest target"
    tf, _, failed = scenario(f)
    target_batch(f, tf, [{"platform": "douyin"}], state="failed")
    deferrals[failed] = "current publication batches not all successful"
    tv, _, invalid = scenario(f)
    target_batch(f, tv, TARGET + TARGET)
    deferrals[invalid] = "invalid publication batch targets"
    tp, bp, prior = scenario(f)
    f.sql(f"INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,completed_at) "
          f"VALUES(gen_random_uuid(),'publish-cleanup:{bp}','completed','python',now())")
    deferrals[prior] = "existing operation requires reconciliation"
    _, _, attempted = scenario(f)
    f.sql(f"UPDATE outbox_events SET attempt_count=2 WHERE id='{attempted}'")
    deferrals[attempted] = "existing operation requires reconciliation"
    to, _, old_flow = scenario(f)
    f.sql(f"INSERT INTO pipeline_runs(id,task_id,workflow_name,state) VALUES(gen_random_uuid(),'{to}','fixture','running')")
    deferrals[old_flow] = "historical workflow still active"
    th, _, active = scenario(f)
    f.sql(f"INSERT INTO subtitle_jobs(id,task_id,status) VALUES(gen_random_uuid(),'{th}','running')")
    deferrals[active] = "media still held by active or unresolved work"
    _, _, foreign = scenario(f, owner="python")
    deferrals[foreign] = "task is not Rust-owned"
    wrong = event(f, tp, bp, {"args": [tp, bp], "kwargs": []})
    deferrals[wrong] = "batch event envelope does not match original record"
    future = event(f, tp, bp, available="now()+interval '1 day'")
    ts, bs, superseded = scenario(f)
    target_batch(f, ts)
    _, bc, canceled = scenario(f, status="canceled")
    _, ba, already = scenario(f)
    f.sql(f"UPDATE publish_batches SET cleanup_enqueued_at=now() WHERE id='{ba}'")
    acks = {superseded: (bs, "superseded"), canceled: (bc, "canceled"), already: (ba, "already_scheduled")}
    before = snapshot(f)
    for eid in [future, *deferrals]:
        assert run(eid) == ("skip", "")
    for eid in acks:
        assert run(eid) == ("ack", "")
    after = snapshot(f)
    for field in before:
        if field not in ("events", "receipts"):
            assert after[field] == before[field], field
    assert after["events"][future] == before["events"][future]
    for eid, reason in deferrals.items():
        curr, prev = after["events"][eid], before["events"][eid]
        assert curr["last_error"] == reason and curr["status"] == "native_pending", curr
        assert not curr["delivered_at"] and curr["available_at"] > prev["available_at"]
        assert curr["attempt_count"] == prev["attempt_count"]
    assert datetime.fromisoformat(after["events"][recent]["available_at"]) == (
        datetime.fromisoformat(before["batches"][b3]["finished_at"]) + timedelta(hours=24))
    assert before["receipts"].items() <= after["receipts"].items()
    assert len(after["receipts"]) == len(before["receipts"]) + len(acks)
    for eid, (batch, status) in acks.items():
        assert after["events"][eid]["status"] == "native_completed"
        assert after["receipts"][f"publish-cleanup:{batch}"]["result_json"] == {"status": status}
    print("PASS rollback=statement+commit replay=concurrent+duplicate released_keys=3 released_refs=4 "
          "foreign_refs_preserved workdirs=4 deferred=10 nonmutating_acks=3")


def main():
    if not __debug__:
        raise RuntimeError("assertions required")
    env = {"PATH": PATH, "LC_ALL": "C"}
    if len(sys.argv) == 1:
        os.execvpe("unshare", ["unshare", "-mn", "--", sys.executable, "-B", __file__,
                              os.readlink("/proc/self/ns/net")], env)
    namespace_check(env, sys.argv[1])
    with tempfile.TemporaryDirectory(prefix="vr-cleanup-", dir="/tmp") as tmp:
        root = Path(tmp)
        env.update(HOME=tmp, TMPDIR=tmp)
        exe = root / "cleanup"
        flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "libpq", "libcrypto", "icu-uc"], env=env, text=True)
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wpedantic", "-Wconversion",
                        "-Wshadow", "-Wstrict-prototypes", "-pthread", "-ffunction-sections", "-fdata-sections",
                        "-Wl,--gc-sections", "-I", ROOT / "include", ROOT / "src/app/error.c",
                        ROOT / "src/infra/db/postgres.c", ROOT / "src/infra/storage/safe_read.c",
                        ROOT / "src/services/terminal_native.c", ROOT / "src/services/agent_verification.c",
                        ROOT / "src/services/outbox_publish_cleanup.c", ROOT / "tests/outbox_publish_cleanup_driver.c",
                        *flags.split(), "-o", exe], cwd=root, env=env, check=True, timeout=45)
        f = Fixture(root, env)
        try:
            f.init()
            verify(f, exe)
        finally:
            f.close()


if __name__ == "__main__":
    main()
