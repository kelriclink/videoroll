#!/usr/bin/env python3
"""C recovery with real mirror ownership, no trigger and no Rust process."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile

os.environ["VIDEOROLL_RUST_TEST_BINARY"] = "/nonexistent/no-rust-worker"
import source_recovery_differential as f
from native_subtitle_snapshot_differential import fixture, exact, snap, setting, sql


def tick(env, entry, expect=0):
    p = subprocess.run([str(f.C), "subtitle-snapshot-tick", *entry["ids"][:2]],
                       env=env, capture_output=True, text=True, timeout=15)
    assert p.returncode == expect, (p.returncode, p.stdout, p.stderr)
    return p.stdout.strip()


def run(root, db):
    env = f.env_for(root, db)
    setting("subtitle.auto_profile", {"auto_dub_p2": False, "auto_publish": False})
    for export_ass in [True, False]:
        entry = fixture(root, export_ass)
        setting("workflow.global_pause", {"paused": True})
        before = exact(entry)
        assert tick(env, entry) == "idle" and exact(entry) == before
        setting("workflow.global_pause", {"paused": False})
        with ThreadPoolExecutor(max_workers=4) as pool:
            answers = list(pool.map(lambda _: tick(env, entry), range(4)))
        assert sorted(answers) == ["idle"] * 3 + ["settled"], answers
        state = snap(entry)
        assert state["job"][:2] == ["succeeded", 1] and state["claimed"] == 1, state
        assert state["job"][3]["reused"] and bool(state["job"][3]["ass_key"]) == export_ass
        assert state["mirror"][:2] == ["succeeded", 100] and all(state["mirror"][-3:]), state
        assert state["render"] == ["pending", 0, 5, {}, "vr2:FLOW:render:2", True, True]
        after = exact(entry)
        assert tick(env, entry) == "idle" and exact(entry) == after
    print("PASS paused and concurrent snapshot recovery with/without ASS, one render handoff")

    for mode in ("missing", "active", "drift", "expired"):
        entry = fixture(root)
        job = entry["ids"][2]
        if mode == "missing":
            sql(f"DELETE FROM assets WHERE storage_key='{entry['seg']}'")
        elif mode == "drift":
            (root / entry["key"]).write_bytes(b"corrupt")
        else:
            delta = "-" if mode == "expired" else "+"
            sql(f"UPDATE subtitle_jobs SET status='running',lease_owner='other',"
                f"lease_until=now(){delta}interval '1 minute' WHERE id='{job}'")
        before = exact(entry)
        if mode == "expired":
            assert tick(env, entry) == "settled"
        else:
            assert tick(env, entry, int(mode == "drift")) == ("" if mode == "drift" else "idle")
            assert exact(entry) == before, mode
    print("PASS live/expired mirror, missing evidence and rollback on file drift")


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory(prefix="vr-subtitle-recovery-") as tmp:
            run(Path(tmp), f.initialize())
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True, stdout=subprocess.DEVNULL)
