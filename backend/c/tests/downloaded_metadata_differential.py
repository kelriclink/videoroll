#!/usr/bin/env python3
"""Isolated Rust/C downloaded sidecar recovery and durable metadata differential."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
from uuid import uuid4

import source_recovery_differential as f

INFO={
    "id":"0123456789A",
    "title":"\u00a0 标题 😀 \u3000",
    "description":"😀"*30005,
    "uploader":"\u00a0\u3000",
    "channel":"  "+"频道😀"*130+"  ",
    "upload_date":"  "+"1234567890"*4+"  ",
    "duration":61.9,
    "extra":{"z":2,"a":[1,True,"原始值"]}
}
WRONG=dict(INFO,id="abcdefghijk")
OLD={"id":"0123456789A","title":"previous title","description":"previous description","duration":5}
EXPECTED={
    "source_id":"0123456789A","title":"标题 😀","description":INFO["description"],
    "webpage_url":"https://youtu.be/0123456789A","uploader":INFO["channel"].strip()[:256],
    "upload_date":INFO["upload_date"].strip()[:32],"duration":61
}
OLD_ROW=dict(source_id="0123456789A",title=OLD["title"],description=OLD["description"],
             webpage_url="https://youtu.be/0123456789A",uploader=None,upload_date=None,duration=5)

FAKE="""#!/usr/bin/env python3
import json,os,pathlib,subprocess,sys,time
args=sys.argv[1:]
assert "-o" not in args and "--skip-download" in args and "--dump-single-json" in args,args
with open(os.environ["INFO_CALLS"],"a") as log:
    log.write("metadata-only\\n")
mode=os.environ["INFO_MODE"]
if mode=="fail": sys.exit(1)
if mode in ("hold-long","hold-tree","hold-closed"):
    p=subprocess.Popen(["sleep","90"]) if mode=="hold-tree" else None
    pathlib.Path(os.environ["INFO_READY"]).write_text(json.dumps([os.getpid()]+([p.pid] if p else [])))
    if mode=="hold-closed": os.close(1)
    for _ in range(900):
        if pathlib.Path(os.environ["INFO_RELEASE"]).exists(): break
        time.sleep(.1)
    if p: p.terminate();p.wait()
    if mode=="hold-closed": sys.exit(0)
if mode=="hold":
    pathlib.Path(os.environ["INFO_READY"]).touch()
    for _ in range(200):
        if pathlib.Path(os.environ["INFO_RELEASE"]).exists(): break
        time.sleep(.1)
    else: sys.exit(2)
print(pathlib.Path(os.environ["INFO_FIXTURE"]).read_text())
"""

def metadata_row(task):
    return json.loads(f.sql(f"""SELECT jsonb_build_object(
        'source_id',source_id,'title',title,'description',description,'webpage_url',webpage_url,
        'uploader',uploader,'upload_date',upload_date,'duration',duration)
        FROM youtube_video_meta WHERE task_id='{task}'"""))

def metadata_assets(task):
    return json.loads(f.sql(f"""SELECT COALESCE(jsonb_agg(jsonb_build_object(
          'id',a.id,'key',a.storage_key,'sha',a.sha256,'size',a.size_bytes,
          'object',(SELECT jsonb_build_object('sha',checksum_sha256,'size',size_bytes,'state',state)
                    FROM storage_objects WHERE storage_key=a.storage_key),
          'refs',(SELECT count(*) FROM storage_object_refs WHERE owner_type='task' AND owner_id=a.task_id
                    AND role='metadata_json' AND storage_key=a.storage_key))
          ORDER BY a.created_at,a.id),'[]'::jsonb) FROM assets a WHERE a.task_id='{task}' AND a.kind='metadata_json'"""))

def seed_old(root,case):
    task=case["task"]
    key=f"v2/youtube-meta/{task}/old.json"
    path=root/key
    path.parent.mkdir(parents=True,exist_ok=True)
    content=json.dumps(OLD).encode()
    path.write_bytes(content)
    sha=hashlib.sha256(content).hexdigest()
    f.sql(f"""INSERT INTO youtube_video_meta(task_id,source_id,title,description,webpage_url,duration)
              VALUES('{task}','0123456789A','previous title','previous description','https://youtu.be/0123456789A',5);
            INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
              VALUES('{key}','{sha}',{len(content)},'live',now()+interval '2 days');
            INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
              VALUES('{key}','task','{task}','metadata_json');
            INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
              VALUES('{uuid4()}','{task}','metadata_json','{key}','{sha}',{len(content)})""")
    return metadata_assets(task)[0]

def setup(root,db,port,sample,wrong,sha,label,sidecar,mode="valid",raw_mismatch=False,existing_raw=False):
    f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
    case=f.seed(root,sha,sample.stat().st_size,label,object_state="live")
    old=seed_old(root,case)
    assert f.post(port,case,"youtube_download_enqueue")[0]==200
    task=case["task"]
    flow=f.sql(f"SELECT id FROM vr2_workflows WHERE task_id='{task}' AND generation=2")
    job=f.sql(f"SELECT id FROM vr2_jobs WHERE workflow_id='{flow}'")
    path=root/f"v2/raw/{task}/recovery-{flow}/source.mp4"
    path.parent.mkdir(parents=True)
    shutil.copyfile(wrong if raw_mismatch else sample,path)
    if existing_raw:
        target=root/case["key"];target.parent.mkdir(parents=True)
        shutil.copyfile(sample,target)
    info_path=path.with_suffix(".info.json")
    if isinstance(sidecar,dict):
        info_path.write_text(json.dumps(sidecar,ensure_ascii=False,indent=2))
    elif sidecar is not None:
        info_path.write_bytes(sidecar)
    env=dict(f.env_for(root,db),VIDEOROLL_V2_YT_DLP=str(root/"metadata-ytdlp.py"),
             INFO_MODE=mode,INFO_FIXTURE=str(root/("wrong.json" if mode=="wrong" else "info.json")),
             INFO_CALLS=str(root/(task+".metadata-calls")),INFO_READY=str(root/(task+".metadata-ready")),
             INFO_RELEASE=str(root/(task+".metadata-release")))
    return dict(case=case,flow=flow,job=job,info=info_path,old=old,env=env)

def run_c(entry):
    return subprocess.run([str(f.C),"download-recovery-run",entry["case"]["task"],entry["flow"]],
                          env=entry["env"],capture_output=True,text=True,timeout=35)

def run_rust(root,entry):
    job=entry["job"]
    with (root/"metadata-rust.log").open("wb") as log:
        proc=subprocess.Popen([str(f.RUST),"trial-worker","--task",entry["case"]["task"],"--workflow",entry["flow"]],
                               env=entry["env"],stdout=log,stderr=log)
        try:
            for _ in range(180):
                state=f.sql(f"SELECT state||':'||COALESCE(last_error,'') FROM vr2_jobs WHERE id='{job}'")
                if state not in ("pending:","running:"): break
                if proc.poll() is not None: raise AssertionError((root/"metadata-rust.log").read_text()[-3000:])
                time.sleep(.1)
            else: raise AssertionError((root/"metadata-rust.log").read_text()[-3000:])
        finally:
            proc.terminate()
            try: proc.wait(timeout=8)
            except subprocess.TimeoutExpired: proc.kill();proc.wait()

def calls(entry):
    path=Path(entry["env"]["INFO_CALLS"])
    return path.read_text().splitlines() if path.exists() else []

def settled(entry):
    return json.loads(f.sql(f"""SELECT jsonb_build_object('state',state,'attempts',attempts,'error',last_error,
               'released',lease_token IS NULL AND lease_until IS NULL) FROM vr2_jobs WHERE id='{entry["job"]}'"""))

def verify(root,port,entry,new,expected_calls,error_message=None):
    task=entry["case"]["task"]; path=entry["info"]; state=settled(entry)
    assert calls(entry)==["metadata-only"]*expected_calls,calls(entry)
    assert metadata_row(task)==(EXPECTED if new else OLD_ROW)
    assets=metadata_assets(task)
    assert assets[0]==entry["old"],assets
    assert len(assets)==(2 if new else 1),assets
    assert state["released"] and state["attempts"]==1,state
    if error_message:
        assert state["state"]=="pending" and error_message in state["error"],state
        assert not (root/entry["case"]["key"]).exists()
    else:
        assert state["state"]=="succeeded" and (root/entry["case"]["key"]).exists(),state
    if new:
        asset=assets[1]
        data=path.read_bytes(); sha=hashlib.sha256(data).hexdigest()
        assert asset["key"]==str(path.relative_to(root)) and asset["sha"]==sha and asset["size"]==len(data),asset
        assert asset["object"]=={"sha":sha,"size":len(data),"state":"live"} and asset["refs"]==1,asset
        assert json.loads(data)==INFO
        status,view=f.request(port,f"/api/v1/tasks/{task}/youtube_meta")
        assert status==200 and view["title"]=="标题 😀" and view["description"]==INFO["description"][:30000] and view["duration"]==61,(entry["case"]["label"],status,view.get("title"),len(view.get("description","")),view.get("duration"),view.get("detail"))
        return state,asset["sha"],asset["size"]
    return state,None,None

def main():
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="videoroll-downloaded-metadata-") as tmp:
            root=Path(tmp);instances=[]
            try:
                for binary in (f.RUST,f.C): instances.append(f.start(binary,root,db))
                port_r,port_c=(instance[2] for instance in instances)
                fixtures=[root/"good.mp4",root/"wrong.mp4"]
                for path,color in zip(fixtures,("blue","red")):
                    subprocess.run(["ffmpeg","-hide_banner","-nostdin","-loglevel","error","-f","lavfi","-i",
                        f"color=c={color}:s=160x90:r=10","-t","1","-c:v","libx264","-threads","1",
                        "-pix_fmt","yuv420p","-y",str(path)],check=True)
                sha=hashlib.sha256(fixtures[0].read_bytes()).hexdigest()
                (root/"metadata-ytdlp.py").write_text(FAKE); (root/"metadata-ytdlp.py").chmod(0o700)
                (root/"info.json").write_text(json.dumps(INFO,ensure_ascii=False,indent=2))
                (root/"wrong.json").write_text(json.dumps(WRONG,ensure_ascii=False))
                (root/"duplicate.json").write_text('{"id":"abcdefghijk",'+json.dumps(INFO,ensure_ascii=False)[1:])
                (root/"duplicate-wrong.json").write_text(json.dumps(INFO,ensure_ascii=False)[:-1]+',"id":"abcdefghijk"}')
                f.sql("INSERT INTO app_settings(key,value_json) VALUES('youtube.settings',"
                      "'{\"cookies_enabled\":false,\"parallel_download_enabled\":false}')"
                      " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
                for label,sidecar,mode,new,counter,err,raw_bad,existing in [
                    ("valid",INFO,"fail",True,0,None,False,False),
                    ("missing",None,"valid",True,1,None,False,False),
                    ("truncated",b'{"id":',"valid",True,1,None,False,False),
                    ("empty",b'',"valid",True,1,None,False,False),
                    ("unavailable",None,"fail",False,1,None,False,False),
                    ("wrong fallback",None,"wrong",False,1,None,False,False),
                    ("duplicate fallback last valid",None,"duplicate",True,1,None,False,False),
                    ("duplicate fallback last wrong",None,"duplicate-wrong",False,1,None,False,False),
                    ("wrong local",WRONG,"valid",False,0,"metadata ID mismatch",False,False),
                    ("duplicate wrong ID",b'{"id":"0123456789A","title":"valid","id":"abcdefghijk"}',"valid",False,0,"metadata ID mismatch",False,False),
                    ("bad title",dict(INFO,title="  "),"valid",False,0,"metadata title missing",False,False),
                    ("wrong raw bytes",None,"valid",False,1,"differs from historical asset",True,False),
                    ("existing raw",None,"valid",False,0,None,False,True),
                ]:
                    records=[]
                    for backend,port in (("rust",port_r),("c",port_c)):
                        entry=setup(root,db,port_c,*fixtures,sha,backend+" "+label,sidecar,mode,raw_bad,existing)
                        if mode.startswith("duplicate"): entry["env"]["INFO_FIXTURE"]=str(root/(mode+".json"))
                        if backend=="rust": run_rust(root,entry)
                        else:
                            result=run_c(entry)
                            assert result.returncode==0,(label,result.stdout,result.stderr)
                        records.append(verify(root,port,entry,new,counter,err))
                        if backend=="c" and new:
                            assert "settled: no" in run_c(entry).stdout
                            assert len(metadata_assets(entry["case"]["task"]))==2
                            assert calls(entry)==["metadata-only"]*counter
                    assert records[0]==records[1],(label,records)
                    print("PASS downloaded metadata Rust/C",label,flush=True)

                for change in ("lease lost","valid wrong ID appeared"):
                    entry=setup(root,db,port_c,*fixtures,sha,change,None,"hold")
                    task=entry["case"]["task"]
                    proc=subprocess.Popen([str(f.C),"download-recovery-run",task,entry["flow"]],
                                           env=entry["env"],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                    token=str(uuid4())
                    try:
                        for _ in range(100):
                            if Path(entry["env"]["INFO_READY"]).exists(): break
                            assert proc.poll() is None,proc.communicate()
                            time.sleep(.1)
                        else: raise AssertionError("metadata extractor did not start")
                        if change=="lease lost":
                            f.sql(f"UPDATE vr2_jobs SET lease_token='{token}' WHERE id='{entry['job']}'")
                        else:
                            entry["info"].write_text(json.dumps(WRONG))
                        Path(entry["env"]["INFO_RELEASE"]).touch()
                        stdout,stderr=proc.communicate(timeout=20)
                        assert metadata_row(task)==OLD_ROW and metadata_assets(task)==[entry["old"]]
                        assert not (root/entry["case"]["key"]).exists()
                        if change=="lease lost":
                            assert proc.returncode!=0 and not entry["info"].exists(),(stdout,stderr)
                            assert f.sql(f"SELECT lease_token::text FROM vr2_jobs WHERE id='{entry['job']}'")==token
                            f.sql(f"UPDATE vr2_jobs SET lease_until=now()-interval '1 second' WHERE id='{entry['job']}'")
                        else:
                            assert json.loads(entry["info"].read_bytes())==WRONG and settled(entry)["state"]=="pending"
                    finally:
                        Path(entry["env"]["INFO_RELEASE"]).touch()
                        if proc.poll() is None: proc.terminate()
                        try: proc.communicate(timeout=5)
                        except subprocess.TimeoutExpired: proc.kill();proc.communicate()
                print("PASS metadata repair stale token and wrong-ID sidecar race",flush=True)
                # Real worker pauses while metadata-only stdout is blocked, not
                # after the fake extractor is released. C also checks the
                # separate process group and stdout-closed exit wait.
                def waiting(entry,proc):
                    marker=Path(entry["env"]["INFO_READY"])
                    for _ in range(100):
                        if marker.exists() and marker.stat().st_size: return json.loads(marker.read_text())
                        assert proc.poll() is None
                        time.sleep(.1)
                    raise AssertionError("metadata process did not start")
                def dead(pid):
                    stat=Path(f"/proc/{pid}/stat")
                    return not stat.exists() or stat.read_text().rsplit(")",1)[1].split()[0]=="Z"
                def unchanged(entry):
                    task=entry["case"]["task"]
                    assert metadata_row(task)==OLD_ROW and metadata_assets(task)==[entry["old"]]
                    assert not (root/entry["case"]["key"]).exists() and not entry["info"].exists()
                for backend,mode in (("rust","hold-long"),("c","hold-tree"),("c","hold-closed")):
                    entry=setup(root,db,port_c,*fixtures,sha,backend+" "+mode,None,mode)
                    task=entry["case"]["task"]
                    args=[str(f.RUST),"trial-worker","--task",task,"--workflow",entry["flow"]] if backend=="rust" else [str(f.C),"download-recovery-run",task,entry["flow"]]
                    proc=subprocess.Popen(args,env=entry["env"],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                    pids=[]
                    try:
                        pids=waiting(entry,proc)
                        f.sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}')")
                        for _ in range(100):
                            state=settled(entry)
                            if state["state"]=="pending" and state["attempts"]==0 and state["released"]: break
                            time.sleep(.1)
                        else: raise AssertionError((backend,mode,state))
                        unchanged(entry)
                        assert all(dead(pid) for pid in pids),(backend,mode,pids)
                    finally:
                        Path(entry["env"]["INFO_RELEASE"]).touch()
                        if proc.poll() is None: proc.terminate()
                        try: proc.communicate(timeout=5)
                        except subprocess.TimeoutExpired: proc.kill();proc.communicate()
                        for pid in pids:
                            if not dead(pid): os.kill(pid,9)
                        f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
                    print("PASS metadata blocked process cooperative pause",backend,mode,flush=True)
                # Observe a real 30-second lease renewal while no output is
                # produced, then revoke the token; no metadata/raw mutation.
                entry=setup(root,db,port_c,*fixtures,sha,"metadata heartbeat and lost lease",None,"hold-tree")
                task=entry["case"]["task"];job=entry["job"]
                proc=subprocess.Popen([str(f.C),"download-recovery-run",task,entry["flow"]],
                    env=entry["env"],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                pids=[]
                try:
                    pids=waiting(entry,proc)
                    lease_before=f.sql(f"SELECT lease_until::text FROM vr2_jobs WHERE id='{job}'")
                    for _ in range(75):
                        time.sleep(.5)
                        lease_after=f.sql(f"SELECT lease_until::text FROM vr2_jobs WHERE id='{job}'")
                        if lease_before!=lease_after: break
                    else: raise AssertionError("metadata lease not renewed")
                    token=str(uuid4())
                    f.sql(f"UPDATE vr2_jobs SET lease_token='{token}' WHERE id='{job}'")
                    out,err=proc.communicate(timeout=40)
                    assert proc.returncode!=0,(out,err)
                    unchanged(entry)
                    assert all(dead(pid) for pid in pids),pids
                    assert f.sql(f"SELECT lease_token::text FROM vr2_jobs WHERE id='{job}'")==token
                finally:
                    Path(entry["env"]["INFO_RELEASE"]).touch()
                    if proc.poll() is None: proc.terminate()
                    try: proc.communicate(timeout=5)
                    except subprocess.TimeoutExpired: proc.kill();proc.communicate()
                    for pid in pids:
                        if not dead(pid): os.kill(pid,9)
                print("PASS metadata in-flight heartbeat, revoked lease, process group cleanup",flush=True)
                entry=setup(root,db,port_c,*fixtures,sha,"GC fence metadata",INFO,"fail")
                path=entry["info"];data=path.read_bytes();key=str(path.relative_to(root))
                f.sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
                      f" VALUES('{key}','{hashlib.sha256(data).hexdigest()}',{len(data)},'deleting',now())")
                result=run_c(entry)
                assert result.returncode==0 and settled(entry)["state"]=="pending"
                assert not (root/entry["case"]["key"]).exists()
                assert metadata_assets(entry["case"]["task"])==[entry["old"]]
                assert metadata_row(entry["case"]["task"])==OLD_ROW
                print("PASS metadata GC fence / atomic raw and metadata receipt",flush=True)
            finally:
                for instance in reversed(instances): f.stop(instance)
    finally:
        if f.created: subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":
    main()
