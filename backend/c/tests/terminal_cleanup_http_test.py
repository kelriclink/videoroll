"""HTTP parity and conservative guards; isolated database and temporary files only."""
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import NAMESPACE_OID, uuid5
import json
import subprocess
import sys
import tempfile
import time

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from terminal_cleanup_run_test import seed,state,rust_call,T1
from terminal_youdub_runtime_fixture import BRIDGE, seed_runtime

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
        roots=[base/name for name in ("rust","c","locked","youdub-rust","youdub-c","youdub-rollback","youdub-partial")]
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

        rust_result=compare_youdub(f.RUST,base,roots[3],db)
        c_result=compare_youdub(f.C,base,roots[4],db)
        assert rust_result==c_result,(rust_result,c_result)
        print("PASS Rust/C shared media and real YouDub cleanup, receipt, progress and repeat",flush=True)
        compare_youdub(f.C,base,roots[5],db,fail_commit=True)
        print("PASS C deferred receipt failure and retry without double counting",flush=True)


        compare_youdub(f.C,base,roots[6],db,partial=True)
        print("PASS C partial deletion receipt and retry of remaining directories",flush=True)


def compare_youdub(binary,base,storage,db,fail_commit=False,partial=False):
    keys=seed(storage)
    # seed() gives T1 a manual hold, which correctly blocks native cleanup.
    f.sql(f"UPDATE storage_object_refs SET owner_id='a0000000-0000-4000-8000-000000000002' "
          f"WHERE storage_key='{keys['held']}'")
    flow="b0000000-0000-4000-8000-000000000006"
    job="c0000000-0000-4000-8000-000000000006"
    native=str(uuid5(NAMESPACE_OID,f"VideoRoll-v2-YouDub:{flow}"))
    f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state)
         VALUES('{flow}','{T1}',1,'succeeded');
      INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result)
         VALUES('{job}','{flow}','{T1}','dubbing',1,'fixture-youdub','succeeded',
             jsonb_build_object('engine','youdub','native_id','{native}','video_key','v2/test/output.mp4'));
      UPDATE operation_inbox SET dubbing_source_video_key='src.mp4',
         dubbing_source_srt_key='src.srt',dubbing_output_video_key='v2/test/output.mp4',
         dubbing_model_job_id='{native}',dubbing_model_status='succeeded',dubbing_run_created_at=now()
         WHERE id='{job}'""")
    runtime=base/(storage.name+"-runtime")
    caches,ledger,neighbor,reclaimed=seed_runtime(runtime,native,job)
    ledger_before=ledger.read_bytes()
    extra={"VIDEOROLL_V2_YOUDUB_RUNTIME":str(runtime),
           "VIDEOROLL_V2_YOUDUB_BRIDGE":str(BRIDGE),"VIDEOROLL_V2_YOUDUB_PYTHON":sys.executable}
    if partial:
        prefix_bytes=sum((cache/"fixture").stat().st_blocks*512 for cache in caches[:2])
        wrapper=base/"fail_third.py"
        wrapper.write_text(f"""import runpy, shutil
from pathlib import Path
original=shutil.rmtree
def fail_third(path):
    if Path(path)==Path({str(caches[2])!r}) and not Path(__file__).with_suffix('.retry').exists():
        Path(__file__).with_suffix('.retry').touch()
        raise OSError('injected third deletion failure')
    original(path)
shutil.rmtree=fail_third
runpy.run_path({str(BRIDGE)!r}, run_name='__main__')
""")
        extra["VIDEOROLL_V2_YOUDUB_BRIDGE"]=str(wrapper)
    service=start(binary,base,storage,db,extra=extra)
    event_filter=f"FROM workflow_events WHERE workflow_id='{flow}' AND kind='storage.youdub_cache_cleaned'"
    settings="FROM app_settings WHERE key='orchestrator.storage_resource_cleanup'"
    try:
        if partial:
            status,result=rust_call(service)
            assert status==500,(status,result)
            assert [p.exists() for p in caches]==[False,False,True,True,True]
            assert f.sql("SELECT count(*) "+event_filter)=="0"
            receipt=json.loads(f.sql("SELECT details "+event_filter.replace("cache_cleaned","cache_partial")))
            assert receipt=={"native_id":native,"deleted_dirs":2,"deleted_bytes":prefix_bytes},receipt
            assert json.loads(f.sql("SELECT value_json->'manual_progress' "+settings))["phase"]=="failed"
        if fail_commit:
            f.sql("""CREATE FUNCTION fixture_youdub_receipt_fail() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN RAISE EXCEPTION 'fixture deferred receipt failure'; END; $$;
            CREATE CONSTRAINT TRIGGER fixture_youdub_receipt_fail AFTER INSERT ON workflow_events
            DEFERRABLE INITIALLY DEFERRED FOR EACH ROW WHEN (NEW.kind = 'storage.youdub_cache_cleaned')
            EXECUTE FUNCTION fixture_youdub_receipt_fail()""")
            try:
                status,result=rust_call(service)
                assert status==500,(status,result)
                assert f.sql("SELECT count(*) " + event_filter)=="0"
                assert not any(p.exists() for p in caches)
                failed=json.loads(f.sql("SELECT value_json->'manual_progress' " + settings))
                assert failed["phase"]=="failed" and failed["youdub_cleaned_tasks"]==0,failed
            finally:
                f.sql("DROP TRIGGER fixture_youdub_receipt_fail ON workflow_events; DROP FUNCTION fixture_youdub_receipt_fail()")

        status,result=rust_call(service)
        assert status==200 and result["youdub_cleaned_tasks"]==1,(status,result)
        dirs,bytes_=(0,0) if fail_commit else (len(caches),reclaimed)
        if partial: dirs,bytes_=dirs-2,bytes_-prefix_bytes
        assert result["youdub_deleted_dirs"]==dirs,result
        assert not any(p.exists() for p in caches) and neighbor.read_bytes()==b"keep"
        assert ledger.read_bytes()==ledger_before
        event=json.loads(f.sql("SELECT jsonb_build_object('job_id',job_id,'details',details) " + event_filter))
        assert event=={"job_id":job,"details":{"native_id":native,"deleted_dirs":dirs,"deleted_bytes":bytes_}},event
        progress=json.loads(f.sql("SELECT value_json->'manual_progress' " + settings))
        assert progress["phase"]=="done" and progress["youdub_cleaned_tasks"]==1,progress
        assert progress["youdub_deleted_dirs"]==dirs and progress["youdub_bytes"]==bytes_,progress
        assert result["deleted_bytes"]==progress["deleted_bytes"]+bytes_,(result,progress)
        if not fail_commit and not partial:
            assert result["matched_tasks"]==1 and result["deleted_objects"]==4,result
        after=state(storage,keys)
        status,repeat=rust_call(service)
        assert status==200 and repeat["youdub_cleaned_tasks"]==repeat["youdub_deleted_dirs"]==0,(status,repeat)
        assert f.sql("SELECT count(*) " + event_filter)=="1" and state(storage,keys)==after
        return result,event,after
    finally:
        f.stop(service)


if __name__=="__main__":
    try:main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
