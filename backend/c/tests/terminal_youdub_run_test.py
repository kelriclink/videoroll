"""Offline C runner plus the actual Python bridge and a temporary SQLite ledger."""
from pathlib import Path
from uuid import NAMESPACE_OID, uuid5
import json
import os
import subprocess
import tempfile

from terminal_youdub_runtime_fixture import BRIDGE, seed_runtime

BINARY = Path(os.environ["VIDEOROLL_C_TEST_BINARY"]).parent / "vr_terminal_youdub_run_core_test"
FLOW = "b0000000-0000-4000-8000-000000000021"
NATIVE = str(uuid5(NAMESPACE_OID, "VideoRoll-v2-YouDub:" + FLOW))
JOB = "c0000000-0000-4000-8000-000000000021"

for mode in ("normal", "lost-owner", "commit-fails", "ineligible", "unconfigured", "bridge-fails"):
    with tempfile.TemporaryDirectory(prefix="vr-youdub-run-") as tmp:
        root = Path(tmp)
        storage = root / "storage"
        storage.mkdir()
        runtime = root / "runtime"
        caches, ledger, neighbor, reclaimed = seed_runtime(
            runtime, NATIVE, JOB, "running" if mode == "ineligible" else "succeeded")
        ledger_before = ledger.read_bytes()
        python = "/bin/false" if mode == "bridge-fails" else "/usr/bin/python3"
        out = subprocess.check_output([str(BINARY), str(storage), str(runtime), python,
                                       str(BRIDGE), NATIVE, mode], text=True, timeout=10)
        events = [json.loads(line) for line in out.splitlines()]
        first, second = [e for e in events if "status" in e]
        attempts = [e["attempt"] for e in events if "attempt" in e]
        progress = [e["progress"] for e in events if "progress" in e]
        phases = [p["phase"] for p in progress if "phase" in p]
        counts = [p for p in progress if "youdub_cleaned_tasks" in p and "phase" not in p]
        removed = {"native_id": NATIVE, "dirs": len(caches), "bytes": reclaimed}
        empty = {"native_id": NATIVE, "dirs": 0, "bytes": 0}
        if mode == "normal":
            assert first["status"] == 200 and first["commits"] == 1, events
            assert first["body"]["youdub_cleaned_tasks"] == 1, events
            assert first["body"]["youdub_deleted_dirs"] == len(caches), events
            assert first["body"]["deleted_bytes"] == reclaimed, events
            assert second["body"]["youdub_cleaned_tasks"] == 0, events
            assert second["body"]["youdub_deleted_dirs"] == second["body"]["deleted_bytes"] == 0, events
            assert attempts == [removed], events
        elif mode in ("lost-owner", "commit-fails"):
            assert first == {"status": 500, "body": None, "commits": 0,
                             "rollbacks": int(mode == "lost-owner")}, events
            assert second["status"] == 200 and second["commits"] == 1, events
            assert second["body"]["youdub_cleaned_tasks"] == 1, events
            assert second["body"]["youdub_deleted_dirs"] == second["body"]["deleted_bytes"] == 0, events
            assert attempts == [removed, empty], events
        elif mode == "bridge-fails":
            for i, result in enumerate((first, second), 1):
                assert result["status"] == 500 and result["commits"] == i, events
            assert not attempts, events
        else:
            for i, result in enumerate((first, second), 1):
                assert result["status"] == 200 and result["commits"] == 0, events
                assert result["rollbacks"] == (0 if mode == "unconfigured" else i), events
                assert result["body"]["youdub_cleaned_tasks"] == 0, events
            assert not attempts, events
        assert phases == ["shared", "youdub", "done" if first["status"] == 200 else "failed",
                          "shared", "youdub", "done" if second["status"] == 200 else "failed"], events
        if attempts:
            confirmed = attempts[-1]
            assert counts == [{"youdub_cleaned_tasks": 1, "youdub_deleted_dirs": confirmed["dirs"],
                               "youdub_bytes": confirmed["bytes"]}], events
            assert all(not cache.exists() for cache in caches), mode
        else:
            assert not counts and all(cache.is_dir() for cache in caches), mode
        assert ledger.read_bytes() == ledger_before and neighbor.read_bytes() == b"keep", mode
print("PASS YouDub runner deletion, record and progress, repeat, lost owner, failed commit and skips")
