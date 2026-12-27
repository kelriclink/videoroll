"""Read-only C YouDub eligibility compared to actual Rust decisions."""
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import patch
from uuid import NAMESPACE_OID, uuid5
import json
import os
import subprocess
import tempfile

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from terminal_cleanup_run_test import rust_call

TASK="a0000000-0000-4000-8000-000000000021"
FLOW="b0000000-0000-4000-8000-000000000021"
JOB="c0000000-0000-4000-8000-000000000021"
ACTIVE="b0000000-0000-4000-8000-000000000022"
OUTPUT=f"v2/dubbing/{TASK}/{JOB}.mp4"
NATIVE=str(uuid5(NAMESPACE_OID,f"VideoRoll-v2-YouDub:{FLOW}"))
OTHER="d0000000-0000-4000-8000-000000000021"

def seed(scenario):
    f.sql("""TRUNCATE TABLE tasks CASCADE; TRUNCATE TABLE storage_objects CASCADE;
             DELETE FROM app_settings WHERE key='orchestrator.storage_resource_cleanup'""")
    native=OTHER if scenario=="wrong_identity" else NATIVE
    status="published" if scenario=="publish_pending" else "canceled" if scenario=="resumable" else "failed"
    owner="python" if scenario=="foreign_owner" else "rust"
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
      VALUES('{TASK}','local','own','{status}','{owner}');
      INSERT INTO vr2_workflows(id,task_id,generation,state) VALUES('{FLOW}','{TASK}',1,'succeeded');
      INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result)
      VALUES('{JOB}','{FLOW}','{TASK}','dubbing',1,'fixture-youdub','succeeded',
         jsonb_build_object('engine','youdub','native_id','{native}','video_key','{OUTPUT}'));
      UPDATE operation_inbox SET dubbing_source_video_key='src.mp4',dubbing_source_srt_key='src.srt',
         dubbing_output_video_key='{OUTPUT}',dubbing_model_job_id='{native}',
         dubbing_model_status='succeeded',dubbing_run_created_at=now() WHERE id='{JOB}'""")
    if scenario=="resumable":
        f.sql(f"UPDATE tasks SET stopped_status='rendered' WHERE id='{TASK}'")
    if scenario=="active_workflow":
        f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state) VALUES('{ACTIVE}','{TASK}',2,'paused')")
    if scenario=="active_subtitle":
        f.sql(f"INSERT INTO subtitle_jobs(id,task_id,status) VALUES(gen_random_uuid(),'{TASK}','running')")
    if scenario in ("task_hold","workflow_hold"):
        key=f"v2/raw/{TASK}/held.mp4"
        typ="task" if scenario=="task_hold" else "workflow"
        owner_id=TASK if typ=="task" else FLOW
        f.sql(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until,manual_hold_until)
           VALUES('{key}','{'a'*64}',5,'live',now(),now()+interval '1 hour');
           INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
           VALUES('{key}','{typ}','{owner_id}','fixture')""")
    if scenario=="publish_pending":
        f.sql(f"""INSERT INTO publish_batches(id,task_id,state,expected_targets)
          VALUES(gen_random_uuid(),'{TASK}','active','[{{"platform":"bilibili","account_id":"fixture"}}]')""")
    if scenario=="event_recorded":
        f.sql(f"""INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)
          VALUES(gen_random_uuid(),'{FLOW}','{JOB}','storage.youdub_cache_cleaned',
             jsonb_build_object('native_id','{native}'))""")

def proof(db):
    env=dict(f.env_for(Path("/tmp"),db),VIDEOROLL_TEST_DATABASE_URL=db)
    return json.loads(subprocess.check_output([str(f.C.parent/"vr_terminal_youdub_proof_core_test")],
                                              env=env,text=True,timeout=20))

def main():
    with ExitStack() as stack:
        base=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-youdub-proof-")))
        storage=base/"storage";storage.mkdir()
        runtime=base/"runtime";runtime.mkdir()
        bridge=base/"fake_bridge.py"
        bridge.write_text("""import json,os,sys
from pathlib import Path
root=Path(os.environ['VIDEOROLL_YOUDUB_RUNTIME'])
assert 'vr-youdub-proof-' in str(root)
assert sys.argv[1]=='--cleanup-completed'
(root/'called').write_text('yes')
print(json.dumps({'eligible':True,'deleted_dirs':0,'deleted_bytes':0}))
""")
        db=init(base)
        env=dict(f.env_for(base,db),VIDEOROLL_V2_STORAGE_ROOT=str(storage),
             VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true",VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime),
             VIDEOROLL_V2_YOUDUB_PYTHON="/usr/bin/python3",VIDEOROLL_V2_YOUDUB_BRIDGE=str(bridge))
        with patch.object(f,"env_for",return_value=env):
            rust=f.start(f.RUST,base,db)
            stack.callback(f.stop,rust)
            c=f.start(f.C,base,db)
            stack.callback(f.stop,c)
        scenarios=("ready","wrong_identity","foreign_owner","resumable","active_workflow",
                   "active_subtitle","task_hold","workflow_hold","publish_pending","event_recorded")
        for scenario in scenarios:
            marker=runtime/"called"
            bodies=[]
            for service in (rust,c):
                seed(scenario)
                marker.unlink(missing_ok=True)
                actual=proof(db)
                assert actual["ok"] and actual["ready"]==(scenario=="ready"),(scenario,actual)
                status,body=rust_call(service)
                assert status==200,(scenario,status,body)
                assert marker.exists()==(scenario=="ready"),(scenario,body,actual)
                assert body["youdub_cleaned_tasks"]==(1 if scenario=="ready" else 0),(scenario,body)
                bodies.append(body)
            assert bodies[0]==bodies[1],(scenario,bodies)
        print("PASS Rust/C YouDub candidate identity, active work, holds and publication rules")

if __name__=="__main__":
    try:main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
