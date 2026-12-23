#!/usr/bin/env python3
"""Ordinary fresh YouTube Worker with offline downloader and non-forwarding cover proxy."""
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import threading
from http.server import ThreadingHTTPServer
from uuid import uuid4
import source_recovery_differential as f
from download_ordinary_claim_differential import seed, sql
from download_ordinary_reuse_differential import wait, stop
from downloaded_cover_differential import Proxy

FAKE = """#!/usr/bin/env python3
import json,os,pathlib,shutil,sys,time
args=sys.argv[1:]
if "--version" in args:
    print("2026.01.01");sys.exit(0)
mode=os.environ["MODE"]
with open(os.environ["CALLS"],"a") as log:
    if "-o" not in args:
        log.write("meta\\n")
        if mode=="optional": sys.exit(1)
        print(pathlib.Path(os.environ["INFO"]).read_text());sys.exit(0)
    out=pathlib.Path(args[args.index("-o")+1].replace("%(ext)s","mp4"))
    assert out.is_relative_to(pathlib.Path(os.environ["VIDEOROLL_V2_STORAGE_ROOT"]))
    log.write(out.parent.name+"\\n")
if mode=="fallback" and out.parent.name=="native":
    print("ERROR: Requested format is not available",file=sys.stderr);sys.exit(1)
if mode=="failure":
    print("ERROR: unable to download",file=sys.stderr);sys.exit(1)
if mode=="hold":
    pathlib.Path(os.environ["READY"]).touch()
    for _ in range(250):
        if pathlib.Path(os.environ["RELEASE"]).exists():break
        time.sleep(.1)
    else:sys.exit(2)
src=pathlib.Path(os.environ["MEDIA"])
size=src.stat().st_size
print(f"[download] vr2|{size}|{size}|NA|NA|NA|100%",flush=True)
shutil.copyfile(src,out)
if mode in ("sidecar","wrong","fallback"):
    data=json.loads(pathlib.Path(os.environ["INFO"]).read_text())
    if mode=="wrong":data["id"]="abcdefghijk"
    out.with_suffix(".info.json").write_text(json.dumps(data,ensure_ascii=False))
"""

def setup(root,db,media,mode):
    t,w,j=seed(source="youtube")
    sql(f"UPDATE tasks SET source_url='https://youtu.be/0123456789A',error_code='OLD',error_message='old message' WHERE id='{t}'")
    env=dict(f.env_for(root,db),VIDEOROLL_V2_SUBTITLE_SLOTS="1",VIDEOROLL_V2_YT_DLP=str(root/"fake.py"),
             MODE=mode,MEDIA=str(media),INFO=str(root/"info.json"),CALLS=str(root/(t+".calls")),
             READY=str(root/(t+".ready")),RELEASE=str(root/(t+".release")))
    return (t,w,j),env

def snapshot(entry):
    t,w,j=entry
    val=json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT jsonb_build_array(status,error_code,error_message) FROM tasks WHERE id='{t}'),
      'progress',(SELECT jsonb_build_array(download_stage_bytes,download_stage_total_bytes,download_stage_percent) FROM tasks WHERE id='{t}'),
      'flow',(SELECT jsonb_build_array(state,current_stage) FROM vr2_workflows WHERE id='{w}'),
      'job',(SELECT jsonb_build_object('state',state,'attempts',attempts,'result',result,
        'lease_cleared',lease_token IS NULL AND lease_until IS NULL,'error',last_error) FROM vr2_jobs WHERE id='{j}'),
      'subtitle',(SELECT jsonb_build_object('state',state,'attempts',attempts,'max_attempts',max_attempts,
        'generation',generation,'operation_key',operation_key,'payload',payload)
        FROM vr2_jobs WHERE workflow_id='{w}' AND stage='subtitle'),
      'assets',(SELECT COALESCE(jsonb_agg(jsonb_build_object(
         'kind',a.kind::text,'key',a.storage_key,'sha',a.sha256,'size',a.size_bytes,'duration',a.duration_ms,
         'object',(SELECT jsonb_build_object('sha',checksum_sha256,'size',size_bytes,'state',state)
                   FROM storage_objects WHERE storage_key=a.storage_key),
         'refs',(SELECT count(*) FROM storage_object_refs WHERE storage_key=a.storage_key AND owner_id IN ('{t}'::uuid,'{w}'::uuid)))
       ORDER BY a.kind::text,a.storage_key),'[]'::jsonb) FROM assets a WHERE a.task_id='{t}'),
      'meta',(SELECT jsonb_build_object('id',source_id,'title',title,'description',description,'webpage_url',webpage_url,
                  'duration',duration,'uploader',uploader,'upload_date',upload_date) FROM youtube_video_meta WHERE task_id='{t}'),
      'event',(SELECT details FROM workflow_events WHERE job_id='{j}' AND kind='job.succeeded')
    )"""))
    data=json.dumps(val).replace(t,"TASK").replace(w,"WORKFLOW")
    data=re.sub(r"(cover_youtube_[a-f0-9]{16}_)[a-f0-9]{12}",r"\g<1>RANDOM",data)
    return json.loads(data)

def main():
    proxy=ThreadingHTTPServer(("127.0.0.1",0),Proxy)
    thread=threading.Thread(target=proxy.serve_forever,daemon=True);thread.start()
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-ordinary-download-") as tmp:
            root=Path(tmp);media=root/"fixture.mp4"
            subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=160x90:d=1",
                "-threads","1","-c:v","mpeg4",str(media)],check=True,timeout=20)
            fake=root/"fake.py";fake.write_text(FAKE);fake.chmod(0o700)
            (root/"info.json").write_text(json.dumps({"id":"0123456789A","title":"测试原片","description":"description",
                "duration":1,"uploader":"fixture","thumbnail":"http://i.ytimg.com/blue"},ensure_ascii=False))
            settings=json.dumps({"cookies_enabled":False,"parallel_download_enabled":False,
                                 "proxy":f"http://127.0.0.1:{proxy.server_port}"})
            sql(f"INSERT INTO app_settings(key,value_json) VALUES('youtube.settings','{settings}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
            seed(stage="subtitle",workflow_stage="subtitle",state="running",until="now()+interval '15 minutes'")
            for mode in ("sidecar","fallback","optional","root-checkpoint","backend-checkpoint","uppercase-root","mixed-backend","ambiguous-case","exact-stem","wrong","failure","gc"):
                results=[]
                for backend in ("rust","c"):
                    e,env=setup(root,db,media,mode)
                    if mode=="gc":
                        key=f"v2/raw/{e[0]}/native/source.mp4"
                        digest=hashlib.sha256(media.read_bytes()).hexdigest()
                        sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{key}','{digest}',{media.stat().st_size},'deleting',now())")
                    candidates={"root-checkpoint":["source.mp4"],"backend-checkpoint":["native/source.mp4"],
                        "uppercase-root":["source.MP4"],"mixed-backend":["native-tv-android-web/source.mP4"],
                        "ambiguous-case":["source.mp4","source.MP4"],"exact-stem":["Source.MP4"]}.get(mode,[])
                    for relative in candidates:
                        p=root/f"v2/raw/{e[0]}"/relative
                        p.parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(media,p)
                    if backend=="rust":
                        proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",e[0],"--workflow",e[1]],env=env,
                            stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                        try:wait(lambda:sql(f"SELECT state FROM vr2_jobs WHERE id='{e[2]}'") in ("succeeded","failed"))
                        finally:stop(proc)
                    else:
                        r=subprocess.run([str(f.C),"download-ordinary-run",e[0],e[1]],env=env,capture_output=True,text=True,timeout=40)
                        assert r.returncode==0,r
                    s=snapshot(e);results.append(s)
                    calls=Path(env["CALLS"]).read_text().splitlines() if Path(env["CALLS"]).exists() else []
                    expected={"sidecar":["native"],"fallback":["native","native-tv-android-web"],
                        "optional":["native","meta"],"root-checkpoint":["meta"],"backend-checkpoint":["meta"],
                        "uppercase-root":["meta"],"mixed-backend":["meta"],"ambiguous-case":[],"exact-stem":["native","meta"],
                        "wrong":["native"],"failure":["native"],"gc":["native","meta"]}[mode]
                    assert calls==expected,(mode,backend,calls)
                    if mode in ("wrong","failure","gc","ambiguous-case"):
                        assert s["job"]["state"]=="failed" and s["assets"]==[] and s["subtitle"] is None,s
                        if mode=="gc":
                            assert sql(f"SELECT state FROM storage_objects WHERE storage_key='{key}'")=="deleting"
                            assert s["meta"] is None and not list((root/f"final/{e[0]}").glob("*.jpg")),s
                    else:
                        assert s["job"]["state"]=="succeeded" and s["flow"]==["running","subtitle"],s
                        assert len(s["assets"])==(1 if mode=="optional" else 3),s
                        assert s["progress"][2]==99,s
                        assert s["task"]==["downloaded",None,None],s
                    # Each comparison runs from a fresh task/flow.
                    sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
                assert results[0]==results[1],(mode,results)
                print("PASS fresh ordinary Rust/C",mode,flush=True)
            for mode in ("pause","lease","new-asset"):
                e,env=setup(root,db,media,"hold")
                proc=subprocess.Popen([str(f.C),"download-ordinary-run",e[0],e[1]],env=env,
                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
                try:
                    wait(lambda:Path(env["READY"]).exists())
                    if mode=="pause":
                        sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}') ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
                    elif mode=="lease":
                        sql(f"UPDATE vr2_jobs SET lease_token=gen_random_uuid() WHERE id='{e[2]}'")
                        Path(env["RELEASE"]).touch()
                    else:
                        sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{e[0]}','video_raw','v2/raw/{e[0]}/historical.mp4')")
                        Path(env["RELEASE"]).touch()
                    proc.communicate(timeout=25)
                    s=snapshot(e)
                    assert s["subtitle"] is None and s["event"] is None and s["meta"] is None,s
                    if mode=="pause":
                        assert s["job"]["state"]=="pending" and s["job"]["attempts"]==0,s
                        sql("UPDATE app_settings SET value_json='{\"paused\":false}' WHERE key='workflow.global_pause'")
                    elif mode=="lease":
                        assert s["job"]["state"]=="running" and s["assets"]==[],s
                    else:
                        assert s["job"]["state"]=="failed" and len(s["assets"])==1,s
                finally:
                    if proc.poll() is None:stop(proc)
            # Reuse-only CLI must not claim a missing historical raw.
            e,env=setup(root,db,media,"failure")
            sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES(gen_random_uuid(),'{e[0]}','video_raw','v2/raw/{e[0]}/historical.mp4','{'0'*64}',1)")
            r=subprocess.run([str(f.C),"download-ordinary-reuse",e[0],e[1]],env=env,capture_output=True,text=True,timeout=20)
            assert r.returncode==0 and "settled: no" in r.stdout and not Path(env["CALLS"]).exists()
            assert snapshot(e)["job"]["attempts"]==0
            print("PASS ordinary transfer pause, stale lease, raw asset race and reuse-only missing fence")
    finally:
        proxy.shutdown();proxy.server_close();thread.join(timeout=3)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":main()
