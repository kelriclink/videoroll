#!/usr/bin/env python3
"""Exercise only resident YouDub expiry maintenance on an offline, disposable PG18."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

from manual_dubbing_completion_differential import PATH, StartupOwnedPG


def exercise(pg):
    inserts, expected = [], {}
    default = {"parallel_youdub": True, "auto_publish": False, "dubbing": {"enabled": True}}
    expired = "now()-interval '1 minute'"

    def seed(name, eligible=False, *, cursor="render", stage="dubbing", state="running",
             task_state="rendered", workflow="running", owner="rust", config=None, attempts=2,
             lease=expired, ticket="NULL", newer=False, stopped="NULL", generation=1):
        task, flow, job = (str(uuid4()) for _ in range(3))
        expected[job] = name, eligible, cursor
        cfg = json.dumps(default if config is None else config)
        inserts.append(f"""
            INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,stopped_status)
              VALUES('{task}','local','authorized','{task_state}','{owner}',{stopped});
            INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
              VALUES('{flow}','{task}',1,'{workflow}','{cursor}','{cfg}');
            INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,state,operation_key,result,
                                 lease_token,lease_until,external_ticket,attempts,max_attempts)
              VALUES('{job}','{task}','{flow}',{generation},'{stage}','{state}','vr2:{flow}:{stage}:{generation}',
                     '{{"local_render_ready":true}}',gen_random_uuid(),{lease},{ticket},{attempts},2);""")
        if newer:
            inserts.append(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
                           f" VALUES(gen_random_uuid(),'{task}',2,'running','render','{{}}');")
        if eligible and cursor != "dubbing":
            inserts.append(f"INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,state,operation_key)"
                           f" VALUES(gen_random_uuid(),'{task}','{flow}',1,'{cursor}','pending','vr2:{flow}:{cursor}:1');")

    seed("independent-render", True)
    seed("independent-publish", True, cursor="publish", lease="NULL")
    seed("last-stage", True, cursor="dubbing")
    seed("pending-final", True, state="pending", lease="NULL")
    seed("not-exhausted", attempts=1)
    seed("live", lease="now()+interval '1 hour'")
    seed("awaiting", state="awaiting")
    seed("paused", workflow="paused")
    seed("canceled", task_state="canceled")
    seed("published", task_state="published")
    seed("stopped", stopped="'rendered'")
    seed("other-owner", owner="python")
    seed("newer-generation", newer=True)
    seed("wrong-generation", generation=2)
    seed("remote", ticket="'remote'")
    seed("serial", cursor="dubbing", config={"auto_publish": False})
    seed("echo", config={**default, "parallel_echo": True})
    seed("other-provider", config={**default, "dubbing": {"provider": "moss-tts"}})
    seed("publishes", config={**default, "auto_publish": True})
    seed("no-explicit-opt-out", config={"parallel_youdub": True})
    seed("post", config={**default, "post_publish_p2": None})
    seed("wrong-cursor", cursor="subtitle")
    for stage in ("download", "subtitle", "render", "publish", "cleanup"):
        seed(stage, stage=stage, cursor=stage)
    pg.sql("\n".join(inserts))

    def snapshot():
        return json.loads(pg.sql("""SELECT jsonb_object_agg(j.id,jsonb_build_array(to_jsonb(t),to_jsonb(w),
            to_jsonb(j),(SELECT jsonb_agg(jsonb_build_array(e.kind,e.details)) FROM workflow_events e
                         WHERE e.workflow_id=j.workflow_id AND e.job_id=j.id)))
            FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"""))

    def run():
        return int(subprocess.check_output(["./probe"], cwd=pg.root, env=pg.env, timeout=15))

    before = snapshot()
    with ThreadPoolExecutor(2) as workers:
        assert sum(workers.map(lambda _: run(), range(2))) == 4
    assert run() == 0
    after = snapshot()
    assert before.keys() == after.keys() and expected.keys() <= after.keys()
    failure = "stage attempt budget exhausted after worker lease expiry"
    for job, (task, flow, op, events) in after.items():
        name, eligible, cursor = expected.get(job, ("P1", False, None))
        if not eligible:
            assert before[job] == after[job], name
            continue
        assert op["state"] == "failed" and op["last_error"] == failure and op["finished_at"], name
        assert op["lease_token"] is None and op["lease_until"] is None and op["attempts"] == 2, name
        assert op["result"] == before[job][2]["result"], name
        assert events == [["job.failed_attempt", {"stage": "dubbing", "attempts": 2, "state": "failed",
                                                 "reason": "lease_attempt_budget_exhausted"}]], name
        if cursor == "dubbing":
            assert flow["state"] == task["status"] == "failed" and flow["last_error"] == failure
            assert task["error_code"] == "V2_WORKFLOW_FAILED" and task["error_message"] == failure
        else:
            assert before[job][:2] == [task, flow], name
    print(f"dubbing_exhausted: {len(expected)} cases passed; concurrent total 4, replay 0")


def main():
    base = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="vr-exhaust-", dir="/tmp") as tmp:
        root = Path(tmp)
        env = {"PATH": PATH, "HOME": tmp, "TMPDIR": tmp, "LC_ALL": "C"}
        flags = subprocess.check_output(["pkg-config", "--libs", "--cflags", "libpq"],
                                        env=env, text=True, timeout=10).split()
        subprocess.run(["cc", "-std=c17", "-Wall", "-Wextra", "-Werror", "-Wpedantic", "-Wconversion",
                        "-Wshadow", "-Wstrict-prototypes", "-ffunction-sections", "-fdata-sections",
                        "-Iinclude", "-Ithird_party/yyjson/src", "-Isrc/services", "tests/dubbing_exhausted_driver.c",
                        "src/services/worker_failure.c", "src/app/error.c", "src/infra/db/postgres.c",
                        "-Wl,--gc-sections", "-pthread", *flags, "-o", root / "probe"],
                       cwd=base, env=env, check=True, timeout=60)
        pg = StartupOwnedPG(root, env)
        try:
            pg.init()
            exercise(pg)
        finally:
            pg.close()


if __name__ == "__main__":
    main()
