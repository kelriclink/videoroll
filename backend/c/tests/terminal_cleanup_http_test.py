"""HTTP parity and conservative guards; isolated database and temporary files only."""
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import UUID, NAMESPACE_OID, uuid5
import json
import subprocess
import tempfile
import time

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from terminal_cleanup_run_test import seed,state,rust_call,T1

def start(binary,base,storage,db,gate="true",extra=None):
    env=dict(f.env_for(base,db),VIDEOROLL_V2_STORAGE_ROOT=str(storage),
             VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP=gate,**(extra or {}))
    with patch.object(f,"env_for",return_value=env):
        return f.start(binary,base,db)

def no_auth(instance):
    try:
        r=urlopen(Request(f"http://127.0.0.1:{instance[2]}/api/v1/maintenance/storage/cleanup-terminal",
                          method="POST"),timeout=20)
    except HTTPError as err:
        r=err
    with r:return r.status,json.load(r)

def acquire_reference_lock():
    holder=subprocess.Popen(["docker","exec","-e","PGAPPNAME=vr_terminal_lock_fixture",f.CONTAINER,
       "psql","-U","postgres","-q","-v","ON_ERROR_STOP=1","-c",
       "BEGIN; LOCK TABLE assets IN ROW EXCLUSIVE MODE; SELECT pg_sleep(30); ROLLBACK"],
       stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    for _ in range(100):
        ready=f.sql("SELECT count(*) FROM pg_stat_activity WHERE application_name='vr_terminal_lock_fixture' AND wait_event='PgSleep'")
        if ready=="1":return holder
        if holder.poll() is not None:raise RuntimeError("reference lock holder exited")
        time.sleep(.05)
    raise RuntimeError("reference lock did not become ready")

def main():
    with ExitStack() as stack:
        base=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-terminal-http-")))
        db=init(base)
        roots=[base/"rust",base/"c",base/"locked",base/"youdub"]
        for root in roots:root.mkdir()

        keys=seed(roots[0])
        rust=start(f.RUST,base,roots[0],db)
        try:
            rust_status,rust_result=rust_call(rust)
            assert rust_status==200,rust_result
            rust_state=state(roots[0],keys)
        finally:f.stop(rust)

        keys=seed(roots[1])
        disabled=start(f.C,base,roots[1],db,"false")
        try:
            assert no_auth(disabled)[0]==401
            assert rust_call(disabled)[0]==409
            assert (roots[1]/keys["own"]).exists()
        finally:f.stop(disabled)

        c=start(f.C,base,roots[1],db)
        try:
            assert no_auth(c)[0]==401
            f.sql("""INSERT INTO app_settings(key,value_json)
              VALUES('orchestrator.storage_resource_cleanup',
                     jsonb_build_object('lock_owner','test:other','lock_until',to_char(now()+interval '5 minutes','YYYY-MM-DD"T"HH24:MI:SS"Z"')))
              ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json""")
            locked=rust_call(c)
            assert locked[0]==409,locked
            assert (roots[1]/keys["own"]).exists()
            f.sql("DELETE FROM app_settings WHERE key='orchestrator.storage_resource_cleanup'")
            c_status,c_result=rust_call(c)
            assert c_status==200 and c_result==rust_result,(c_status,c_result,rust_result)
            assert state(roots[1],keys)==rust_state
        finally:f.stop(c)
        print("PASS HTTP authentication, gate, lease conflict and Rust/C cleanup parity",flush=True)

        keys=seed(roots[2])
        holder=acquire_reference_lock()
        c=start(f.C,base,roots[2],db)
        rust=start(f.RUST,base,roots[2],db)
        try:
            for service in (rust,c):
                status,result=rust_call(service)
                assert status==200 and result["matched_tasks"]==0,(status,result)
                assert (roots[2]/keys["own"]).exists()
        finally:
            f.stop(c);f.stop(rust)
            f.sql("SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE application_name='vr_terminal_lock_fixture'")
            holder.wait(timeout=5)
        print("PASS Rust/C skip cleanup while reference tables are locked",flush=True)

        keys=seed(roots[3])
        task="a0000000-0000-4000-8000-000000000006"
        flow="b0000000-0000-4000-8000-000000000006"
        job="c0000000-0000-4000-8000-000000000006"
        native=str(uuid5(NAMESPACE_OID,f"VideoRoll-v2-YouDub:{flow}"))
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
             VALUES('{task}','local','own','failed','rust');
          INSERT INTO vr2_workflows(id,task_id,generation,state)
             VALUES('{flow}','{task}',1,'succeeded');
          INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result)
             VALUES('{job}','{flow}','{task}','dubbing',1,'fixture-youdub','succeeded',
                 jsonb_build_object('engine','youdub','native_id','{native}','video_key','v2/test/output.mp4'));
          UPDATE operation_inbox SET dubbing_source_video_key='src.mp4',
             dubbing_source_srt_key='src.srt',dubbing_output_video_key='v2/test/output.mp4',
             dubbing_model_job_id='{native}',dubbing_model_status='succeeded',dubbing_run_created_at=now()
             WHERE id='{job}' """)
        runtime=base/"youdub-runtime";runtime.mkdir()
        c=start(f.C,base,roots[3],db,extra={"VIDEOROLL_V2_YOUDUB_RUNTIME":str(runtime),
             "VIDEOROLL_V2_YOUDUB_BRIDGE":"/bin/false","VIDEOROLL_V2_YOUDUB_PYTHON":"/bin/false"})
        try:
            before=state(roots[3],keys)
            status,result=rust_call(c)
            assert status==501 and "YouDub" in result["detail"],(status,result)
            assert state(roots[3],keys)==before
        finally:f.stop(c)
        print("PASS YouDub guard returns 501 before modifying terminal files",flush=True)

if __name__=="__main__":
    try:main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
