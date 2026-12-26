#!/usr/bin/env python3
"""DB-only precise recovery identity conflict; no actual media or transport.

Use the private owned PG + mount/PID/net/trace wrapper; a scoped original
Rust trial Worker must stop after observing the first durable failure.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import tempfile
import time
from uuid import UUID, uuid4

import source_recovery_differential as f
import dubbing_retry_completion_differential as owned
from manual_dubbing_completion_differential import StartupOwnedPG
from knowledge_canonical_get_differential import PATH, namespace_check
from sau_account_disable_h1_differential import RoleOwner

ERROR = "conflict: historical source identity changed during recovery"
SHA = hashlib.sha256(b"synthetic historical source receipt").hexdigest()
SIZE = len(b"synthetic historical source receipt")
FINGERPRINT = hashlib.sha256(ERROR.encode()).hexdigest()
PAUSE_KEY = "workflow.global_pause"


def seed(root, attempts, *, variant="id", other_mismatch=False):
    case = f.seed(root, SHA, SIZE, "synthetic replaced ID", object_state="live")
    task, old = case["task"], case["asset"]
    flow, job, replacement = [str(uuid4()) for _ in range(3)]
    key = f.literal(case["key"])
    proof = {"source_recovery": {"asset_id": old, "storage_key": case["key"],
        "sha256": SHA, "size_bytes": SIZE, "video_id": "0123456789A"},
        "auto_publish": False, "auto_publish_platforms": [], "auto_dub_p2": False}
    conf = f.literal(json.dumps(proof))
    if other_mismatch:
        # JSON number is required; a string must not be reinterpreted as a
        # qualified identity conflict even with a different raw row.
        proof["source_recovery"]["size_bytes"]=str(SIZE)
        conf=f.literal(json.dumps(proof))
    f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
      VALUES('{flow}','{task}',2,'running','download',{conf}::jsonb);
      INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,state,operation_key,payload,attempts,max_attempts)
      VALUES('{job}','{task}','{flow}',2,'download','pending','vr2:{flow}:download:2','{{}}',{attempts},2);
      INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
      VALUES({key},'workflow','{flow}','video_raw');
      UPDATE tasks SET status='created',error_code=NULL,error_message=NULL WHERE id='{task}'""")
    if variant=="id":
        f.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes,created_at)
          VALUES('{replacement}','{task}','video_raw',{key},'{SHA}',{SIZE},now()+interval '1 second')""")
    elif variant=="missing":
        f.sql(f"DELETE FROM assets WHERE id='{old}'")
    elif variant=="key":
        changed=f.literal(f"v2/raw/{task}/alternate/source.mkv")
        f.sql(f"UPDATE assets SET storage_key={changed} WHERE id='{old}'")
    elif variant=="digest":
        f.sql(f"UPDATE assets SET sha256='{'f'*64}' WHERE id='{old}'")
    elif variant=="size":
        f.sql(f"UPDATE assets SET size_bytes={SIZE+1} WHERE id='{old}'")
    else:raise AssertionError("unknown fixture variant")
    assert old != replacement and not (root / case["key"]).exists()
    case.update(active_flow=flow, active_job=job, replacement=replacement)
    return case


def snapshot(case):
    task, key = case["task"], f.literal(case["key"])
    flow, job = case["active_flow"], case["active_job"]
    return json.loads(f.sql(f"""SELECT jsonb_build_object(
       'task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{task}'),
       'flow',(SELECT to_jsonb(w) FROM vr2_workflows w WHERE id='{flow}'),
       'job',(SELECT to_jsonb(j) FROM vr2_jobs j WHERE id='{job}'),
       'historical_flows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY generation) FROM vr2_workflows w WHERE task_id='{task}' AND id<>'{flow}'),
       'historical_jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j WHERE task_id='{task}' AND id<>'{job}'),
       'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a WHERE task_id='{task}'),
       'objects',(SELECT jsonb_agg(to_jsonb(o) ORDER BY storage_key) FROM storage_objects o WHERE storage_key={key}),
       'refs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_id,role) FROM storage_object_refs r WHERE storage_key={key} OR owner_id='{task}'),
       'workdirs',(SELECT jsonb_agg(to_jsonb(d) ORDER BY path_key) FROM storage_workdirs d WHERE task_id='{task}'),
       'publish',(SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p WHERE task_id='{task}'),
       'events',(SELECT coalesce(jsonb_agg(jsonb_build_object('job_id',e.job_id,'kind',e.kind,'details',e.details) ORDER BY e.created_at,e.id),'[]') FROM workflow_events e JOIN vr2_workflows w ON w.id=e.workflow_id WHERE w.task_id='{task}'),
       'delay',(SELECT EXTRACT(EPOCH FROM available_at-updated_at)::bigint FROM vr2_jobs WHERE id='{job}'))"""))


def run_worker(root,db,binary,case,command,target=None,expected_code=None):
    task,flow=case["task"],case["active_flow"]
    args=([str(binary),"trial-worker","--task",task,"--workflow",flow]
          if binary==f.RUST else [str(binary),command,task,flow])
    # No real provider or media executable is available. Exact owned role
    # traces prove no external process or network connection.
    env=f.env_for(root,db)
    env.update(PATH=PATH,LC_ALL="C",VIDEOROLL_V2_FFMPEG="/bin/false",VIDEOROLL_V2_FFPROBE="/bin/false")
    role=roles.launch(env,args)
    proc=role.instance[0]
    try:
        if binary==f.RUST and target=="pending":
            # First retry is delayed 30s; stop the exact scoped Worker as
            # soon as the durable failure is observed, before another claim.
            deadline=time.monotonic()+15
            while time.monotonic()<deadline:
                current=snapshot(case)
                if (current["job"]["state"]=="pending" and current["job"]["attempts"]==1
                    and current["job"]["last_error"]==ERROR and current["job"]["lease_token"] is None
                    and len(current["events"])==2):
                    break
                time.sleep(.1)
            else:raise AssertionError("Rust retry settlement deadline")
        else:
            code=proc.wait(timeout=20)
            assert code==(expected_code if expected_code is not None else (1 if binary==f.RUST else 0)),(command,code)
    finally:
        roles.finish(role)
    assert not (root / case["key"]).exists() and not (root / "v2").exists()


def settlement(case, before, after, attempts, *, auto_paused=False):
    terminal = attempts == 2 and not auto_paused
    target = "failed" if terminal else "pending"
    for key in ("historical_flows", "historical_jobs", "assets", "objects", "refs", "workdirs", "publish"):
        assert after[key] == before[key], key
    assert after["flow"]["configuration"] == before["flow"]["configuration"]
    assert after["flow"]["state"] == ("failed" if terminal else "running")
    assert after["flow"]["last_error"] == (ERROR if terminal else None)
    assert after["task"]["status"] == ("failed" if terminal else "created")
    assert after["task"]["error_code"] == ("V2_WORKFLOW_FAILED" if terminal else None)
    assert after["task"]["error_message"] == (ERROR if terminal else None)
    job = after["job"]
    assert job["state"] == target and job["attempts"] == attempts-int(auto_paused) and job["max_attempts"] == 2
    assert job["last_error"] == ERROR and job["lease_token"] is None and job["lease_until"] is None
    assert job["result"] is None and job["started_at"] is not None
    assert (job["finished_at"] is not None) == terminal
    assert job["payload"] == before["job"]["payload"]
    assert after["delay"] == (0 if auto_paused else 15 * 2 ** attempts)
    events = after["events"]
    assert len(events) == 2
    claim, failed = events
    assert claim["job_id"] == failed["job_id"] == case["active_job"]
    assert claim["kind"] == "job.claimed" and failed["kind"] == "job.failed_attempt"
    detail = claim["details"]
    assert set(detail) == {"stage", "attempts", "previous_state", "previous_lease_until", "lease_token", "boot_id", "host"}
    assert detail["stage"] == "download" and detail["attempts"] == attempts
    assert detail["previous_state"] == "pending" and detail["previous_lease_until"] is None
    assert str(UUID(detail["lease_token"])) == detail["lease_token"]
    assert isinstance(detail["boot_id"], str) and isinstance(detail["host"], str)
    assert failed["details"] == {"stage": "download", "attempts": attempts, "state": target,
        "auto_paused": auto_paused, "error": ERROR}
    # Each independently seeded runtime must satisfy the original shape;
    # compare the deterministic settlement projection, not clocks/UUIDs.
    return (job["state"], job["attempts"], job["last_error"], after["delay"],
            after["flow"]["state"], after["task"]["status"], failed["details"])


def pause_row():
    values = json.loads(f.sql("SELECT COALESCE(jsonb_agg(to_jsonb(s)),'[]') FROM app_settings s WHERE key='workflow.global_pause'"))
    assert len(values) <= 1
    return values[0] if values else None


def db_epoch():
    return int(f.sql("SELECT extract(epoch FROM clock_timestamp())::bigint"))


def business_digest():
    # Reset only the single fixture-owned setting. Prove all other
    # settings and every synthetic business/ownership/event row unchanged.
    tables = {"tasks":"id","pipeline_runs":"id","operation_inbox":"id",
        "assets":"id","storage_objects":"storage_key",
        "storage_object_refs":"storage_key,owner_type,owner_id,role",
        "storage_workdirs":"path_key","workflow_events":"id",
        "publish_jobs":"id","publish_batches":"id",
        "vr2_bilibili_p2_appends":"publish_job_id","vr2_social_publish_intents":"id"}
    selected = [f"(SELECT COALESCE(jsonb_agg(to_jsonb(x) ORDER BY {order}),'[]'::jsonb) FROM {table} x)"
                for table, order in tables.items()]
    selected.append("(SELECT COALESCE(jsonb_agg(to_jsonb(x) ORDER BY key),'[]'::jsonb) FROM app_settings x WHERE key<>'workflow.global_pause')")
    return f.sql("SELECT encode(sha256(convert_to(jsonb_build_array("+",".join(selected)+")::text,'UTF8')),'hex')")


def set_owned_pause(value):
    assert pause_row() is None
    before = business_digest()
    f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('workflow.global_pause',"+
          f.literal(json.dumps(value))+"::jsonb,1)")
    row = pause_row()
    assert row and row["value_json"] == value and row["version"] == 1
    assert business_digest() == before
    return row


def clear_owned_pause(row):
    assert row is not None and pause_row() == row and row["key"] == PAUSE_KEY
    before = business_digest()
    changed = f.sql("DELETE FROM app_settings s WHERE key='workflow.global_pause' AND to_jsonb(s)="+
                    f.literal(json.dumps(row))+"::jsonb RETURNING key")
    assert changed == PAUSE_KEY and pause_row() is None
    assert business_digest() == before


def verify_single_sample(case):
    row = pause_row()
    assert row and row["version"] == 1
    value = row["value_json"]
    assert set(value) == {"paused","samples"} and value["paused"] is False
    assert len(value["samples"]) == 1
    sample = value["samples"][0]
    assert set(sample) == {"stage","fingerprint","task","at"}
    assert sample["stage"] == "download" and sample["task"] == case["task"] and sample["fingerprint"] == FINGERPRINT
    assert isinstance(sample["at"], int) and abs(db_epoch()-sample["at"]) <= 300
    return row


def exercise(root, db):
    # Fresh disposable database has no pause row. Each independent trial
    # starts from that baseline, not the previous runtime's sample.
    assert pause_row() is None
    prior_tasks = []
    for previous in (0, 1):
        outcomes = []
        for binary in (f.RUST, f.C):
            assert pause_row() is None
            case = seed(root, previous)
            before = snapshot(case)
            run_worker(root, db, binary, case, "download-recovery-run",
                       "pending" if previous == 0 else "failed")
            after = snapshot(case)
            outcomes.append(settlement(case, before, after, previous+1))
            prior_tasks.append(case["task"])
            clear_owned_pause(verify_single_sample(case))
        assert outcomes[0] == outcomes[1]
        print("PASS actual replaced-ID recovery", "retry" if previous == 0 else "terminal", flush=True)

    # Seed only two recent, matching samples from already independently
    # exercised synthetic tasks. The real Rust/C Worker third failure at
    # final attempt must auto-pause instead of failing workflow/task.
    assert len(set(prior_tasks)) == 4
    outcomes = []
    for binary in (f.RUST, f.C):
        case = seed(root, 1)
        assert case["task"] not in prior_tasks
        now = db_epoch()
        set_owned_pause({"paused":False,"samples":[{"stage":"download","fingerprint":FINGERPRINT,
            "task":task,"at":now} for task in prior_tasks[:2]]})
        before = snapshot(case)
        run_worker(root, db, binary, case, "download-recovery-run", "pending")
        after = snapshot(case)
        outcomes.append(settlement(case, before, after, 2, auto_paused=True))
        row = pause_row()
        assert row and row["version"] == 2
        value = row["value_json"]
        assert set(value) == {"paused","source","stage","count","window_seconds","triggered_at"}
        assert value["paused"] is True and value["source"] == "repeated_error"
        assert value["stage"] == "download" and value["count"] == 3 and value["window_seconds"] == 300
        assert isinstance(value["triggered_at"], int) and abs(db_epoch()-value["triggered_at"]) <= 300
        clear_owned_pause(row)
    assert outcomes[0] == outcomes[1]
    print("PASS actual third distinct recovery failure auto-pauses and preserves attempt", flush=True)

    for variant in ("missing","key","digest","size"):
        outcomes=[]
        for binary in (f.RUST,f.C):
            assert pause_row() is None
            case=seed(root,1,variant=variant)
            before=snapshot(case)
            run_worker(root,db,binary,case,"download-recovery-run","failed")
            outcomes.append(settlement(case,before,snapshot(case),2))
            clear_owned_pause(verify_single_sample(case))
        assert outcomes[0]==outcomes[1]
        print("PASS actual recovery identity",variant,flush=True)

    case = seed(root, 0)
    paused = set_owned_pause({"paused":True,"source":"fixture_manual"})
    before = snapshot(case)
    run_worker(root, db, f.C, case, "download-recovery-run")
    assert snapshot(case) == before and pause_row() == paused
    clear_owned_pause(paused)
    print("PASS held pre-existing pause, no claim or queue change", flush=True)
    for cmd, other in (("download-recovery-checkpoint", False),
                       ("download-recovery-tick", False),
                       ("download-recovery-run", True)):
        case = seed(root, 0, other_mismatch=other)
        before = snapshot(case)
        run_worker(root, db, f.C, case, cmd)
        assert snapshot(case) == before
        print("PASS held", cmd, "other mismatch" if other else "no claim", flush=True)
    # A synthetic trigger changes the recovery proof after the exact claim.
    # The re-read must stop without spending a fabricated failure/retry or
    # entering the transfer path. Leave the live lease to expiry.
    case = seed(root, 0)
    before = snapshot(case)
    flow, job, replacement = case["active_flow"], case["active_job"], case["replacement"]
    f.sql(f"""CREATE FUNCTION fixture_recovery_claim_drift() RETURNS trigger LANGUAGE plpgsql AS $$
      BEGIN
        IF NEW.id='{job}'::uuid AND NEW.status='running' AND OLD.status='pending' THEN
          UPDATE pipeline_runs SET request_json=jsonb_set(request_json,'{{source_recovery,asset_id}}',
            to_jsonb('{replacement}'::text)) WHERE id='{flow}'::uuid;
        END IF;
        RETURN NEW;
      END $$;
      CREATE TRIGGER fixture_recovery_claim_drift AFTER UPDATE OF status ON operation_inbox
      FOR EACH ROW EXECUTE FUNCTION fixture_recovery_claim_drift()""")
    try:
        run_worker(root, db, f.C, case, "download-recovery-run", expected_code=1)
    finally:
        f.sql("DROP TRIGGER fixture_recovery_claim_drift ON operation_inbox; DROP FUNCTION fixture_recovery_claim_drift()")
    after = snapshot(case)
    for key in ("task", "historical_flows", "historical_jobs", "assets", "objects", "refs", "workdirs", "publish"):
        assert after[key] == before[key], key
    expected_config = before["flow"]["configuration"]
    expected_config["source_recovery"]["asset_id"] = replacement
    assert after["flow"]["configuration"] == expected_config and after["flow"]["state"] == "running"
    lease = after["job"]
    assert lease["state"] == "running" and lease["attempts"] == 1
    assert lease["lease_token"] and lease["lease_until"] and lease["last_error"] is None and lease["finished_at"] is None
    assert len(after["events"]) == 1 and after["events"][0]["kind"] == "job.claimed"
    assert after["events"][0]["details"]["lease_token"] == lease["lease_token"]
    print("PASS post-claim identity drift leaves exact lease without failure", flush=True)
    assert pause_row() is None
    print("PASS recovery identity: 7 paired retry/terminal/auto-pause settlements, 4 C-only no-claim holds, 1 C drift expiry hold; no media or provider",flush=True)


def main():
    global roles
    parser=argparse.ArgumentParser()
    parser.add_argument("--fixture-netns",action="store_true",required=True)
    parser.add_argument("--parent-netns",required=True)
    parser.add_argument("--rust-sha256",required=True)
    parser.add_argument("--c-sha256",required=True)
    args=parser.parse_args();assert __debug__;owned.identity_vectors()
    for k in ("RUST","C"):
        setattr(f,k,getattr(f,k).resolve(strict=True))
    def hashes():
        for binary,expected in ((f.RUST,args.rust_sha256),(f.C,args.c_sha256)):
            assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",expected)
            with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==expected
    hashes()
    root=Path(tempfile.mkdtemp(prefix="vr-recovery-identity-",dir="/4t")).resolve(strict=True)
    assert root.is_relative_to(Path("/4t")) and root!=Path("/4t")
    identity=owned.identity(root)
    env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
    clean=False
    original_sql=f.sql
    try:
        assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
        namespace_check(env,args.parent_netns)
        pg=StartupOwnedPG(root,env)
        roles=RoleOwner(root,pg)
        try:
            pg.init();f.sql=pg.sql
            exercise(root,pg.db)
        finally:
            f.sql=original_sql
            roles.close()
            pg.close();assert pg.inspect() is None
            hashes();clean=True
    finally:
        if clean and owned.identity(root)==identity:
            shutil.rmtree(root);assert not root.exists()
            print("PRIVATE_RECOVERY_IDENTITY_FIXTURE_CLEAN_AND_TRACED",flush=True)
        else:print("HOLD owned private recovery fixture retained",root,flush=True)


if __name__=="__main__":
    main()
