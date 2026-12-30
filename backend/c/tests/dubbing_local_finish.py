#!/usr/bin/env python3
"""Offline transaction test: cached PG18, private Unix socket, no HTTP or worker."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

from manual_dubbing_completion_differential import StartupOwnedPG, PATH


def test_case(pg, name, stage="dubbing", config=None, *, reject=False):
    job, flow, task, token, native = (str(uuid4()) for _ in range(5))
    key = f"v2/dubbing/{task}/{job}.mp4"
    receipt = {"native_id": native, "video_key": key, "engine": "youdub",
               "quality_segments": None, "render_metrics": {"render_location": "local"},
               "local_render_identity": {"schema": 2},
               "result": {"storage_key": key, "sha256": "a" * 64, "size_bytes": 123}}
    cfg = config or {}
    task_state = "published" if "post_publish_p2" in cfg else "rendered"
    sql = f"""
        INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
        VALUES('{task}','local','authorized','{task_state}','rust');
        INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
        VALUES('{flow}','{task}',1,'running','{stage}','{json.dumps(cfg)}');
        INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,state,operation_key,result,lease_token,lease_until)
        VALUES('{job}','{task}','{flow}',1,'dubbing','running','vr2:{flow}:dubbing:1',
               '{{"local_render_ready":true}}','{token}',now()+interval '2 minutes');"""
    if name == "expired":
        sql += f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{job}';"
    if name == "paused":
        sql += f"UPDATE vr2_workflows SET state='paused' WHERE id='{flow}';"
    if name == "canceled":
        sql += f"UPDATE tasks SET status='canceled' WHERE id='{task}';"
    if name == "global":
        sql += """INSERT INTO app_settings(key,value_json,version) VALUES('workflow.global_pause','{"paused":true}',1)
                  ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json;"""
    if name in ("reuse", "collision"):
        state = "failed" if name == "collision" else "pending"
        sql += f"""INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,state,operation_key,max_attempts)
                  VALUES(gen_random_uuid(),'{task}','{flow}',1,'publish','{state}','vr2:{flow}:publish:1',1);"""
    if name == "stale":
        token = str(uuid4())
    if name == "mismatch":
        receipt["result"]["sha256"] = "b" * 64
    pg.sql(sql)

    def finish():
        return subprocess.run(["./finish", job, flow, task, token, json.dumps(receipt), name],
                              cwd=pg.root, env=pg.env, timeout=12).returncode

    if name == "race":
        with ThreadPoolExecutor(2) as workers:
            results = sorted(workers.map(lambda _: finish(), range(2)))
        assert results == [0, 1], results
    else:
        assert finish() == int(reject), name
    snapshot = json.loads(pg.sql(f"""SELECT jsonb_build_array(
        (SELECT status FROM tasks WHERE id='{task}'),
        (SELECT jsonb_build_array(state,current_stage,configuration) FROM vr2_workflows WHERE id='{flow}'),
        (SELECT jsonb_build_array(status,result_json,dubbing_model_status,lease_token IS NULL,lease_until IS NULL,
            finished_at IS NOT NULL) FROM operation_inbox WHERE id='{job}'),
        (SELECT count(*) FROM assets WHERE task_id='{task}' AND kind='video_dubbed'),
        (SELECT jsonb_object_agg(kind,details) FROM workflow_events WHERE job_id='{job}'),
        (SELECT count(*) FROM workflow_events WHERE job_id='{job}'),
        (SELECT jsonb_agg(jsonb_build_array(state,max_attempts,operation_key)) FROM vr2_jobs
          WHERE workflow_id='{flow}' AND stage='publish'))"""))
    status, workflow, operation, assets, events, count, pubs = snapshot
    assert status == ("canceled" if name == "canceled" else task_state), snapshot
    if reject or name == "rollback":
        assert workflow == ["paused" if name == "paused" else "running", stage, cfg], snapshot
        assert operation == ["running", {"local_render_ready": True}, None, False, False, False], snapshot
        assert not assets and not events and not count, snapshot
        assert pubs == ([["failed", 1, f"vr2:{flow}:publish:1"]] if name == "collision" else None), snapshot
        return
    assert operation == ["succeeded", receipt, "succeeded", True, True, True] and assets == 1, snapshot
    expected = {"job.succeeded": {"stage": "dubbing", "result": receipt}}
    if cfg:
        event = "post_publish" if "post_publish_p2" in cfg else "parallel"
        expected[f"workflow.{event}_dubbing_completed"] = {}
        assert workflow == ["succeeded" if stage == "dubbing" else "running", stage, cfg] and not pubs, snapshot
    else:
        assert workflow == ["running", "publish", {}], snapshot
        assert pubs == [["pending", 1, f"vr2:{flow}:publish:1"]], snapshot
    assert events == expected and count == len(expected), snapshot


def main():
    base = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="vr-p2-", dir="/tmp") as tmp:
        root = Path(tmp)
        env = {"PATH": PATH, "HOME": tmp, "TMPDIR": tmp, "LC_ALL": "C"}
        flags = subprocess.check_output(["pkg-config", "--libs", "--cflags", "libpq", "libcrypto"],
                                        env=env, text=True, timeout=10).split()
        subprocess.run(["cc", "-std=c17", "-ffunction-sections", "-fdata-sections", "-Wall", "-Wextra", "-Werror",
                        "-Iinclude", "-Ithird_party/yyjson/src", "-Isrc/services", "tests/dubbing_local_finish_driver.c",
                        "src/services/dubbing_local_finish.c", "src/services/dubbing_worker.c", "src/app/error.c",
                        "src/infra/db/postgres.c", "-Wl,--gc-sections", "-pthread", *flags, "-o", root / "finish"],
                       cwd=base, env=env, check=True, timeout=60)
        pg = StartupOwnedPG(root, env)
        try:
            pg.init()
            for name in ("serial", "reuse", "race", "rollback"):
                test_case(pg, name)
            test_case(pg, "early", "render", {"parallel_youdub": True})
            test_case(pg, "early_echo", "publish", {"parallel_echo": True})
            test_case(pg, "last", "dubbing", {"parallel_youdub": True})
            test_case(pg, "post", "dubbing", {"post_publish_p2": str(uuid4()), "parallel_youdub": True})
            test_case(pg, "wrong_stage", "render", reject=True)
            for name in ("expired", "stale", "paused", "canceled", "collision", "mismatch", "fence", "global"):
                test_case(pg, name, reject=True)
            print("dubbing_local_finish: 17 isolated PG cases passed")
        finally:
            pg.close()


if __name__ == "__main__":
    main()
