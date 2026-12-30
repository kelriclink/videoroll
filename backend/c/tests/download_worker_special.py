#!/usr/bin/env python3
"""Exercise manual queue and source recovery through the C API and C worker only."""
import hashlib
from pathlib import Path
from uuid import uuid4

from download_worker import (download_fixture, events, f, main, progress, seed,
                             setting, snapshot, sql, state, wait, worker)


def enqueue(port, case=None):
    if case is None:
        case = {"task": str(uuid4())}
        sql("INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,priority)"
            f" VALUES('{case['task']}','youtube','https://youtu.be/0123456789A','authorized','created','rust',200)")
    task = case["task"]
    reply = f.post(port, case, "youtube_download_enqueue")
    assert reply == (200, {"task_id": task, "status": "queued"}), reply
    flow, job, generation, budget = sql(
        f"SELECT workflow_id,id,generation,max_attempts FROM vr2_jobs WHERE task_id='{task}'"
        " AND stage='download' ORDER BY generation DESC LIMIT 1").split("|")
    assert generation == ("2" if "asset" in case else "1") and budget == "4", (generation, budget)
    return task, flow, job


def completed(port, entry, sha, size, event):
    result = snapshot(entry)
    job = result["job"]
    assert job["state"] == "succeeded" and job["lease_cleared"], result
    assert job["attempts"] == 1 and events(entry) == 1, result
    assert result["flow"] == ["succeeded", "download"] and result["subtitle"] is None, result
    assert result["task"][0] == "downloaded", result
    assert job["result"]["sha256"] == sha and job["result"]["size_bytes"] == size, result
    assert progress(port, entry[0])["status"] == "completed"
    assert sql(f"SELECT count(*) FROM workflow_events WHERE job_id='{entry[2]}' AND kind='{event}'") == "1"
    assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{entry[1]}'") == "1"


def run(root, db, port, proxy):
    env, media = download_fixture(root, db, proxy, "hold")
    sha = hashlib.sha256(media.read_bytes()).hexdigest()
    size = media.stat().st_size
    case = f.seed(root, sha, size, object_state="live")
    recovery = enqueue(port, case)
    manual = enqueue(port)
    sync = seed(cfg={"manual_download_only": True})
    sql(f"UPDATE tasks SET priority=500,source_url='https://youtu.be/0123456789A' WHERE id='{sync[0]}'")
    setting("workflow.global_pause", {"paused": False})
    with worker(env):
        wait(Path(env["READY"]).exists)
        assert state(manual) == "running" and state(recovery) == state(sync) == "pending"
        assert progress(port, manual[0])["active"]
        Path(env["RELEASE"]).touch()
        wait(lambda: state(recovery) == "succeeded" or bool(snapshot(recovery)["job"]["error"]))
    completed(port, manual, sha, size, "workflow.succeeded")
    completed(port, recovery, sha, size, "workflow.source_recovered")
    assert (root / case["key"]).read_bytes() == media.read_bytes()
    assert sql(f"SELECT id,storage_key FROM assets WHERE task_id='{case['task']}' AND kind='video_raw'") == (
        case["asset"] + "|" + case["key"])
    assert events(sync) == 0 and state(sync) == "pending"
    assert sql("SELECT count(*) FROM publish_jobs") == sql("SELECT count(*) FROM publish_batches") == "0"
    print("PASS C-only manual priority, one lease, recovery identity, no subtitle or publication")

    bad = f.seed(root, "f" * 64, size, object_state="live")
    retry = enqueue(port, bad)
    with worker(env):
        wait(lambda: bool(snapshot(retry)["job"]["error"]))
    failed = snapshot(retry)["job"]
    assert failed["state"] == "pending" and failed["attempts"] == 1 and failed["lease_cleared"], failed
    assert "conflict" in failed["error"] and not (root / bad["key"]).exists(), failed
    assert events(retry) == 1 and events(sync) == 0
    print("PASS mismatched recovery media retries without replacing the historical source")


if __name__ == "__main__":
    main(run)
