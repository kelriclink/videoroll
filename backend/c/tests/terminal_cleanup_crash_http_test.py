"""Actual C HTTP crash/rollback recovery in a disposable DB and storage root."""
from contextlib import ExitStack
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest.mock import patch
from urllib.request import Request, urlopen
import json
import subprocess
import tempfile
import time

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from terminal_cleanup_run_test import rust_call

TASK1="a0000000-0000-4000-8000-000000000011"
TASK2="a0000000-0000-4000-8000-000000000012"
KEY1=f"raw/{TASK1}/legacy.dat"
KEY2=f"v2/raw/{TASK2}/native.dat"

def start(binary,base,storage,db,extra=None):
    env=dict(f.env_for(base,db),VIDEOROLL_V2_STORAGE_ROOT=str(storage),
        VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true",**(extra or {}))
    with patch.object(f,"env_for",return_value=env):return f.start(binary,base,db)

def kill_cleanup(instance):
    try:rust_call(instance)
    except Exception:pass
    code=instance[0].wait(timeout=10)
    assert code==-9,code
    f.stop(instance)

def expire():
    f.sql("""UPDATE app_settings SET value_json=jsonb_set(value_json,'{lock_until}',
          to_jsonb('2000-01-01T00:00:00Z'::text))
          WHERE key='orchestrator.storage_resource_cleanup'""")

def main():
    with ExitStack() as stack:
        base=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-terminal-crash-")))
        storage=base/"storage";storage.mkdir()
        db=init(base)
        legacy=storage/KEY1;legacy.parent.mkdir(parents=True)
        legacy.write_bytes(b"legacy-before-commit")
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
           VALUES('{TASK1}','local','own','failed','rust');
           INSERT INTO assets(id,task_id,kind,storage_key)
           VALUES(gen_random_uuid(),'{TASK1}','video_raw','{KEY1}')""")
        offline=f.C.parent/"workdir-cleanup-offline"
        killed=start(offline,base,storage,db,{"VIDEOROLL_TEST_KILL_TERMINAL_STAGED":"1"})
        kill_cleanup(killed)
        assert not legacy.exists()
        assert f.sql(f"SELECT count(*) FROM assets WHERE task_id='{TASK1}'")=="1"
        backup=list((storage/".videoroll-terminal-cleanup").glob("*/content"))
        assert len(backup)==1 and backup[0].read_bytes()==b"legacy-before-commit"
        legacy.write_bytes(b"new-file")
        expire()
        c=start(f.C,base,storage,db)
        stack.callback(f.stop,c)
        status,result=rust_call(c)
        assert status==500 and "recovery" in result["detail"],(status,result)
        assert legacy.read_bytes()==b"new-file" and backup[0].read_bytes()==b"legacy-before-commit"
        legacy.unlink()
        f.sql(f"UPDATE tasks SET status='created' WHERE id='{TASK1}'")
        status,result=rust_call(c)
        assert status==200 and result["matched_tasks"]==0,(status,result)
        assert legacy.read_bytes()==b"legacy-before-commit"
        assert f.sql(f"SELECT count(*) FROM assets WHERE task_id='{TASK1}'")=="1"
        print("PASS pre-commit crash, collision refusal and active-task restoration",flush=True)

        f.sql(f"""UPDATE tasks SET status='failed' WHERE id='{TASK1}';
          CREATE FUNCTION vr_terminal_fixture_fail_delete() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF OLD.task_id='{TASK1}' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN OLD; END $$;
          CREATE TRIGGER vr_terminal_fixture_delete BEFORE DELETE ON assets
          FOR EACH ROW EXECUTE FUNCTION vr_terminal_fixture_fail_delete()""")
        status,result=rust_call(c)
        assert status==500,(status,result)
        assert legacy.read_bytes()==b"legacy-before-commit"
        assert f.sql(f"SELECT count(*) FROM assets WHERE task_id='{TASK1}'")=="1"
        assert not list((storage/".videoroll-terminal-cleanup").glob("*/content"))
        f.sql(f"""DROP TRIGGER vr_terminal_fixture_delete ON assets;
           DROP FUNCTION vr_terminal_fixture_fail_delete();
           UPDATE tasks SET status='created' WHERE id='{TASK1}'""")
        print("PASS database error rolls back and restores staged media",flush=True)

        native=storage/KEY2;native.parent.mkdir(parents=True)
        native.write_bytes(b"native-after-commit")
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
           VALUES('{TASK2}','local','own','failed','rust');
           INSERT INTO assets(id,task_id,kind,storage_key)
           VALUES(gen_random_uuid(),'{TASK2}','video_raw','{KEY2}');
           INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
           VALUES('{KEY2}','{'a'*64}',19,'live',now());
           INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
           VALUES('{KEY2}','task','{TASK2}','fixture')""")
        killed=start(offline,base,storage,db,{"VIDEOROLL_TEST_KILL_TERMINAL_FINALIZE":"1"})
        kill_cleanup(killed)
        assert not native.exists()
        assert f.sql(f"SELECT state FROM storage_objects WHERE storage_key='{KEY2}'")=="deleted"
        assert f.sql(f"SELECT count(*) FROM assets WHERE task_id='{TASK2}'")=="0"
        backup=list((storage/".videoroll-terminal-cleanup").glob("*/content"))
        assert len(backup)==1 and backup[0].read_bytes()==b"native-after-commit"
        f.sql(f"UPDATE tasks SET status='created' WHERE id='{TASK2}'")
        expire()
        status,result=rust_call(c)
        assert status==200 and result["matched_tasks"]==0,(status,result)
        assert native.read_bytes()==b"native-after-commit"
        assert f.sql(f"SELECT state FROM storage_objects WHERE storage_key='{KEY2}'")=="deleted"
        print("PASS post-commit crash conservatively restores native media",flush=True)

        task3="a0000000-0000-4000-8000-000000000013"
        key3=f"raw/{task3}/concurrent.dat"
        file3=storage/key3;file3.parent.mkdir(parents=True)
        file3.write_bytes(b"concurrent")
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
           VALUES('{task3}','local','own','failed','rust');
           INSERT INTO assets(id,task_id,kind,storage_key)
           VALUES(gen_random_uuid(),'{task3}','video_raw','{key3}')""")
        delayed=start(offline,base,storage,db,{"VIDEOROLL_TEST_DELAY_TERMINAL_STAGE":"1"})
        try:
            with ThreadPoolExecutor(max_workers=1) as pool:
                future=pool.submit(rust_call,delayed)
                deadline=time.monotonic()+10
                while not list((storage/".videoroll-terminal-cleanup").glob("*/content")):
                    assert time.monotonic()<deadline
                    time.sleep(.05)
                conflict=rust_call(c)
                assert conflict[0]==409,conflict
                status,result=future.result(timeout=20)
                assert status==200 and result["deleted_objects"]==1,(status,result)
                assert not file3.exists()
        finally:f.stop(delayed)
        print("PASS shared lease excludes concurrent cleanup while a file is staged",flush=True)

        task4="a0000000-0000-4000-8000-000000000014"
        key4=f"raw/{task4}/replacement.dat"
        file4=storage/key4;file4.parent.mkdir(parents=True)
        file4.write_bytes(b"original-before-replacement")
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
           VALUES('{task4}','local','own','failed','rust');
           INSERT INTO assets(id,task_id,kind,storage_key)
           VALUES(gen_random_uuid(),'{task4}','video_raw','{key4}')""")
        delayed=start(offline,base,storage,db,{"VIDEOROLL_TEST_DELAY_TERMINAL_STAGE":"1"})
        try:
            with ThreadPoolExecutor(max_workers=1) as pool:
                future=pool.submit(rust_call,delayed)
                deadline=time.monotonic()+10
                while not list((storage/".videoroll-terminal-cleanup").glob("*/content")):
                    assert time.monotonic()<deadline
                    time.sleep(.05)
                file4.write_bytes(b"new-concurrent-file")
                status,result=future.result(timeout=20)
                assert status==500,(status,result)
            assert file4.read_bytes()==b"new-concurrent-file"
            assert f.sql(f"SELECT count(*) FROM assets WHERE task_id='{task4}'")=="1"
            backup=list((storage/".videoroll-terminal-cleanup").glob("*/content"))
            assert len(backup)==1 and backup[0].read_bytes()==b"original-before-replacement"
        finally:f.stop(delayed)
        file4.unlink()
        f.sql(f"UPDATE tasks SET status='created' WHERE id='{task4}'")
        status,result=rust_call(c)
        assert status==200 and file4.read_bytes()==b"original-before-replacement",(status,result)
        print("PASS replacement during staging prevents database commit and preserves both files",flush=True)

        task5="a0000000-0000-4000-8000-000000000015"
        key5=f"raw/{task5}/cross-device.dat"
        file5=storage/key5;file5.parent.mkdir(parents=True)
        file5.write_bytes(b"cross-device")
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
           VALUES('{task5}','local','own','failed','rust');
           INSERT INTO assets(id,task_id,kind,storage_key)
           VALUES(gen_random_uuid(),'{task5}','video_raw','{key5}')""")
        cross=start(offline,base,storage,db,{"VIDEOROLL_TEST_TERMINAL_CROSS_DEVICE":"1"})
        try:
            status,result=rust_call(cross)
            assert status==200 and result["matched_tasks"]==0,(status,result)
            assert file5.read_bytes()==b"cross-device"
            assert f.sql(f"SELECT count(*) FROM assets WHERE task_id='{task5}'")=="1"
            assert not list((storage/".videoroll-terminal-cleanup").glob("*/content"))
        finally:f.stop(cross)
        print("PASS simulated cross-device rename preserves media and references",flush=True)

if __name__=="__main__":
    try:main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
