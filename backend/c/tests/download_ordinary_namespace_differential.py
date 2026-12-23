#!/usr/bin/env python3
"""Ordinary registered source namespaces from Rust task_asset_key & uuid 1.29.3."""
import json
from pathlib import Path
import subprocess
import tempfile
import threading
from http.server import ThreadingHTTPServer
from uuid import uuid4

import source_recovery_differential as f
from download_ordinary_claim_differential import sql,seed
from download_ordinary_next_differential import setting,events
from download_ordinary_tick_differential import tick,rust_run
from download_ordinary_reuse_differential import item,snap
from download_ordinary_run_differential import FAKE,snapshot
from download_ordinary_historical_differential import historical
from downloaded_cover_differential import Proxy

def key_for(prefix, task, shape="canonical"):
    owner={"canonical":task,"simple":task.replace("-",""),
           "braced":"{"+task+"}","urn":"URN:UUID:"+task.upper()}[shape]
    return prefix+"/"+owner+"/source.mp4"

def relocate(root,row,key,*,move=True):
    old=root/row["key"]
    if move:
        new=root/key
        new.parent.mkdir(parents=True,exist_ok=True)
        old.rename(new)
    sql(f"UPDATE assets SET storage_key={f.literal(key)} WHERE id='{row['asset']}'")
    row["key"]=key

def main():
    proxy=ThreadingHTTPServer(("127.0.0.1",0),Proxy)
    threading.Thread(target=proxy.serve_forever,daemon=True).start()
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-ordinary-namespaces-") as tmp:
            root=Path(tmp);media=root/"fixture.mp4"
            subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=32x32:d=1",
                "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
            fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
            (root/"info.json").write_text(json.dumps({"id":"0123456789A","title":"fixture",
                "duration":1,"thumbnail":"http://i.ytimg.com/blue"}))
            setting("youtube.settings",{"cookies_enabled":False,"parallel_download_enabled":False,
                                       "proxy":f"http://127.0.0.1:{proxy.server_port}"})
            setting("workflow.youtube_download_concurrency",{"max_concurrent":1})
            seed(stage="subtitle",workflow_stage="subtitle",state="running",until="now()+interval '15 minutes'")
            env=dict(f.env_for(root,db),VIDEOROLL_V2_SUBTITLE_SLOTS="1")
            # Actual Rust & next-claimed C Worker use identical proof, asset,
            # duration, raw receipt & next stage for recognized task-owned keys.
            for prefix,shape in (("final","canonical"),("meta","simple"),("sub","braced"),
                                 ("work","urn"),("log","canonical"),("dub","canonical"),
                                 ("v2/render","canonical"),("v2/artifacts","simple"),
                                 ("v2/sub","braced"),("v2/dubbing","urn"),
                                 ("v2/youtube-meta","canonical"),("v2/subtitles","canonical")):
                results=[]
                for backend in ("rust","c"):
                    row=item(root,media)
                    key=key_for(prefix,row["task"],shape)
                    relocate(root,row,key)
                    e=(row["task"],row["flow"],row["job"])
                    if backend=="rust":rust_run(e,env)
                    else:tick(env,True,True)
                    s=snap(row)
                    assert s["flow"]==["running","subtitle"] and events(e)==1
                    # UUID form can appear in path instead of canonical task;
                    # snapshot helper normalizes canonical UUIDs only.
                    owner=key.split("/")[-2]
                    s=json.loads(json.dumps(s).replace(owner,"OWNER").replace(
                         key_for(prefix,"TASK",shape).split("/")[-2],"OWNER"))
                    results.append(s)
                    assert (root/key).read_bytes()==media.read_bytes()
                assert results[0]==results[1],(prefix,shape,results)
                print("PASS namespace",prefix,shape,flush=True)
            # Invalid checked_key and recognized owner mismatch, not generic
            # migration deferral, settle original Rust conflict and clear lease.
            for mode in ("legacy-foreign","native-foreign","traversal","unknown-legacy","invalid-legacy-uuid"):
                results=[]
                for backend in ("rust","c"):
                    setting("workflow.global_pause",{"paused":False})
                    row=item(root,media)
                    task=row["task"];e=(task,row["flow"],row["job"])
                    keys={"legacy-foreign":key_for("final",str(uuid4()),"simple"),
                          "native-foreign":key_for("v2/sub",str(uuid4()),"urn"),
                          "traversal":f"raw/{task}/../source.mp4",
                          "unknown-legacy":f"unknown/{task}/source.mp4",
                          "invalid-legacy-uuid":"raw/not-a-uuid/source.mp4"}
                    old=root/row["key"]
                    relocate(root,row,keys[mode],move=False)
                    if backend=="rust":rust_run(e,env)
                    else:tick(env,True,False)
                    s=snapshot(e)
                    assert s["job"]["state"]=="failed" and s["job"]["attempts"]==1 and s["job"]["lease_cleared"]
                    assert s["job"]["error"]=="conflict: source storage key does not belong to task"
                    assert s["subtitle"] is None and events(e)==1 and old.read_bytes()==media.read_bytes()
                    results.append(s["job"])
                assert results[0]==results[1],(mode,results)
            # Alternative namespace restoration registered asset ID stays
            # immutable; downloader still writes canonical task-owned raw.
            for prefix in ("final","v2/render"):
                results=[]
                for backend in ("rust","c"):
                    setting("workflow.global_pause",{"paused":False})
                    e,case_env,old,asset=historical(root,db,media,"sidecar")
                    key=key_for(prefix,e[0])
                    sql(f"UPDATE assets SET storage_key='{key}' WHERE id='{asset}'")
                    if backend=="rust":rust_run(e,case_env)
                    else:tick(case_env,True,True)
                    s=snapshot(e)
                    assert (root/key).read_bytes()==media.read_bytes() and events(e)==1
                    assert sql(f"SELECT count(*) FROM assets WHERE id='{asset}' AND storage_key='{key}'")=="1"
                    assert s["flow"]==["running","subtitle"]
                    results.append(s)
                assert results[0]==results[1],(prefix,results)
            # GC refuses an alternate v2 key; no re-open of deletion fence.
            for backend in ("rust","c"):
                setting("workflow.global_pause",{"paused":False})
                row=item(root,media)
                e=(row["task"],row["flow"],row["job"]);key=key_for("v2/render",e[0])
                relocate(root,row,key)
                sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{row['sha']}',{row['size']},'deleting',now())")
                if backend=="rust":rust_run(e,env)
                else:tick(env,True,False)
                s=snapshot(e)
                assert s["job"]["state"]=="failed" and s["subtitle"] is None
                assert sql(f"SELECT state FROM storage_objects WHERE storage_key='{key}'")=="deleting"
                assert (root/key).read_bytes()==media.read_bytes()
            print("PASS ordinary task-owned namespaces: 12 prefix/forms, 5 invalid conflict cases, 2 historical restorations, native GC fence")
    finally:
        proxy.shutdown();proxy.server_close()
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
