#!/usr/bin/env python3
"""Actual cached synchronous YouTube receipt and shared cached metadata POST.
No extractor, download, worker, external network or new durable record.
"""
import argparse
import hashlib
from http.client import RemoteDisconnected
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from uuid import uuid4

import source_recovery_differential as f
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import stop_trace,assert_trace,state

URL="https://www.youtube.com/watch?v=abcdefghijk"
NORMAL="2001-01-01T00:00:00.123456Z"
RAW=b"synthetic source checkpoint"
COVER=b"synthetic cover"
INFO={"title":"  Fixture title  ","description":"Fixture text","webpage_url":URL,"uploader":"fixture uploader","upload_date":"20250102","duration":61.9}
META=json.dumps(INFO).encode()
VIEW={"title":"Fixture title","description":"Fixture text","webpage_url":URL,"uploader":"fixture uploader","upload_date":"20250102","duration":61}
INTERNAL=(500,{"detail":"internal server error"})
NOT_FOUND=(404,{"detail":"resource not found: V2 task not found"})

def start_traced(binary,root,db,label):
    with socket.socket() as sock:sock.bind(("127.0.0.1",0));port=sock.getsockname()[1]
    trace=root/(label+".trace");log=(root/(label+".log")).open("wb")
    env=dict(f.env_for(root,db),VIDEOROLL_V2_BIND=f"127.0.0.1:{port}")
    proc=subprocess.Popen(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(trace),str(binary),"api"],env=env,stdout=log,stderr=log,start_new_session=True)
    inst=(proc,log,port,trace)
    for _ in range(120):
        if proc.poll() is not None:break
        try:
            if f.request(port,"/health")[0]==200:return inst
        except OSError:pass
        time.sleep(.1)
    stop_trace(inst);raise RuntimeError("isolated traced API startup failed: "+label)

def seed(root,*,owner="rust",adopted=False,status="downloaded",task_time=NORMAL,updated=NORMAL,raw_time=NORMAL,meta_time=NORMAL,cover_time=NORMAL,cover="present",legacy=None):
    t=str(uuid4())
    f.sql(f"""INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner,created_at,updated_at)
      VALUES('{t}','youtube',{f.literal(URL)},'authorized','{status}','{owner}',{f.literal(task_time)},{f.literal(updated)})""")
    if adopted:
        f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES(gen_random_uuid(),'{t}',1,'succeeded','download')")
    if legacy:
        f.sql(f"INSERT INTO operation_inbox(id,operation_key,status) VALUES(gen_random_uuid(),'youtube-download:{t}','{legacy}')")
    paths={};assets={}
    for kind,namespace,bits,stamp in (("video_raw","raw",RAW,raw_time),("metadata_json","meta",META,meta_time),("cover_image","cover",COVER,cover_time)):
        if kind=="cover_image" and cover=="absent":continue
        ident=str(uuid4());key=f"{namespace}/{t}/fixture";path=root/key;path.parent.mkdir(parents=True)
        if kind!="cover_image" or cover=="present":path.write_bytes(bits);paths[kind]=path
        digest=hashlib.sha256(bits).hexdigest();duration=1234 if kind=="video_raw" else None
        f.sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes,duration_ms,created_at)
          VALUES('{ident}','{t}','{kind}',{f.literal(key)},'{digest}',{len(bits)},{duration if duration is not None else 'NULL'},{f.literal(stamp)})""")
        assets[kind]={"id":ident,"kind":kind,"storage_key":key,"sha256":digest,"size_bytes":len(bits),"duration_ms":duration,"created_at":stamp}
    if cover!="present":assets["cover_image"]=None
    return t,paths,assets

def stable(task):
    result=state(task)
    result["title"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(s) ORDER BY key),'[]') FROM app_settings s WHERE key='task.title.{task}'"))
    result["legacy"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(o) ORDER BY id),'[]') FROM operation_inbox o WHERE operation_key='youtube-download:{task}'"))
    result["refs"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(r) ORDER BY storage_key,role),'[]') FROM storage_object_refs r WHERE owner_id='{task}'"))
    result["storage"]=json.loads(f.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(o) ORDER BY storage_key),'[]') FROM storage_objects o WHERE storage_key IN (SELECT storage_key FROM assets WHERE task_id='{task}')"))
    return result

def file_snapshot(root,t):
    return {str(p.relative_to(root)):p.read_bytes() for d in ("raw","meta","cover","v2/youtube-meta") for p in (root/d/t).rglob("*") if p.is_file()}

def call(port,task,action):
    return f.request(port,f"/api/v1/tasks/{task}/actions/{action}","POST")

def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-cached-yt-receipt-") as tmp:
        root=Path(tmp);count=0
        try:
            db=init(root);rust=start_traced(f.RUST,root,db,"rust");c=start_traced(f.C,root,db,"c")
            def pair(case,expected,*,action="youtube_download",decode_failure=False,held=False):
                nonlocal count
                t,_,_=case;before=stable(t);files=file_snapshot(root,t)
                log=root/"rust.log";prior=log.read_text(errors="replace").count("panicked at")
                try:x=call(rust[2],t,action)
                except (RemoteDisconnected,ConnectionResetError):
                    assert decode_failure
                    for _ in range(30):
                        if log.read_text(errors="replace").count("panicked at")>prior:break
                        time.sleep(.1)
                    else:raise AssertionError("no fresh chrono decode panic")
                    x=INTERNAL
                y=call(c[2],t,action)
                if held:
                    assert x[0] in (200,502) and y[0]==503 and "timestamp exceeds qualified conversion bounds" in y[1]["detail"],(x,y)
                else:assert x==y==expected,(t,action,x,y,expected)
                assert stable(t)==before and file_snapshot(root,t)==files,t
                assert f.request(rust[2],"/health")[0]==f.request(c[2],"/health")[0]==200
                count+=1
            def completed(case):
                _,_,a=case
                pair(case,(200,{"metadata":VIEW,"metadata_asset":a["metadata_json"],"video_asset":a["video_raw"],"cover_asset":a["cover_image"]}))
                pair(case,(200,{"metadata":VIEW,"metadata_asset":dict(a["metadata_json"],task_id=case[0])}),action="youtube_meta")
            for cover in ("present","absent","missing"):
                completed(seed(root,cover=cover,raw_time="2001-01-01T00:00:00Z",meta_time="2001-01-01T00:00:00.123Z",cover_time=NORMAL))
            completed(seed(root,status="published"))
            completed(seed(root,owner="python",adopted=True))
            completed(seed(root,raw_time="0001-01-01T00:00:00Z",meta_time="9999-12-31T23:59:59.999999Z",cover_time="2001-01-01T00:00:00.001Z"))
            completed(seed(root,task_time="10000-01-01 00:00:00+00",updated="0001-01-01 00:00:00 BC"))
            case=seed(root);t=case[0]
            f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','video_raw','raw/{t}/stale','-infinity'),(gen_random_uuid(),'{t}','metadata_json','meta/{t}/stale','-infinity'),(gen_random_uuid(),'{t}','cover_image','cover/{t}/stale','-infinity')")
            completed(case)
            pair((str(uuid4()),{},{}),NOT_FOUND)
            pair(seed(root,owner="python"),NOT_FOUND)
            pair(seed(root,owner="python",task_time="infinity",legacy="pending"),NOT_FOUND)
            pair(seed(root,legacy="pending"),(409,{"detail":{"code":"YOUTUBE_DOWNLOAD_IN_PROGRESS","message":"legacy Python YouTube download still owns or may own this operation; reconcile it before Rust execution"}}))
            for stamp in ("infinity","-infinity","294000-01-01 00:00:00+00"):
                for field in ("task_time","updated","raw_time","meta_time","cover_time"):
                    pair(seed(root,**{field:stamp}),INTERNAL,decode_failure=True)
                for field in ("task_time","meta_time"):
                    pair(seed(root,**{field:stamp}),INTERNAL,action="youtube_meta",decode_failure=True)
            for field in ("raw_time","meta_time","cover_time"):
                pair(seed(root,**{field:"10000-01-01 00:00:00+00"}),None,held=True)
            pair(seed(root,meta_time="10000-01-01 00:00:00+00"),None,action="youtube_meta",held=True)
            print("PASS",count,"actual cached YouTube receipt cases; exact typed timestamps, immutable files and DB, explicit extended-date holds",flush=True)
        finally:
            try:
                if c:stop_trace(c);assert_trace(c[3])
            finally:
                try:
                    if rust:stop_trace(rust);assert_trace(rust[3])
                finally:
                    if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
