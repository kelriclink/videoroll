#!/usr/bin/env python3
"""Manual native dubbing prepublication admission only; synthetic proofs."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4
import source_recovery_differential as f
from download_ordinary_claim_differential import sql,lit
from auto_subtitle_handoff_differential import seed as media_seed,snapshot,DROP,CONFIG

SUB=("succeeded","subtitle","succeeded",{})
def call(port,t,payload=None,*,raw=None,mime="application/json",auth=True):
    body=raw if raw is not None else json.dumps(payload).encode()
    headers={"content-type":mime}
    if auth:headers["x-videoroll-v2-internal-token"]=f.TOKEN
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/actions/dubbing",data=body,headers=headers,method="POST")
    try:r=urlopen(req,timeout=30)
    except HTTPError as e:r=e
    with r:
        data=r.read()
        try:body=json.loads(data)
        except ValueError:body=data.decode(errors="replace")
        return r.status,body

def seed(*,legacy=False,roots=(),config=None,flows=None,**opts):
    opts.setdefault("assets",("video_raw","subtitle_srt"))
    if flows is None:flows=(("succeeded","subtitle","succeeded",config or {}),)
    t,old=media_seed(flows=flows,**opts)
    key=f"raw/{t}/video.mp4" if legacy else f"v2/raw/{t}/source.mp4"
    sql(f"UPDATE assets SET storage_key='{key}' WHERE task_id='{t}' AND kind='video_raw'::asset_kind")
    if legacy:
        data=b"synthetic raw proof only"
        for root in roots:
            p=root/key;p.parent.mkdir(parents=True,exist_ok=True);p.write_bytes(data)
        sql(f"UPDATE assets SET sha256='{hashlib.sha256(data).hexdigest()}',size_bytes={len(data)}"
            f" WHERE task_id='{t}' AND kind='video_raw'::asset_kind")
    sub=old[0][1] if old else str(uuid4())
    return t,{"subtitle_job_id":sub,"subtitle_video_key":key,"operation_key":"fixture:"+str(uuid4())}

def expect(port,t,p,expected):
    before=snapshot(t);got=call(port,t,p)
    assert got==expected,(port,got,expected)
    assert snapshot(t)==before

def reject(detail,status=409):
    return status,{"detail":("invalid input: " if status==400 else "resource not found: " if status==404 else "conflict: ")+detail}

def pair(root,db,mode,runtime,model,codec):
    orig=f.env_for
    def env(path,db):
        e=dict(orig(path,db),VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime),MOSS_TTS_MODEL_DIR=str(model),
                MOSS_TTS_CODEC_DIR=str(codec))
        if mode=="youdub":e.update(VIDEOROLL_V2_YOUDUB_PYTHON=str(runtime/"python"),VIDEOROLL_V2_YOUDUB_BRIDGE=str(runtime/"bridge"))
        if mode=="echo":e.update(VIDEOROLL_V2_DUBBING_BACKEND="index-echo")
        return e
    f.env_for=env
    r=c=None
    try:
        a=root/"r";b=root/"c";a.mkdir();b.mkdir()
        r=f.start(f.RUST,a,db);c=f.start(f.C,b,db)
        return r,c,a,b
    except BaseException:
        if c:f.stop(c)
        if r:f.stop(r)
        raise
    finally:f.env_for=orig

def install_sparse(runtime,model,codec):
    for key in ("backend/app/pipeline.py","submodule/demucs/demucs/api.py","python"):
        p=runtime/key;p.parent.mkdir(parents=True,exist_ok=True);p.write_text("fixture metadata only")
    for parent,count in ((model,4),(codec,2)):
        parent.mkdir()
        for key in ("config.json","model.safetensors.index.json"):
            (parent/key).write_text("{}")
        if count==4:(parent/"chat_template.jinja").write_text("synthetic")
        for n in range(1,count+1):
            with (parent/f"model-{n:05d}-of-{count:05d}.safetensors").open("wb") as s:
                s.truncate(1_000_000_001) # sparse stat-only fixture, no model
    assert sum(x.stat().st_blocks*512 for x in model.iterdir())<1024*1024
    assert sum(x.stat().st_blocks*512 for x in codec.iterdir())<1024*1024

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-manual-dubbing-") as tmp:
        root=Path(tmp);runtime=root/"runtime";runtime.mkdir();model=root/"model";codec=root/"codec"
        off=root/"off";off.mkdir();r,c,a,b=pair(off,db,"off",runtime,model,codec)
        try:
            for port in (r[2],c[2]):
                t,p=seed()
                for patch in ({"preview_only":True},{"voice":"custom"},{"model_path":"invalid"}):
                    expect(port,t,{**p,**patch},reject("only configured full-video native dubbing without legacy previews is supported",400))
                expect(port,t,{**p,"operation_key":"\u2003 "},reject("operation_key must be 1..255 bytes",400))
                expect(port,t,{**p,"operation_key":"x"*256},reject("operation_key must be 1..255 bytes",400))
                expect(port,t,p,(502,{"detail":"upstream temporarily unavailable"}))
                for patch in ({"force_retry":True},{"preview_only":"false"},{"subtitle_job_id":"bad"},{"voice":None}):
                    assert call(port,t,{**p,**patch})[0]==422
                assert call(port,t,raw=b"{")[0]==400
                assert call(port,t,p,mime="text/plain")[0]==415
                assert call(port,t,p,auth=False)==(401,{"detail":"not authorized"})
            print("PASS typed/manual body, no preview/force, disabled runtime/auth",flush=True)
        finally:f.stop(c);f.stop(r)
        on=root/"on";on.mkdir();r,c,a,b=pair(on,db,"youdub",runtime,model,codec);rp,cp=r[2],c[2]
        try:
            for port in (rp,cp):
                t,p=seed()
                expect(port,t,{**p,"model_path":"index-echo:s2st"},reject("Index-Echo is not the selected backend"))
                expect(port,t,{**p,"model_path":"youdub:moss-tts"},reject("MOSS-TTS-v1.5 or its Audio Tokenizer is not installed"))
            # All files are synthetic and sparse; only installed predicate
            # stat is used. No model or executable is invoked.
            install_sparse(runtime,model,codec)
            for chosen,legacy in (("youdub:voxcpm2",False),("youdub:voxcpm2",True),("youdub:moss-tts",False)):
                for port in (rp,cp):
                    t,p=seed(legacy=legacy,roots=(a,b),config=CONFIG)
                    if chosen!="youdub:voxcpm2":p["model_path"]=chosen
                    before=snapshot(t);got=call(port,t,p);assert got[0]==200 and got[1]["status"]=="pending",(chosen,legacy,port,got)
                    after=snapshot(t);cfg={k:v for k,v in CONFIG.items() if k not in DROP}
                    cfg.update(manual_dub_operation_key=p["operation_key"],manual_dub_request={
                        "subtitle_job_id":p["subtitle_job_id"],"source_video_key":p["subtitle_video_key"],"model_path":chosen},
                        auto_dub_p2=True,dubbing={"enabled":True,"provider":"moss-tts" if chosen.endswith("moss-tts") else "voxcpm2"},
                        auto_publish=False,auto_publish_platforms=[])
                    assert after["flows"]==before["flows"]+[[2,"running","dubbing",cfg]],(after,cfg)
                    assert after["jobs"]==before["jobs"]+[[2,"dubbing","pending",0,5,{},True]]
                    assert after["task"]==["rendered",None,None,"rust"]
                    assert after["events"]==[["workflow.restarted_from_stage",{"generation":2,"stage":"dubbing"},True]]
                    expect(port,t,p,got)
                    other="youdub:moss-tts" if chosen.endswith("voxcpm2") else "youdub:voxcpm2"
                    expect(port,t,{**p,"model_path":other},reject("YouDub operation key has been used for a different subtitle or raw video"))
                    # Original existing operation receipt is returned even
                    # after completion/publication; no new generation allowed.
                    sql(f"UPDATE tasks SET status='published' WHERE id='{t}'")
                    expect(port,t,p,got)
            print("PASS native/legacy proof, sparse MOSS metadata gate, exact operation identity/config/history and read-only replay",flush=True)
            for port in (rp,cp):
                t,p=seed();expect(port,t,{**p,"subtitle_job_id":str(uuid4())},reject("completed V2 subtitle job does not belong to this task"))
                expect(port,t,{**p,"subtitle_video_key":"v2/raw/foreign/source.mp4"},reject("YouDub source key must reference the task's V2 raw video"))
                t,p=seed();foreign=f"v2/raw/{uuid4()}/source.mp4"
                sql(f"UPDATE assets SET storage_key='{foreign}' WHERE task_id='{t}' AND kind='video_raw'::asset_kind")
                expect(port,t,{**p,"subtitle_video_key":foreign},reject("storage key does not match task namespace"))
                t,p=seed();sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','video_raw','v2/raw/{t}/new.mp4',now()+interval '1 hour')")
                expect(port,t,p,reject("native YouDub requires the latest original video; source changed"))
                t,p=seed(flows=(SUB,SUB));expect(port,t,p,reject("native YouDub requires the latest completed subtitle job"))
                t,p=seed(legacy=True,roots=(a,b));sql(f"UPDATE assets SET sha256=repeat('f',64) WHERE task_id='{t}' AND kind='video_raw'::asset_kind")
                expect(port,t,p,reject("original asset checksum or size mismatch"))
                t,p=seed(legacy=True,roots=(a,b));sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{p['subtitle_video_key']}',repeat('f',64),1,'live',now()+interval '2 days')")
                expect(port,t,p,reject("original asset registry identity mismatch"))
                t,p=seed(owner="python");expect(port,t,p,reject("V2-owned task not found",404))
                t,p=seed(assets=("video_raw",));expect(port,t,p,reject("requested stage needs a translated SRT"))
                t,p=seed(receipt=("unknown",None));expect(port,t,p,reject("a queued, successful or uncertain publication blocks restart; verify external outcome first"))
                t,p=seed(flows=(SUB,("paused","render","pending",{})));expect(port,t,p,reject("another workflow is active or paused; stop or resume it before restarting"))
            t,p=seed();sql(f"UPDATE tasks SET status='published' WHERE id='{t}'")
            for port in (rp,cp):expect(port,t,p,reject("post-publication dubbing requires one confirmed native Bilibili P1"))
            print("PASS ownership/namespace/latest/legacy bytes+registry/receipt/state guards and missing P1 refusal",flush=True)
            t,p=seed()
            def attempt(port):
                for _ in range(20):
                    got=call(port,t,p)
                    if got!=(503,{"detail":"workdir scanner busy"}):return got
                    time.sleep(.05)
                return got
            with ThreadPoolExecutor(max_workers=6) as pool:rs=list(pool.map(attempt,[rp,cp,rp,cp,rp,cp]))
            assert all(z[0]==200 for z in rs) and len({z[1]["job_id"] for z in rs})==1,rs
            assert len(snapshot(t)["flows"])==2
            for port in (rp,cp):
                t,p=seed();before=snapshot(t)
                sql(f"""CREATE FUNCTION fail_manual_dub() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.kind='workflow.restarted_from_stage' AND EXISTS(SELECT 1 FROM vr2_workflows
                    WHERE id=NEW.workflow_id AND task_id='{t}') THEN RAISE EXCEPTION 'fixture failure'; END IF;
                    RETURN NEW; END $$; CREATE TRIGGER fail_manual_dub BEFORE INSERT ON workflow_events
                    FOR EACH ROW EXECUTE FUNCTION fail_manual_dub()""")
                assert call(port,t,p)[0]==500;assert snapshot(t)==before
                sql("DROP TRIGGER fail_manual_dub ON workflow_events; DROP FUNCTION fail_manual_dub()")
            print("PASS same operation concurrent once, trigger transaction rollback",flush=True)
        finally:f.stop(c);f.stop(r)
        echo=root/"echo";echo.mkdir();r,c,a,b=pair(echo,db,"echo",runtime,model,codec)
        try:
            for port in (r[2],c[2]):
                t,p=seed();expect(port,t,p,reject("YouDub is not the selected backend"))
                p["model_path"]="index-echo:s2st"
                got=call(port,t,p);assert got[0]==200,got
                cfg=snapshot(t)["flows"][-1][3]
                assert cfg["manual_dub_request"]["model_path"]=="index-echo:s2st" and cfg["dubbing"]["provider"]=="voxcpm2"
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print("PASS Echo selected backend DB admission only; no model/Worker/media/publish",flush=True)
        finally:f.stop(c);f.stop(r)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
