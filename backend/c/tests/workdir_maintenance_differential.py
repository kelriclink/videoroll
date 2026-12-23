#!/usr/bin/env python3
"""Read-only original workdir visibility, actual isolated Rust/C differential.

Never invokes cleanup. Uses a disposable full PG18 schema, random loopback
API ports, a private work directory and a separate outside symlink canary.
Cross-checks state classification, bytes, UTC timestamps, sort and denial
against Rust maintenance_workdir_v1.rs, plus static expected reasons.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import time
from uuid import uuid4

import source_recovery_differential as f
from http_read_contract_differential import AUTH, compare, exact, json_response


URL = "/api/v1/maintenance/workdir"


def create_task():
    task = str(uuid4())
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) "
          f"VALUES('{task}','local','own','created','rust')")
    return task


def job(kind, task, status):
    row = str(uuid4())
    field = f"'{task}'" if task else "NULL"
    table = "subtitle_jobs" if kind == "subtitle" else "render_jobs"
    f.sql(f"INSERT INTO {table}(id,task_id,status) VALUES('{row}',{field},'{status}')")
    return row


def snapshot():
    return f.sql("""SELECT jsonb_build_object(
      'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
      'subtitle',(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM subtitle_jobs s),
      'render',(SELECT jsonb_agg(to_jsonb(r) ORDER BY id) FROM render_jobs r),
      'workflows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM vr2_workflows w),
      'operations',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o),
      'settings',(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s)
    )::text""")


def main():
    try:
        database = f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-read-workdir-contract-") as directory:
            temp = Path(directory)
            work = temp / "work"
            old_env = f.env_for
            f.env_for = lambda root, db: dict(
                old_env(root, db), VIDEOROLL_V2_WORK_DIR=str(work),
                WORKDIR_RECENT_GRACE_SECONDS="900")
            instances = []
            try:
                for binary in (f.RUST, f.C):
                    instances.append(f.start(binary, temp, database))
                ports = [i[2] for i in instances]
                exact(ports, URL, json_response(401, {"detail": "not authorized"}))
                empty = {"work_dir": str(work), "scanned_dirs": 0, "total_bytes": 0,
                         "reclaimable_dirs": 0, "reclaimable_bytes": 0, "deleted_dirs": 0,
                         "deleted_bytes": 0, "deleted_paths": [], "errors": [], "entries": []}
                exact(ports, URL, json_response(200, empty), AUTH)
                work.mkdir()
                exact(ports, URL, json_response(200, empty), AUTH)

                idle = create_task()
                subtitle_active_task = create_task()
                native_active_task = create_task()
                download_active_task = create_task()
                render_active_task = create_task()
                f.sql(f"INSERT INTO vr2_workflows(id,task_id,state,generation,current_stage,configuration) "
                      f"VALUES('{uuid4()}','{native_active_task}','paused',1,'download','{{}}')")
                f.sql(f"INSERT INTO operation_inbox(id,operation_key,status,lease_until) "
                      f"VALUES('{uuid4()}','youtube-download:{download_active_task}','processing',now()+interval '1 hour')")
                job("subtitle", subtitle_active_task, "running")
                job("render", render_active_task, "queued")

                expected = {}
                fixed = time.time_ns() - 3600 * 10**9
                # Fixed nanosecond fractions test Chrono's auto precision.
                fixed = fixed // 10**9 * 10**9 + 123456789
                fresh = time.time_ns()

                def folder(kind, owner, recent, reclaimable, reason, task_id,
                           size, nested=False, late_child=False, link=None):
                    path = work / kind / owner
                    path.mkdir(parents=True)
                    file = path / "fixture.bin"
                    file.write_bytes(b"x" * size)
                    stamp = fresh if recent else fixed
                    os.utime(file, ns=(stamp, stamp))
                    if nested:
                        sub = path / "nested"
                        sub.mkdir()
                        (sub / "part").write_bytes(b"abc")
                        os.utime(sub / "part", ns=(stamp, stamp))
                        os.utime(sub, ns=(stamp, stamp))
                        size += 3
                    if link is not None:
                        (path / "external").symlink_to(link)
                    os.utime(path, ns=(stamp, stamp))
                    if late_child:
                        os.utime(file, ns=(fresh, fresh))
                    expected[(kind, owner)] = (reclaimable, reason, task_id, size)
                    return path

                outside = temp / "canary"
                outside.mkdir()
                (outside / "must-not-read").write_bytes(b"a" * 5000)
                s_done = job("subtitle", idle, "succeeded")
                s_running = job("subtitle", subtitle_active_task, "running")
                r_done = job("render", idle, "succeeded")
                r_null = job("render", None, "failed")
                s_blocked = job("subtitle", native_active_task, "succeeded")
                r_blocked = job("render", render_active_task, "succeeded")
                folder("subtitle", s_done, False, True, "subtitle job succeeded", idle, 12, nested=True, link=outside)
                folder("subtitle", s_running, False, False, "subtitle job active (running)", subtitle_active_task, 20)
                folder("render", r_done, False, True, "render job succeeded", idle, 30)
                folder("render", r_null, False, True, "render job failed", None, 9)
                folder("subtitle", s_blocked, False, False, "task active", native_active_task, 7)
                folder("render", r_blocked, False, False, "task active", render_active_task, 9)
                folder("youtube", subtitle_active_task, False, False, "task active", subtitle_active_task, 23)
                folder("youtube", download_active_task, False, False, "task active", download_active_task, 30)
                folder("youtube", idle, False, True, "youtube temp directory idle", idle, 1)
                folder("youtube", "invalid", False, True, "invalid youtube task directory name", None, 11)
                folder("youtube", "recent-invalid", True, False, "recent invalid youtube temp directory", None, 8)
                absent = str(uuid4())
                folder("youtube", absent, False, True, "youtube task missing", absent, 5)
                absent = str(uuid4())
                folder("youtube", absent, True, False, "recent unknown youtube temp directory", absent, 8)
                missing = str(uuid4())
                folder("render", missing, False, True, "render job missing", None, 10)
                missing = str(uuid4())
                folder("render", missing, True, False, "recent unknown render job directory", None, 2)
                folder("subtitle", "坏名称", False, True, "invalid subtitle job directory name", None, 4)
                folder("subtitle", "late-file", False, False, "recent invalid subtitle directory", None, 3, late_child=True)
                folder("render", "old-invalid", False, True, "invalid render job directory name", None, 4)
                # Owner name alternate UUID spelling still identifies a job.
                folder("subtitle", s_done.replace("-", "").upper(), True, True,
                       "subtitle job succeeded", idle, 6)
                # Top-level and per-kind symlinks must not be followed.
                (work / "youtube" / "external-link").symlink_to(outside)
                (work / "render" / "not-a-directory").write_bytes(b"bytes excluded")
                before = snapshot()
                rust, c = compare(ports, URL, AUTH)
                assert rust == c and rust.status == 200, (rust, c)
                data = rust.body
                assert data["scanned_dirs"] == len(expected)
                assert data["total_bytes"] == sum(e[3] for e in expected.values())
                assert data["reclaimable_dirs"] == sum(e[0] for e in expected.values())
                assert data["reclaimable_bytes"] == sum(e[3] for e in expected.values() if e[0])
                assert data["deleted_dirs"] == data["deleted_bytes"] == 0
                assert data["deleted_paths"] == data["errors"] == []
                actual = {(e["kind"], e["owner_id"]):
                          (e["reclaimable"], e["reason"], e["task_id"], e["size_bytes"])
                          for e in data["entries"]}
                assert actual == expected, (actual, expected)
                assert data["entries"] == sorted(data["entries"], key=lambda e:
                    (not e["reclaimable"], -e["size_bytes"], e["rel_path"]))
                assert snapshot() == before
                assert (outside / "must-not-read").read_bytes() == b"a" * 5000
                assert (work / "youtube" / "external-link").is_symlink()
                # Root that exists but isn't a normal directory must fail,
                # while a missing root simply returns an empty report.
                moved = temp / "moved"
                work.rename(moved)
                exact(ports, URL, json_response(200, empty), AUTH)
                work.symlink_to(moved)
                exact(ports, URL, json_response(500, {"detail": "internal server error"}), AUTH)
                work.unlink()
                work.write_text("not a directory")
                exact(ports, URL, json_response(500, {"detail": "internal server error"}), AUTH)
                print(f"PASS read-only workdir {len(expected)} classified directories exact Rust/C, auth, symlinks, missing/invalid root, no database mutations")
            finally:
                for instance in reversed(instances):
                    f.stop(instance)
                f.env_for = old_env
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER],
                           check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    main()
