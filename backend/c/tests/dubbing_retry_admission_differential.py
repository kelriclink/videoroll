#!/usr/bin/env python3
"""Ordinary native dubbing retry admission with synthetic historical provider files."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4,uuid5,NAMESPACE_OID,UUID
import source_recovery_differential as f
from download_ordinary_claim_differential import sql,lit
from auto_subtitle_handoff_differential import seed as media_seed,snapshot,DROP

def call(port,t,j,auth=True):
    headers={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/dubbing_jobs/{j}/retry",data=b"ignored",headers=headers,method="POST")
    try:r=urlopen(req,timeout=30)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        try:body=json.loads(raw)
        except ValueError:body=raw.decode(errors="replace")
        return r.status,body

def seed(*,config=None,state="failed",flow_state="failed",quality=None,**opts):
    opts.setdefault("assets",("video_raw","subtitle_srt"))
    t,old=media_seed(flows=((flow_state,"dubbing",state,config if config is not None else {}),),**opts)
    w,j=old[0]
    if quality is not None:
        sql(f"UPDATE vr2_jobs SET result={lit(json.dumps({'quality_review':{'status':quality}}))}::jsonb WHERE id='{j}'")
    return t,w,j

def pin_path(runtime,w):
    return runtime/".videoroll-source-pins"/(str(uuid5(NAMESPACE_OID,"VideoRoll-v2-YouDub:"+w))+".json")

def expect(port,x,expected):
    before=snapshot(x[0]);got=call(port,x[0],x[2])
    assert got==expected,(port,got,expected)
    assert snapshot(x[0])==before

def reject(detail,status=409):
    return status,{"detail":("resource not found: " if status==404 else "conflict: ")+detail}

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-dubbing-retry-") as tmp:
        root=Path(tmp);runtime=root/"runtime";runtime.mkdir();(runtime/".videoroll-source-pins").mkdir()
        control=runtime/"videoroll-control.json"
        # Both API processes are pointed at same synthetic runtime files;
        # no model binary/backend or external service configured.
        orig=f.env_for;f.env_for=lambda root,db:dict(orig(root,db),VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime))
        a=root/"r";b=root/"c";a.mkdir();b.mkdir();rust=c=None
        try:
            rust=f.start(f.RUST,a,db);c=f.start(f.C,b,db);rp,cp=rust[2],c[2]
        finally:f.env_for=orig
        try:
            for config,pin,control_value,provider in (
                ({},None,None,"voxcpm2"),
                ({"dubbing":{"provider":"moss-tts"}},None,'{"tts_provider":"voxcpm2"}',"moss-tts"),
                ({"dubbing":{"tts_provider":"moss-tts"}},None,None,"moss-tts"),
                ({"dubbing":{"provider":None,"tts_provider":"moss-tts"}},None,'{"tts_provider":"voxcpm2"}',"voxcpm2"),
                ({"dubbing":{"provider":"unsupported"}},'{"tts_provider":"moss-tts"}',None,"moss-tts"),
                ({},'{"tts_provider":"moss-tts","tts_provider":"voxcpm2"}',None,"voxcpm2"),
                ({},None,'broken control',"voxcpm2"),
                ({"dubbing":{"provider":"voxcpm2"}},'{"tts_provider":null}',None,"voxcpm2"),
                ({},None,'{"tts_provider":"moss-tts"}',"moss-tts")):
                control.unlink(missing_ok=True)
                if control_value is not None:control.write_text(control_value)
                states=[]
                for port in (rp,cp):
                    x=seed(config=config);t,w,j=x
                    if pin is not None:pin_path(runtime,w).write_text(pin)
                    before=snapshot(t);got=call(port,t,j)
                    assert got[0]==200 and got[1]["status"]=="pending",(config,pin,control_value,port,got)
                    after=snapshot(t);states.append(after)
                    expected={k:v for k,v in config.items() if k not in DROP}
                    expected.update(manual_dub_operation_key=None,auto_dub_p2=True,
                                    dubbing={"enabled":True,"provider":provider},auto_publish=False,auto_publish_platforms=[])
                    assert after["flows"]==before["flows"]+[[2,"running","dubbing",expected]],(got,after,expected)
                    assert after["jobs"]==before["jobs"]+[[2,"dubbing","pending",0,5,{},True]]
                    assert after["task"]==["rendered",None,None,"rust"]
                    assert after["events"]==[["workflow.restarted_from_stage",{"generation":2,"stage":"dubbing"},True]]
                    expect(port,x,got)
                assert states[0]==states[1]
            print("PASS exact UUIDv5 pin precedence, prior provider/alias/control/default, durable new generation and reuse",flush=True)
            control.unlink(missing_ok=True)
            for config,pin,control_value,detail in (
                ({},'not json',None,"YouDub source pin is invalid"),
                ({},'{"tts_provider":"invalid"}',None,"YouDub source pin has an unsupported TTS provider"),
                ({"dubbing":{"provider":"invalid"}},None,None,"workflow has an unsupported YouDub TTS provider"),
                ({},None,'{"tts_provider":"invalid"}',"runtime has an unsupported YouDub TTS provider")):
                control.unlink(missing_ok=True)
                if control_value is not None:control.write_text(control_value)
                for port in (rp,cp):
                    x=seed(config=config)
                    if pin is not None:pin_path(runtime,x[1]).write_text(pin)
                    expect(port,x,reject(detail))
            control.unlink(missing_ok=True)
            # Existing regular pin is authoritative; unsafe symlink and
            # oversized source pin are C-only fail-closed safety scope.
            for symlink in (True,False):
                x=seed();p=pin_path(runtime,x[1])
                if symlink:
                    target=runtime/"symlink-target.json";target.write_text('{"tts_provider":"moss-tts"}');p.symlink_to(target)
                else:p.write_bytes(b" "*((1024*1024)+1))
                expect(cp,x,(500,{"detail":"internal server error"}))
            for port in (rp,cp):
                x=seed(state="succeeded",flow_state="succeeded",quality="needs_review");assert call(port,x[0],x[2])[0]==200
                for state in ("succeeded","pending","running","unknown","canceled"):
                    x=seed(state=state);expect(port,x,reject("only a failed or quality-blocked native dubbing stage is retryable"))
                for opts,detail,status in (
                    ({"owner":"python"},"V2-owned task not found",404),
                    ({"task_state":"canceled"},"task status CANCELED forbids stage restart",409),
                    ({"task_state":"publishing"},"task status PUBLISHING forbids stage restart",409),
                    ({"receipt":("unknown",None)},"a queued, successful or uncertain publication blocks restart; verify external outcome first",409),
                    ({"flow_state":"paused"},"another workflow is active or paused; stop or resume it before restarting",409),
                    ({"flow_state":"unknown"},"uncertain external workflow must be reconciled first",409),
                    ({"flow_state":"running"},"same stage already running with different settings; cannot mutate an active generation",409),
                    ({"assets":("subtitle_srt",)},"stage dubbing requires an existing V2 video_raw asset",409),
                    ({"assets":("video_raw",)},"requested stage needs a translated SRT",409)):
                    # media_seed parameter for task status is state; retry
                    # helper stage state separate, inject parent task value.
                    parent=opts.get("task_state")
                    x=seed(**{k:v for k,v in opts.items() if k!="task_state"})
                    if parent:sql(f"UPDATE tasks SET status={lit(parent)}::task_status WHERE id='{x[0]}'")
                    expect(port,x,reject(detail,status))
                x=seed();assert call(port,x[0],str(uuid4()))==reject("V2 YouDub stage job not found",404)
                assert call(port,x[0],x[2],auth=False)==(401,{"detail":"not authorized"})
            x=seed()
            for t,j in (("bad-id",x[2]),(x[0],"bad-id")):
                rr,cc=call(rp,t,j),call(cp,t,j);assert rr==cc and rr[0]==400,(rr,cc)
            # Render-only/PUBLISHED partial scope cannot fall back to
            # synthesis or append; C-only untouched regression.
            x=seed();e=str(uuid4())
            sql(f"INSERT INTO vr2_render_executions(id,job_id,task_id,workflow_id,state,mode,render_spec)"
                f" VALUES('{e}','{x[2]}','{x[0]}','{x[1]}','failed','dub_burn_in','{{\"fixture\":true}}')")
            before_exec=sql(f"SELECT row_to_json(e)::text FROM render_executions e WHERE id='{e}'")
            expect(rp,x,reject("P2 retry requires intact original audio handoff evidence"))
            expect(cp,x,reject("P2 retry requires intact original audio handoff evidence"))
            assert sql(f"SELECT row_to_json(e)::text FROM render_executions e WHERE id='{e}'")==before_exec
            x=seed();sql(f"UPDATE tasks SET status='published' WHERE id='{x[0]}'")
            expect(rp,x,reject("post-publication dubbing requires one confirmed native Bilibili P1"))
            expect(cp,x,reject("post-publication dubbing requires one confirmed native Bilibili P1"))
            print("PASS provider/error precedence, prior/ownership/receipt/asset/status/fence/query/auth, partial branch safety",flush=True)
            x=seed()
            # Bounded off-reactor filesystem quota may transiently return
            # 503 before admission. Retry only the explicitly busy error.
            def attempt(port):
                for _ in range(20):
                    got=call(port,x[0],x[2])
                    if got!=(503,{"detail":"workdir scanner busy"}):return got
                    time.sleep(.05)
                return got
            with ThreadPoolExecutor(max_workers=6) as pool:results=list(pool.map(attempt,[rp,cp,rp,cp,rp,cp]))
            assert all(q[0]==200 for q in results) and len({q[1]["job_id"] for q in results})==1,results
            assert len(snapshot(x[0])["flows"])==2
            for port in (rp,cp):
                x=seed();before=snapshot(x[0])
                sql(f"""CREATE FUNCTION fail_dub_retry() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.kind='workflow.restarted_from_stage' AND EXISTS(SELECT 1 FROM vr2_workflows
                    WHERE id=NEW.workflow_id AND task_id='{x[0]}') THEN RAISE EXCEPTION 'fixture failure'; END IF;
                    RETURN NEW; END $$; CREATE TRIGGER fail_dub_retry BEFORE INSERT ON workflow_events
                    FOR EACH ROW EXECUTE FUNCTION fail_dub_retry()""")
                assert call(port,x[0],x[2])[0]==500;assert snapshot(x[0])==before
                sql("DROP TRIGGER fail_dub_retry ON workflow_events; DROP FUNCTION fail_dub_retry()")
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print("PASS mixed concurrent once and trigger atomic rollback; no model/Worker/media/publish",flush=True)
        finally:
            if c:f.stop(c)
            if rust:f.stop(rust)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
