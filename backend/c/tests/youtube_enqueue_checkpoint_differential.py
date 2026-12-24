#!/usr/bin/env python3
"""Actual enqueue API no-op/refusal, synthetic source on disk.
The final prior C-only regression creates synthetic admission records in
the same disposable DB. No worker, metadata extraction, media download
or external network.
"""
import argparse
from http.client import RemoteDisconnected
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import start_trace,stop_trace,assert_trace,state

SAMPLE=b"synthetic source checkpoint"
NORMAL="2001-01-01T00:00:00.123456Z"
NOT_FOUND=(409,{"detail":{"code":"YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED","message":"YouTube task not found"}})
INELIGIBLE=(409,{"detail":{"code":"YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED","message":"task is not an eligible YouTube automatic download"}})
LEGACY=(409,{"detail":{"code":"YOUTUBE_DOWNLOAD_ENQUEUE_REJECTED","message":"historical download ownership must be reconciled"}})
EXHAUSTED=(409,{"detail":{"code":"YOUTUBE_DOWNLOAD_RETRIES_EXHAUSTED","message":"download failed after bounded retries; inspect task error"}})
UNKNOWN=(409,{"detail":"conflict: download state is uncertain; resolve before retry"})
INTERNAL=(500,{"detail":"internal server error"})

def seed(root,*,owner="rust",source="youtube",status="downloaded",stage="succeeded",asset_time=NORMAL,task_time=NORMAL,updated=NORMAL,legacy=None):
    t,w,j,a=map(str,(uuid4(),uuid4(),uuid4(),uuid4()))
    f.sql(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,created_at,updated_at)
      VALUES('{t}','{source}','https://www.youtube.com/watch?v=abcdefghijk','authorized','{status}','{owner}',{f.literal(task_time)},{f.literal(updated)})""")
    if stage is not None:
        f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',1,'running','download');
        INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,generation,attempt_count,max_attempts,runtime_engine,available_at)
          VALUES('{j}','fixture:{j}','{stage}','{{}}','{w}','{t}','download',1,1,5,'rust-v2',now())""")
    if legacy:
        f.sql(f"INSERT INTO operation_inbox(id,operation_key,status) VALUES(gen_random_uuid(),'youtube-download:{t}','{legacy}')")
    key=f"raw/{t}/fixture.mp4";path=root/key;path.parent.mkdir(parents=True);path.write_bytes(SAMPLE)
    f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES('{a}','{t}','video_raw',{f.literal(key)},{f.literal(asset_time)})")
    return t,path

def stable(task):
    out=state(task)
    out["legacy"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(o) ORDER BY id),'[]') FROM operation_inbox o WHERE operation_key='youtube-download:{task}'"))
    return out

def call(port,task):
    return f.request(port,f"/api/v1/tasks/{task}/actions/youtube_download_enqueue","POST")

def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-enqueue-checkpoint-") as tmp:
        root=Path(tmp);count=0
        try:
            db=init(root);rust=start_trace(root,db);c=f.start(f.C,root,db)
            def pair(case,expected,*,decode_failure=False):
                nonlocal count
                t,path=case;before=stable(t);byte_before=path.read_bytes() if path else None
                log=root/"rust.log";prior=log.read_text(errors="replace").count("panicked at")
                try:x=call(rust[2],t)
                except (RemoteDisconnected,ConnectionResetError):
                    assert decode_failure
                    # SQLx chrono's binary checked range uses a panic for
                    # overflow/infinity. Require fresh panic evidence and
                    # a responsive original API, not a generic transport error.
                    for _ in range(30):
                        if log.read_text(errors="replace").count("panicked at")>prior:break
                        time.sleep(.1)
                    else:raise AssertionError("no fresh chrono decode panic")
                    x=INTERNAL
                y=call(c[2],t)
                assert x==y==expected,(t,x,y,expected)
                assert stable(t)==before and (path.read_bytes() if path else None)==byte_before,t
                assert f.request(rust[2],"/health")[0]==f.request(c[2],"/health")[0]==200
                count+=1
            pair((str(uuid4()),None),NOT_FOUND)
            for extra in ({},{"status":"published"},{"source":"local"},{"legacy":"pending"},{"task_time":"infinity"}):
                pair(seed(root,owner="python",stage=None,**extra),NOT_FOUND)
            for mode in ("pending","queued","processing","unknown"):
                pair(seed(root,legacy=mode),LEGACY)
            pair(seed(root,status="published",legacy="pending"),INELIGIBLE)
            pair(seed(root,source="local"),INELIGIBLE)
            for status in ("publishing","canceled","failed"):
                pair(seed(root,status=status),INELIGIBLE)
            for owner in ("rust","python"):
                for mode in ("pending","running","awaiting","succeeded","unknown","failed"):
                    case=seed(root,owner=owner,stage=mode)
                    expected=(200,{"task_id":case[0],"status":"completed" if mode=="succeeded" else "queued"}) if mode in ("pending","running","awaiting","succeeded") else UNKNOWN if mode=="unknown" else EXHAUSTED
                    pair(case,expected)
            # No serialized date fields in the enqueue receipt. Chrono
            # valid UTC years outside the ordinary RFC3339 range remain okay.
            for stamp in ("0001-01-01T00:00:00Z","9999-12-31T23:59:59.999999Z","10000-01-01T00:00:00Z","0001-01-01 00:00:00 BC","262142-12-31 23:59:59.999999+00"):
                case=seed(root,asset_time=stamp,task_time=stamp,updated=stamp)
                pair(case,(200,{"task_id":case[0],"status":"completed"}))
            for stamp in ("infinity","-infinity","294000-01-01 00:00:00+00"):
                for field in ("task_time","updated","asset_time"):
                    pair(seed(root,**{field:stamp}),INTERNAL,decode_failure=True)
                # V1Task decode precedes terminal/source/legacy rejection.
                pair(seed(root,status="published",legacy="pending",task_time=stamp),INTERNAL,decode_failure=True)
            for mode in ("pending","running","awaiting","failed","unknown"):
                case=seed(root,stage=mode,asset_time="infinity")
                expected=(200,{"task_id":case[0],"status":"queued"}) if mode in ("pending","running","awaiting") else UNKNOWN if mode=="unknown" else EXHAUSTED
                pair(case,expected)
            case=seed(root);t=case[0]
            f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','video_raw','raw/{t}/stale.mp4','-infinity'),(gen_random_uuid(),'{t}','cover_image','cover/{t}/ignored.jpg','infinity')")
            pair(case,(200,{"task_id":t,"status":"completed"}))
            print("PASS",count,"actual enqueue checkpoint no-op/refusal cases, visibility/Chrono precedence, immutable row/file state",flush=True)
            # Reuse the same disposable DB and API for the previous C-only
            # synthetic admission/fence regression, not the shared test DB.
            subprocess.run(["python3","-B","-u",str(Path(__file__).with_name("task_youtube_download_enqueue.py"))],
                env=dict(os.environ,VIDEOROLL_V2_INTERNAL_TOKEN=f.TOKEN,VIDEOROLL_TEST_DB="postgres",
                    VIDEOROLL_TEST_CONTAINER=f.CONTAINER,VIDEOROLL_V2_STORAGE_ROOT=str(root),
                    VIDEOROLL_TEST_V1_BASE=f"http://127.0.0.1:{c[2]}/api/v1"),check=True)
        finally:
            try:
                if c:f.stop(c)
            finally:
                try:
                    if rust:stop_trace(rust);assert_trace(rust[3])
                finally:
                    if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
