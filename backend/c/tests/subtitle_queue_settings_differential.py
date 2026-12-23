#!/usr/bin/env python3
"""Actual Rust/C download queue setting write, original row + real lease snapshot."""
import json
import pathlib
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write
import subtitle_broker_differential as broker
P="/subtitle/task_queue/settings"
KEY="workflow.youtube_download_concurrency"
PAUSE="workflow.global_pause"
STAMP="2026-01-01T00:00:00Z"
original_env=fixture.env_for
extra={}
def env_for(root,db):
    return dict(original_env(root,db),**extra)
fixture.env_for=env_for
def seed_setting(value,version=7):
    insert=""
    if value is not None:
        data=json.dumps(value,ensure_ascii=False).replace("'","''")
        insert=f"INSERT INTO app_settings(key,value_json,version,updated_at) VALUES('{KEY}','{data}'::jsonb,{version},'{STAMP}');"
    fixture.sql(f"DELETE FROM app_settings WHERE key='{KEY}';"+insert)
def seed_pause(value):
    insert=""
    if value is not None:
        data=json.dumps(value,ensure_ascii=False).replace("'","''")
        insert=f"INSERT INTO app_settings(key,value_json,version) VALUES('{PAUSE}','{data}'::jsonb,8);"
    fixture.sql(f"DELETE FROM app_settings WHERE key='{PAUSE}';"+insert)
def row():
    data=fixture.sql(f"SELECT jsonb_build_object('value',value_json,'version',version,'unchanged',updated_at='{STAMP}')::text FROM app_settings WHERE key='{KEY}'")
    return json.loads(data) if data else None
def other():
    return fixture.sql(f"""SELECT jsonb_build_object('jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j),
        'flows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM pipeline_runs w),
        'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
        'settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a WHERE key<>'{KEY}'))::text""")
def call(port,prefix,headers,body,media="application/json"):
    return write.call(port,prefix+P,"PUT",body,headers,media)
def main():
    global extra
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-queue-settings-diff-") as tmp:
            root=pathlib.Path(tmp)
            broker.seed()
            fixture.sql(f"""INSERT INTO operation_inbox(id,operation_key,status,lease_until)
                VALUES('{uuid4()}','youtube-download:legacy-live','processing',now()+interval '2 days'),
                      ('{uuid4()}','youtube-download:legacy-expired','processing',now()-interval '2 days'),
                      ('{uuid4()}','youtube-download:legacy-pending','pending',NULL),
                      ('{uuid4()}','youtube-download:legacy-completed','succeeded',NULL);""")
            seed_pause({"paused":True,"reason":"fixture","samples":[{"private":"not-public"}],"count":3})
            variants=[
                ("false",{},1,0,1),
                ("true",{},1,0,1),
                ("1",{"VIDEOROLL_V2_WORKERS":"7","VIDEOROLL_V2_DUBBING_SLOTS":"9",
                    "VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL":"1","VIDEOROLL_V2_DUBBING_CPU_EXTRA":"9"},2,1,7),
                ("true",{"VIDEOROLL_V2_WORKERS":"99","VIDEOROLL_V2_DUBBING_SLOTS":" -1",
                    "VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL":"1","VIDEOROLL_V2_DUBBING_BACKEND":"index-echo"},1,0,32)]
            cases=[
                (None,{"max_concurrent":4},200),
                ({"max_concurrent":"bad","unknown":"replace-entire-row"},{"max_concurrent":1},200),
                ({"max_concurrent":2},{"max_concurrent":16,"ignored":True},200),
                ({"max_concurrent":2},[6],200),
                ({"max_concurrent":2},b'{"max_concurrent":3,"ignored":1,"ignored":2}',200),
                ({"max_concurrent":2},{"max_concurrent":0},400),
                ({"max_concurrent":2},{"max_concurrent":17},400),
                ({"max_concurrent":2},{"max_concurrent":-1},400),
                ({"max_concurrent":2},{"max_concurrent":"3"},422),
                ({"max_concurrent":2},{"max_concurrent":3.0},422),
                ({"max_concurrent":2},{"max_concurrent":True},422),
                ({"max_concurrent":2},{"max_concurrent":None},422),
                ({"max_concurrent":2},{},422),
                ({"max_concurrent":2},[],422),
                ({"max_concurrent":2},[3,4],400),
                ({"max_concurrent":2},[None,4],422),
                ({"max_concurrent":2},True,422),
                ({"max_concurrent":2},b'{"max_concurrent":3,"max_concurrent":4}',422),
                ({"max_concurrent":2},b'{"max_concurrent":3,"max_\\u0063oncurrent":4}',422)]
            for vi,(gate,extra,slots,cpu_extra,workers) in enumerate(variants):
                write.gate=gate
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db))
                    instances.append(read.service(binary,root,db))
                selected=cases if vi==1 else (cases[:2]+cases[5:9]+cases[17:18] if vi==0 else cases[:2])
                before_other=other()
                for ci,(base,payload,expected) in enumerate(selected):
                    if gate=="false" and expected in (200,400):expected=409
                    for ri,bi,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        seed_setting(base);before=row()
                        a=call(instances[ri][2],prefix,headers,payload);arow=row()
                        seed_setting(base)
                        b=call(instances[bi][2],prefix,headers,payload);brow=row()
                        assert a[0]==b[0]==expected,(vi,ci,a,b)
                        if expected!=422 and not isinstance(payload,list): assert a==b,(vi,ci,a,b)
                        assert arow==brow,(vi,ci,arow,brow)
                        if expected==200:
                            assert arow["version"]==(1 if base is None else 7) and arow["unchanged"] is False
                            assert list(arow["value"])==["max_concurrent"]
                            assert a[1]=={"scheduler":"rust-v2","paused":True,"pause_info":{"paused":True,"reason":"fixture","count":3},
                                "dubbing_slots":slots,"dubbing_cpu_extra":cpu_extra,"subtitle_worker_slots":workers,
                                "download_concurrency":arow["value"]["max_concurrent"],"active_downloads":2,"pending_downloads":8}
                        else:assert arow==before
                    print("PASS",vi,ci,expected,flush=True)
                assert before_other==other()
                # Gate and authentication precede mutation; malformed MIME/body/type extraction
                # precedes the gate. Validate state even when the status body differs.
                for ri,bi,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    for i in (ri,bi):
                        seed_setting({"max_concurrent":3});before=row()
                        for payload,media,status in ((b'{',"application/json",400),({"max_concurrent":4},None,415),
                            ({"max_concurrent":4},"application/json; broken",415)):
                            assert call(instances[i][2],prefix,headers,payload,media)[0]==status
                        assert call(instances[i][2],prefix,{},{"max_concurrent":4})[0]==401
                        if not prefix:
                            assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},{"max_concurrent":4})[0]==403
                        assert before==row()
                if vi==1:
                    for pause,expected_pause in [(None,{"paused":False}),({"paused":"true","samples":[]},{"paused":"true"}),
                                                  (["samples","not-samples"],["not-samples"])]:
                        seed_pause(pause);before_other=other()
                        for ri,bi,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                            seed_setting(None);a=call(instances[ri][2],prefix,headers,{"max_concurrent":4});arow=row()
                            seed_setting(None);b=call(instances[bi][2],prefix,headers,{"max_concurrent":4});brow=row()
                            assert a==b and a[0]==200 and a[1]["pause_info"]==expected_pause and a[1]["paused"] is False
                            assert arow==brow
                        assert before_other==other()
                    # Snapshot SQL error after commit does not roll back the setting.
                    seed_pause("scalar-invalid")
                    for ri,bi,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        for i in (ri,bi):
                            seed_setting({"max_concurrent":3})
                            res=call(instances[i][2],prefix,headers,{"max_concurrent":9})
                            assert res[0]==500,(i,res)
                            assert row()["value"]=={"max_concurrent":9} and row()["version"]==7
                    seed_pause({"paused":True,"reason":"fixture","samples":[{"private":"not-public"}],"count":3})
                    # Single UPSERT is last-writer-wins; no partial mixed row.
                    before_other=other()
                    for i,prefix,headers in ((0,"/api/v1",read.API),(1,"",read.HEADER),(2,"/api/v1",read.API),(3,"",read.HEADER)):
                        seed_setting({"max_concurrent":3})
                        with ThreadPoolExecutor(max_workers=2) as pool:
                            replies=list(pool.map(lambda v:call(instances[i][2],prefix,headers,{"max_concurrent":v}),[4,8]))
                        assert all(res[0]==200 and res[1]["download_concurrency"] in (4,8) for res in replies)
                        final=row()
                        assert final["value"]["max_concurrent"] in (4,8) and final["version"]==7
                    assert before_other==other()
                for instance in reversed(instances):fixture.stop(instance)
                instances.clear()
            print("PASS actual dual-entry queue settings write, gate/typed DTO, real lease counts, env/worker config, version, error-after-commit and concurrent updates; no modifications to jobs/workflows/pause")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
