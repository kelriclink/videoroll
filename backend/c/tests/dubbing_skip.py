#!/usr/bin/env python3
"""Ordinary P2 skip on an isolated PG18, never launch a publisher or an engine."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4

from manual_dubbing_completion_differential import PATH, StartupOwnedPG

DISABLED = "automatic P2 dubbing is disabled"
SILENT = "no credible speech: P2 was not generated"


def exercise(pg):
    inserts, cases = [], {}
    ordinary = {"auto_publish": False, "auto_dub_p2": False}

    def seed(name, config=ordinary, *, speech=False, render="succeeded", task_state="rendered",
             flow_state="running", edit="", reason=None):
        t, w, j = (str(uuid4()) for _ in range(3))
        cases[name] = t, w, j, reason
        inserts.append(f"""
            INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
              VALUES('{t}','local','authorized','{task_state}','rust');
            INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
              VALUES('{w}','{t}',1,'{flow_state}','dubbing','{json.dumps(config)}');
            INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,state,operation_key,result) VALUES
              (gen_random_uuid(),'{t}','{w}',1,'subtitle','succeeded','vr2:{w}:subtitle:1','{json.dumps({"no_speech": speech})}'),
              (gen_random_uuid(),'{t}','{w}',1,'render','{render}','vr2:{w}:render:1','{{"storage_key":"p1"}}'),
              ('{j}','{t}','{w}',1,'dubbing','pending','vr2:{w}:dubbing:1',NULL);
            {edit.replace("@j", j).replace("@t", t).replace("@w", w)}""")

    def run(*ids, fail=False):
        proc = subprocess.run(["./probe", *ids], cwd=pg.root, env=pg.env, capture_output=True, text=True, timeout=15)
        assert proc.returncode == int(fail), (proc.stderr, proc.stdout, ids)
        return None if fail else int(proc.stdout)

    def snapshot():
        return json.loads(pg.sql("""SELECT jsonb_object_agg(w.id,jsonb_build_array(to_jsonb(t),to_jsonb(w),
            (SELECT jsonb_object_agg(j.stage,to_jsonb(j)) FROM vr2_jobs j WHERE j.workflow_id=w.id),
            (SELECT jsonb_agg(jsonb_build_array(job_id,kind,details)) FROM workflow_events e WHERE e.workflow_id=w.id)))
            FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id"""))

    enabled = {"auto_publish": False, "auto_dub_p2": True}
    seed("disabled", reason=DISABLED)
    seed("precedence", {**enabled, "dubbing": {"enabled": False}}, speech=True, reason=DISABLED)
    seed("silent", {**ordinary, "dubbing": {"enabled": True}}, speech=True, reason=SILENT)
    seed("profile-silent", {"auto_publish": False}, speech=True, reason=SILENT)
    seed("profile-enabled", {"auto_publish": False})
    seed("credible", enabled)
    seed("string", enabled, speech="true")
    seed("enabled-override", {**ordinary, "dubbing": {"enabled": True}})
    seed("without-opt-out", {"auto_dub_p2": False}, reason=DISABLED)
    seed("auto-publish", {**ordinary, "auto_publish": True}, reason=DISABLED)
    seed("paused", flow_state="paused")
    seed("canceled", task_state="canceled")
    seed("unfinished-render", render="pending")
    for key in ("parallel_echo", "parallel_youdub", "manual_dub_operation_key", "manual_dub_request",
                "historical_adoption", "post_publish_p2", "source_recovery", "after_render_publish",
                "bilibili_direct_v1", "subtitle_resume_plan", "selective_retranslate", "auto_publish_dubbing_job_id"):
        seed(key, {**ordinary, key: True})
    for name, update in {"remote": "external_ticket='sent'", "attempted": "attempt_count=1",
                         "local-ready": "result_json=jsonb_build_object('local_render_ready',true)",
                         "leased": "lease_token=gen_random_uuid()", "running": "status='running'",
                         "early": "available_at=now()+interval '1 hour'", "stale": "generation=2",
                         "proof": "dubbing_model_job_id=gen_random_uuid()"}.items():
        seed(name, edit=f"UPDATE operation_inbox SET {update} WHERE id='@j';")
    seed("newer", edit="INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
                       " VALUES(gen_random_uuid(),'@t',2,'running','render','{}');")
    seed("partial-proof", edit="UPDATE operation_inbox SET dubbing_source_srt_key='srt' WHERE id='@j';")
    seed("history", edit="INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
                         " VALUES(gen_random_uuid(),'@w','@j','job.claimed','{}');")
    seed("key-collision", edit="INSERT INTO operation_inbox(id,operation_key) VALUES(gen_random_uuid(),'vr2:@w:publish:1');")
    seed("legacy", edit="INSERT INTO dubbing_jobs(id,task_id) VALUES(gen_random_uuid(),'@t');")
    seed("output", edit="INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'@t','video_dubbed','p2');")
    seed("already-pending", edit="INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,state,operation_key)"
                                 " VALUES(gen_random_uuid(),'@t','@w',1,'publish','pending','vr2:@w:publish:1');")
    pg.sql("\n".join(inserts) + """INSERT INTO app_settings(key,value_json) VALUES
           ('subtitle.auto_profile','{"auto_dub_p2":true}'),('workflow.global_pause','{"paused":true}')
           ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json;""")
    before = snapshot()
    t, w = cases["disabled"][:2]
    assert run() == run(t, w) == 0
    pg.sql("UPDATE app_settings SET value_json='{}' WHERE key='workflow.global_pause'")
    run(t, fail=True)
    assert run(t, cases["silent"][1]) == 0 and snapshot() == before
    # Simulate an enqueue failure after the success UPDATE, not just a dry-run refusal.
    pg.sql("""CREATE FUNCTION refuse_publish() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN
              RAISE EXCEPTION 'synthetic enqueue failure'; END $$;
              CREATE TRIGGER refuse_publish BEFORE INSERT ON operation_inbox
              FOR EACH ROW WHEN (NEW.stage='publish') EXECUTE FUNCTION refuse_publish();""")
    run(t, w, fail=True)
    assert snapshot() == before
    pg.sql("DROP TRIGGER refuse_publish ON operation_inbox")
    with ThreadPoolExecutor(2) as workers:
        assert sorted(workers.map(lambda _: run(t, w), range(2))) == [0, 1]
    assert run(t, w) == 0
    assert [run() for _ in range(6)] == [1, 1, 1, 1, 1, 0]
    after = snapshot()
    for name, (task, flow, job, reason) in cases.items():
        if not reason:
            assert before[flow] == after[flow], name
            continue
        t, w, jobs, events = after[flow]
        assert before[flow][0] == t and w["current_stage"] == "publish" and w["state"] == "running", name
        for stage in ("subtitle", "render"):
            assert jobs[stage] == before[flow][2][stage], name
        op, pub = jobs["dubbing"], jobs["publish"]
        assert op["state"] == "succeeded" and op["result"] == {"skipped": reason} and op["attempts"] == 1, name
        assert op["started_at"] and op["finished_at"] and not op["lease_token"] and not op["lease_until"], name
        assert pub["state"] == "pending" and pub["max_attempts"] == 1 and pub["attempts"] == 0, name
        assert pub["operation_key"] == f"vr2:{flow}:publish:1" and not pub["result"], name
        assert len(events) == 2 and [job, "job.succeeded", {"stage": "dubbing", "result": op["result"]}] in events
        assert any(e[:2] == [job, "job.claimed"] for e in events)
    assert pg.sql("SELECT count(*) FROM publish_jobs") == "0"
    print(f"dubbing_skip: {len(cases)} cases passed, 6 unique skipped jobs, 0 publications")


def main():
    base = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="vr-skip-", dir="/tmp") as tmp:
        root = Path(tmp)
        env = {"PATH": PATH, "HOME": tmp, "TMPDIR": tmp, "LC_ALL": "C"}
        flags = subprocess.check_output(["pkg-config", "--libs", "--cflags", "libpq"],
                                        env=env, text=True, timeout=10).split()
        subprocess.run(["cc", "-std=c17", "-Wall", "-Wextra", "-Werror", "-Wpedantic", "-Wconversion",
                        "-Wshadow", "-Wstrict-prototypes", "-ffunction-sections", "-fdata-sections",
                        "-Iinclude", "-Ithird_party/yyjson/src", "-Isrc/services", "tests/dubbing_skip_driver.c",
                        "src/services/dubbing_skip.c", "src/app/error.c", "src/infra/db/postgres.c",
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
