#!/usr/bin/env python3
"""Exact scoped ordinary-download admission, compared to real Rust worker claims.

Only claims and existing failure/defer primitives are exercised in C; no media
execution or downstream workflow completion is claimed by this test.
"""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import tempfile
from uuid import uuid4
import source_recovery_differential as f

BINARY = Path(os.environ.get("VIDEOROLL_DOWNLOAD_PROGRESS_TEST",
    f.ROOT / "backend/c/.deps/cmake-debug/vr_download_progress_test"))
sql, lit = f.sql, f.literal

def seed(state="pending", cfg=None, *, source="youtube", attempts=0,
         until="NULL", generation=1, workflow_generation=1,
         task_state="created", owner="rust", workflow_state="running",
         available="now()", stage="download", workflow_stage="download", max_attempts=1):
    task, workflow, job = map(str, (uuid4(), uuid4(), uuid4()))
    cfg = {"auto_publish": False, "auto_dub_p2": False} if cfg is None else cfg
    sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,priority)"
        f" VALUES('{task}',{lit(source)},'authorized',{lit(task_state)},{lit(owner)},100);"
        f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)"
        f" VALUES('{workflow}','{task}',{workflow_generation},{lit(workflow_state)},"
        f"{lit(workflow_stage)},{lit(json.dumps(cfg))}::jsonb);"
        f"INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,"
        f" generation,attempt_count,max_attempts,lease_token,lease_until,runtime_engine,available_at)"
        f" VALUES('{job}','ordinary-test:{job}',{lit(state)},'{{}}'::jsonb,'{workflow}','{task}',"
        f"{lit(stage)},{generation},{attempts},{max_attempts},"
        f"{'gen_random_uuid()' if state == 'running' else 'NULL'},{until},'rust-v2',{available})")
    return task, workflow, job

def c_claim(db, item, kind="claim-ordinary"):
    return json.loads(subprocess.check_output([str(BINARY), kind, db, *item[:2], "180"],
                       text=True, timeout=20))

def signature(item):
    # Compare receipt fields generated from actual DB values, normalizing
    # UUID/timestamps across fixture runs, not ignoring their presence.
    value = sql(f"""SELECT jsonb_build_object('stage',details->'stage',
          'attempts',details->'attempts','previous_state',details->'previous_state',
          'had_previous_lease',details->'previous_lease_until'<>'null'::jsonb,
          'has_token',length(details->>'lease_token')=36,
          'has_host',length(details->>'host')>0,
          'has_boot_id',length(details->>'boot_id')=36)
        FROM workflow_events WHERE job_id='{item[2]}' AND kind='job.claimed'
        ORDER BY created_at DESC LIMIT 1""")
    return json.loads(value) if value else None

def release(item):
    sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 second' WHERE id='{item[2]}'")

def main():
    db = f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-ordinary-claim-") as tmp:
        root = Path(tmp)
        # Missing YouTube URL or local raw media exercises a real Rust claim
        # then fails locally; no download, posting or production endpoints.
        for source, kwargs in (("youtube", {}), ("local", {}),
             ("youtube", {"state":"running","attempts":1,"max_attempts":2,
                          "until":"now()-interval '30 seconds'"})):
            rust = seed(source=source, **kwargs)
            c = seed(source=source, **kwargs)
            subprocess.run([str(f.RUST),"trial-worker","--task",rust[0],"--workflow",rust[1]],
                env=f.env_for(root,db), capture_output=True, timeout=30)
            receipt = c_claim(db,c)
            assert receipt["claimed"] and receipt["job_id"] == c[2], receipt
            assert signature(rust) == signature(c) and signature(c)["has_token"], (signature(rust),signature(c))
            assert c_claim(db,c) == {"claimed":False}
            assert json.loads(subprocess.check_output([str(BINARY),"heartbeat",db,c[2],
                receipt["lease_token"],"180"],text=True))["held"]
            release(c)
            assert not json.loads(subprocess.check_output([str(BINARY),"heartbeat",db,c[2],
                receipt["lease_token"],"180"],text=True))["held"]
        for kwargs in (
            {"cfg":{"manual_download_only":True}},
            {"cfg":{"source_recovery":{}}},
            {"available":"now()+interval '1 hour'"},
            {"state":"running","until":"now()+interval '1 hour'"},
            {"generation":1,"workflow_generation":2},
            {"task_state":"canceled"},
            {"workflow_state":"failed"},
            {"workflow_stage":"subtitle"},
            {"attempts":1},
        ):
            item=seed(**kwargs)
            assert c_claim(db,item)=={"claimed":False}, kwargs
            assert signature(item) is None
            release(item)
        item=seed(cfg={"manual_download_only":False})
        sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
        assert c_claim(db,item)=={"claimed":False}
        assert signature(item) is None
        sql("UPDATE app_settings SET value_json='{\"paused\":false}' WHERE key='workflow.global_pause'")
        sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.youtube_download_concurrency','{\"max_concurrent\":1}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
        a,b=seed(),seed()
        with ThreadPoolExecutor(max_workers=2) as pool:
            outcomes=list(pool.map(lambda x:c_claim(db,x),(a,b)))
        assert sum(x["claimed"] for x in outcomes)==1,outcomes
        for i,x in zip((a,b),outcomes):
            if x["claimed"]: release(i)
        legacy = str(uuid4())
        sql(f"INSERT INTO operation_inbox(id,operation_key,status,lease_until) VALUES('{legacy}','youtube-download:fixture','processing',now()+interval '1 minute')")
        assert c_claim(db,item)=={"claimed":False}
        sql(f"UPDATE operation_inbox SET lease_until=now()-interval '1 second' WHERE id='{legacy}'")
        assert c_claim(db,item)["claimed"]
        assert c_claim(db,seed(),"claim")=={"claimed":False}
        release(item)
        manual=seed(cfg={"manual_download_only":True})
        assert c_claim(db,manual,"claim")["claimed"]
        assert signature(manual)["attempts"]==1
        release(manual)
        print("PASS ordinary scoped claims: real Rust receipt parity, generation/state/attempt fences, pause, concurrent/legacy admission, stale heartbeat")

if __name__=="__main__":
    try: main()
    finally:
        if f.created: subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
