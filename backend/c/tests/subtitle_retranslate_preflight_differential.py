#!/usr/bin/env python3
"""Actual original selective retranslation pre-snapshot refusal paths only.
No aligned snapshot read or model, worker, durable admission or media write.
"""
import argparse
from http.client import RemoteDisconnected
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import stop_trace,assert_trace,state

NOT_FOUND=(404,{"detail":"resource not found: V2 task not found"})
TERMINAL=(409,{"detail":"conflict: stopped or published task cannot retranslate"})
BUSY=(409,{"detail":"conflict: original subtitle job still owns the task"})
NO_SNAPSHOT=(409,{"detail":"conflict: no confirmed native aligned translation snapshot; run full translation first"})
INTERNAL=(500,{"detail":"internal server error"})
SENTINEL="do-not-open-retranslate-fixture"

def start_traced(binary,root,db,label):
    with socket.socket() as sock:sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    trace=root/(label+".trace");log=(root/(label+".log")).open("wb")
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f"127.0.0.1:{port}")
    proc=subprocess.Popen(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect,openat,openat2,newfstatat,statx,readlinkat","-o",str(trace),str(binary),"api"],env=env,stdout=log,stderr=log,start_new_session=True)
    inst=(proc,log,port,trace)
    for _ in range(120):
        if proc.poll() is not None:break
        try:
            if f.request(port,"/health")[0]==200:return inst
        except OSError:pass
        time.sleep(.1)
    stop_trace(inst);raise RuntimeError("isolated traced API startup failed: "+label)

def seed(*,owner="rust",adopted=False,status="subtitle_ready",mirror=None,task_time=None,updated=None,asset=False):
    t,w,j=map(str,(uuid4(),uuid4(),uuid4()))
    f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','own','{status}','{owner}')")
    if task_time is not None:f.sql(f"UPDATE tasks SET created_at={f.literal(task_time)} WHERE id='{t}'")
    if updated is not None:f.sql(f"UPDATE tasks SET updated_at={f.literal(updated)} WHERE id='{t}'")
    if adopted:
        f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',1,'succeeded','subtitle');
          INSERT INTO operation_inbox(id,operation_key,status,request_json,workflow_id,task_id,stage,generation,attempt_count,max_attempts,runtime_engine)
            VALUES('{j}','fixture:{j}','succeeded','{{}}','{w}','{t}','subtitle',1,1,5,'rust-v2')""")
    if mirror is not None:
        f.sql(f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key) VALUES(gen_random_uuid(),'{t}','{mirror}','fixture-mirror:{t}')")
    if asset:
        # Deliberately unrelated snapshot path: never matches the original
        # exact task/job namespace, so neither runtime should open it.
        f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{t}','segments_json','sub/{t}/{SENTINEL}.json'),(gen_random_uuid(),'{t}','video_raw','raw/{t}/{SENTINEL}.mp4')")
    return t

def snapshot(t):
    s=state(t)
    s["subtitle_jobs"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(j) ORDER BY id),'[]') FROM subtitle_jobs j WHERE task_id='{t}'"))
    s["refs"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(r) ORDER BY storage_key,role),'[]') FROM storage_object_refs r WHERE owner_id='{t}'"))
    s["source_title"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(s) ORDER BY key),'[]') FROM app_settings s WHERE key='task.title.{t}'"))
    return s

def call(port,t,indices):
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/actions/subtitle_retranslate",
        method="POST",data=json.dumps({"indices":indices}).encode(),
        headers={"x-videoroll-v2-internal-token":f.TOKEN,"Content-Type":"application/json"})
    try:r=urlopen(req,timeout=20)
    except HTTPError as e:r=e
    with r:return r.status,json.load(r)

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-retranslate-preflight-") as tmp:
        root=Path(tmp);count=0
        try:
            db=init(root);rust=start_traced(f.RUST,root,db,"rust");c=start_traced(f.C,root,db,"c")
            def pair(t,expect,*,indices=None,decode_failure=False):
                nonlocal count
                before=snapshot(t);log=root/"rust.log";prior=log.read_text(errors="replace").count("panicked at")
                if indices is None:indices=[1]
                try:x=call(rust[2],t,indices)
                except (RemoteDisconnected,ConnectionResetError):
                    assert decode_failure
                    for _ in range(30):
                        if log.read_text(errors="replace").count("panicked at")>prior:break
                        time.sleep(.1)
                    else:raise AssertionError("no fresh chrono decode panic")
                    x=INTERNAL
                y=call(c[2],t,indices)
                assert x==y==expect,(t,x,y,expect)
                assert snapshot(t)==before,t
                assert f.request(rust[2],"/health")[0]==f.request(c[2],"/health")[0]==200
                count+=1
            pair(str(uuid4()),NOT_FOUND)
            for opts in ({},{"status":"published"},{"mirror":"running"},{"asset":True},{"task_time":"infinity"}):
                pair(seed(owner="python",**opts),NOT_FOUND)
            for owner,adopted in (("rust",False),("python",True)):
                for status in ("canceled","published","publishing"):
                    pair(seed(owner=owner,adopted=adopted,status=status,mirror="running",asset=True),TERMINAL)
                for mirror in ("queued","running"):
                    pair(seed(owner=owner,adopted=adopted,mirror=mirror,asset=True),BUSY)
                for mirror in (None,"failed","succeeded"):
                    pair(seed(owner=owner,adopted=adopted,mirror=mirror,asset=True),NO_SNAPSHOT)
                pair(seed(owner=owner,adopted=adopted),NO_SNAPSHOT,indices=[-1,5001,1])
            for stamp in ("infinity","-infinity","294000-01-01 00:00:00+00"):
                for col in ("task_time","updated"):
                    pair(seed(status="published",mirror="running",asset=True,**{col:stamp}),INTERNAL,decode_failure=True)
            for stamp in ("0001-01-01 00:00:00 BC","10000-01-01 00:00:00+00","262142-12-31 23:59:59.999999+00"):
                pair(seed(task_time=stamp,updated=stamp),NO_SNAPSHOT)
            print("PASS",count,"actual retranslate pre-snapshot original/C refusals; visibility/Chrono precedence, immutable rows",flush=True)
        finally:
            try:
                if c:stop_trace(c);assert_trace(c[3]);assert SENTINEL not in c[3].read_text(errors="replace")
            finally:
                try:
                    if rust:stop_trace(rust);assert_trace(rust[3]);assert SENTINEL not in rust[3].read_text(errors="replace")
                finally:
                    if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
