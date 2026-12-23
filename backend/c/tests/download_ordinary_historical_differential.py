#!/usr/bin/env python3
"""Ordinary missing historical raw (not source_recovery generations)."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
from http.server import ThreadingHTTPServer
from uuid import uuid4
import source_recovery_differential as f
from download_ordinary_run_differential import FAKE,setup,snapshot
from download_ordinary_reuse_differential import wait,stop
from downloaded_cover_differential import Proxy
from download_ordinary_claim_differential import seed,sql

def historical(root,db,media,mode="/",*,canonical=False,legacy=False,wrong=False,wrong_size=False,no_sha=False,no_size=False,gc=False,local=False):
    e,env=setup(root,db,media,mode)
    key=f"{'raw' if legacy else 'v2/raw'}/{e[0]}/"+("native/source.mp4" if canonical else "historical.mp4")
    sha=hashlib.sha256(media.read_bytes()).hexdigest()
    stored_sha="NULL" if no_sha else f"'{('0'*64 if wrong else sha.upper())}'"
    asset=str(uuid4());size="NULL" if no_size else media.stat().st_size+(1 if wrong_size else 0)
    if local:sql(f"UPDATE tasks SET source_type='local',source_url=NULL WHERE id='{e[0]}'")
    sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES('{asset}','{e[0]}','video_raw','{key}',{stored_sha},{size})")
    if gc:
        sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{sha}',{size},'deleting',now())")
    return e,env,key,asset

def main():
    proxy=ThreadingHTTPServer(("127.0.0.1",0),Proxy)
    thread=threading.Thread(target=proxy.serve_forever,daemon=True);thread.start()
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-ordinary-historical-") as tmp:
            root=Path(tmp);media=root/"fixture.mp4"
            subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=160x90:d=1",
                "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
            fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
            (root/"info.json").write_text(json.dumps({"id":"0123456789A","title":"历史恢复","description":"fixture",
                "duration":1,"thumbnail":"http://i.ytimg.com/blue"},ensure_ascii=False))
            settings=json.dumps({"cookies_enabled":False,"parallel_download_enabled":False,
                                 "proxy":f"http://127.0.0.1:{proxy.server_port}"})
            sql(f"INSERT INTO app_settings(key,value_json) VALUES('youtube.settings','{settings}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
            seed(stage="subtitle",workflow_stage="subtitle",state="running",until="now()+interval '15 minutes'")
            for label,kwargs in (("valid",{}),("legacy",{"legacy":True}),("canonical",{"canonical":True}),
                ("backend-checkpoint",{}),("bad-sha",{"wrong":True}),("bad-size",{"wrong_size":True}),
                ("no-sha",{"no_sha":True}),("no-size",{"no_size":True}),("local-missing",{"local":True}),("gc",{"gc":True})):
                results=[]
                for backend in ("rust","c"):
                    e,env,key,asset=historical(root,db,media,"sidecar",**kwargs)
                    if label=="backend-checkpoint":
                        p=root/f"v2/raw/{e[0]}/native-tv-android-web/source.mp4"
                        p.parent.mkdir(parents=True);shutil.copyfile(media,p)
                        p.with_suffix(".info.json").write_text((root/"info.json").read_text())
                    if backend=="rust":
                        proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",e[0],"--workflow",e[1]],env=env,
                            stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                        try:wait(lambda:sql(f"SELECT state FROM vr2_jobs WHERE id='{e[2]}'") in ("succeeded","failed"))
                        finally:stop(proc)
                    else:
                        run=subprocess.run([str(f.C),"download-ordinary-run",e[0],e[1]],env=env,capture_output=True,text=True,timeout=40)
                        assert run.returncode==0,run
                    s=snapshot(e)
                    calls=Path(env["CALLS"]).read_text().splitlines() if Path(env["CALLS"]).exists() else []
                    assert calls==([] if label in ("no-sha","backend-checkpoint","local-missing") else ["native"]),(label,backend,calls)
                    assert sql(f"SELECT count(*) FROM assets WHERE task_id='{e[0]}' AND kind='video_raw'::asset_kind AND id='{asset}'")=="1"
                    if label in ("valid","legacy","canonical","backend-checkpoint","no-size"):
                        assert s["flow"]==["running","subtitle"] and s["job"]["result"]["storage_key"]==key.replace(e[0],"TASK"),s
                        assert (root/key).read_bytes()==media.read_bytes(),s
                        assert s["job"]["result"]["sha256"]==hashlib.sha256(media.read_bytes()).hexdigest()
                        assert "source" not in s["job"]["result"]
                        raw=next(a for a in s["assets"] if a["kind"]=="video_raw")
                        assert raw["duration"]==1000 and raw["refs"]==1 and raw["sha"].isupper(),raw
                        # With canonical old target C uses isolated staging to
                        # prevent yt-dlp overwriting reappearing historical file.
                        # Only the metadata object's storage pathname differs;
                        # preserve its SHA/size/state/ref checks.
                        if label=="canonical" and backend=="c":
                            s=json.loads(json.dumps(s).replace("/ordinary-restore-WORKFLOW/","/"))
                    else:
                        assert s["job"]["state"]=="failed" and s["subtitle"] is None and len(s["assets"])==1 and s["meta"] is None,s
                        if label!="gc" or backend=="c":assert not (root/key).exists()
                        if label=="gc":
                            assert sql(f"SELECT state FROM storage_objects WHERE storage_key='{key}'")=="deleting"
                    results.append(s)
                    sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
                assert results[0]==results[1],(label,results)
                print("PASS historical Rust/C",label,flush=True)
            for mode in ("reappeared","stale","proof","pause"):
                e,env,key,asset=historical(root,db,media,"hold",canonical=True)
                proc=subprocess.Popen([str(f.C),"download-ordinary-run",e[0],e[1]],env=env,
                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
                try:
                    wait(lambda:Path(env["READY"]).exists())
                    if mode=="reappeared":
                        target=root/key;target.parent.mkdir(parents=True,exist_ok=True);target.write_bytes(b"do-not-overwrite")
                    elif mode=="stale":
                        sql(f"UPDATE vr2_jobs SET lease_token=gen_random_uuid() WHERE id='{e[2]}'")
                    elif mode=="proof":
                        sql(f"UPDATE assets SET sha256=repeat('f',64) WHERE id='{asset}'")
                    else:
                        sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
                    if mode!="pause":Path(env["RELEASE"]).touch()
                    proc.communicate(timeout=25)
                    s=snapshot(e)
                    assert s["subtitle"] is None and s["event"] is None and s["meta"] is None and len(s["assets"])==1,s
                    if mode=="reappeared":
                        assert (root/key).read_bytes()==b"do-not-overwrite" and s["job"]["state"]=="failed",s
                    else:
                        assert not (root/key).exists(),s
                    if mode=="stale":
                        assert s["job"]["state"]=="running" and s["job"]["attempts"]==1,s
                    elif mode=="pause":
                        assert s["job"]["state"]=="pending" and s["job"]["attempts"]==0,s
                        sql("UPDATE app_settings SET value_json='{\"paused\":false}' WHERE key='workflow.global_pause'")
                    else: assert s["job"]["state"]=="failed",s
                finally:
                    if proc.poll() is None:stop(proc)
            print("PASS historical path no-overwrite, stale lease, changed asset proof and pause",flush=True)
    finally:
        proxy.shutdown();proxy.server_close();thread.join(timeout=3)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":main()
