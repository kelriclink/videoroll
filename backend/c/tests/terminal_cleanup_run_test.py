"""Compare C terminal cleanup core with Rust using private DB and storage."""
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen
import json
import os
import shutil
import subprocess
import tempfile

import source_recovery_differential as f
from bilibili_p2_admission_differential import init

T1="a0000000-0000-4000-8000-000000000001"
T2="a0000000-0000-4000-8000-000000000002"
T3="a0000000-0000-4000-8000-000000000003"
T4="a0000000-0000-4000-8000-000000000004"
T5="a0000000-0000-4000-8000-000000000005"


def create(root,key,data=b"fixture"):
    path=root/key
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(data)


def seed(root):
    f.sql("""TRUNCATE TABLE tasks CASCADE;
        TRUNCATE TABLE storage_objects CASCADE;
        DELETE FROM app_settings WHERE key='orchestrator.storage_resource_cleanup'
            OR starts_with(key,'storage.pending_delete.')""")
    own=f"raw/{T1}/own.dat"
    orphan=f"raw/{T1}/orphan.dat"
    missing=f"sub/{T1}/missing.srt"
    shared=f"raw/{T1}/shared.dat"
    native=f"v2/raw/{T1}/native.dat"
    held=f"v2/sub/{T1}/held.dat"
    active=f"raw/{T3}/active.dat"
    stopped=f"raw/{T4}/stopped.dat"
    pending=f"v2/raw/{T5}/pending.dat"
    for key in (own,orphan,shared,native,held,active,stopped,pending):
        create(root,key)
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES
      ('{T1}','local','own','failed','rust'),('{T2}','local','own','created','rust'),
      ('{T3}','local','own','failed','rust'),('{T4}','local','own','canceled','rust'),
      ('{T5}','local','own','published','rust');
      UPDATE tasks SET stopped_status='rendered' WHERE id='{T4}';
      INSERT INTO assets(id,task_id,kind,storage_key) VALUES
        (gen_random_uuid(),'{T1}','video_raw','{own}'),
        (gen_random_uuid(),'{T1}','video_raw','{shared}'),
        (gen_random_uuid(),'{T2}','video_raw','{shared}'),
        (gen_random_uuid(),'{T3}','video_raw','{active}'),
        (gen_random_uuid(),'{T4}','video_raw','{stopped}');
      INSERT INTO subtitles(id,task_id,format,storage_key) VALUES
        (gen_random_uuid(),'{T1}','srt','{missing}');
      INSERT INTO subtitle_jobs(id,task_id,status) VALUES(gen_random_uuid(),'{T3}','running');
      INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until,manual_hold_until)
      VALUES('{native}','{"a"*64}',7,'live',now(),NULL),
            ('{held}','{"a"*64}',7,'live',now(),now()+interval '1 hour'),
            ('{pending}','{"a"*64}',7,'live',now(),NULL);
      INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
      VALUES('{native}','task','{T1}','fixture'),
            ('{held}','task','{T1}','fixture'),
            ('{pending}','task','{T5}','fixture');
      INSERT INTO publish_batches(id,task_id,state,expected_targets)
      VALUES(gen_random_uuid(),'{T5}','active','[{{"platform":"bilibili","account_id":"fixture"}}]')""")
    return dict(own=own,orphan=orphan,missing=missing,shared=shared,native=native,
                held=held,active=active,stopped=stopped,pending=pending)


def state(root,keys):
    return {
      "files":{name:(root/key).exists() for name,key in keys.items()},
      "assets":f.sql("SELECT string_agg(storage_key,',' ORDER BY storage_key) FROM assets"),
      "subtitles":f.sql("SELECT COALESCE(string_agg(storage_key,',' ORDER BY storage_key),'') FROM subtitles"),
      "objects":f.sql("SELECT string_agg(storage_key||':'||state,',' ORDER BY storage_key) FROM storage_objects"),
      "refs":f.sql("SELECT string_agg(storage_key,',' ORDER BY storage_key) FROM storage_object_refs")
    }


def rust_call(instance):
    try:
        response=urlopen(Request(f"http://127.0.0.1:{instance[2]}/api/v1/maintenance/storage/cleanup-terminal",
            method="POST",headers={"x-videoroll-v2-internal-token":f.TOKEN}),timeout=30)
    except HTTPError as err:
        response=err
    with response:
        return response.status,json.load(response)


def c_call(root,db,gate="true"):
    env=dict(f.env_for(root,db),VIDEOROLL_TEST_DATABASE_URL=db,
             VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP=gate)
    return json.loads(subprocess.check_output([str(f.C.parent/"vr_terminal_cleanup_run_core_test"),str(root)],
                                               env=env,text=True,timeout=60))


def main():
    with ExitStack() as stack:
        base=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-terminal-run-")))
        db=init(base)
        roots=[base/"rust",base/"c"]
        for root in roots:root.mkdir()
        keys=seed(roots[0])
        env=dict(f.env_for(base,db),VIDEOROLL_V2_STORAGE_ROOT=str(roots[0]),
                 VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="true")
        with patch.object(f,"env_for",return_value=env):
            rust=f.start(f.RUST,base,db)
        try:
            status,rust_result=rust_call(rust)
            assert status==200,rust_result
            rust_state=state(roots[0],keys)
        finally:
            f.stop(rust)
        keys2=seed(roots[1])
        disabled=c_call(roots[1],db,"false")
        assert disabled["status"]==409 and all((roots[1]/key).exists() for name,key in keys2.items() if name!="missing"),disabled
        result=c_call(roots[1],db)
        assert result["status"]==200,result
        assert result["body"]==rust_result,(result["body"],rust_result)
        assert state(roots[1],keys2)==rust_state,(state(roots[1],keys2),rust_state)
        assert result["body"]["matched_tasks"]==1 and result["body"]["deleted_objects"]==4,result
        progress=json.loads(f.sql("SELECT value_json->'manual_progress' FROM app_settings WHERE key='orchestrator.storage_resource_cleanup'"))
        assert progress["phase"]=="done",progress
        print("PASS Rust/C terminal legacy, native, missing and orphan resources",flush=True)
        print("PASS shared refs, manual holds, active tasks and pending publication retained",flush=True)
        print("PASS write gate and progress completion",flush=True)


if __name__=="__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
