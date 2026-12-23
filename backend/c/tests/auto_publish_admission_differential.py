#!/usr/bin/env python3
"""Actual original/C auto-publish admission only, never execute publisher."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4
import source_recovery_differential as f
from download_ordinary_claim_differential import sql,lit
from download_ordinary_next_differential import setting
from auto_subtitle_handoff_differential import seed as media_seed,snapshot,DROP

def call(port,t,query="",auth=True):
    headers={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/actions/auto_publish"+query,
                data=b"ignored",headers=headers,method="POST")
    try:r=urlopen(req,timeout=30)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        try:body=json.loads(raw)
        except ValueError:body=raw.decode(errors="replace")
        return r.status,body

def seed(meta=True,**kw):
    if "assets" not in kw:kw["assets"]=("video_final",)
    t,old=media_seed(**kw)
    if meta:sql(f"UPDATE tasks SET publish_meta_json='{{\"fixture\":true}}',publish_meta_revision=1 WHERE id='{t}'")
    return t,old

def publish_profile(value):
    setting("subtitle.auto_profile",value)

def expect(port,t,expected,query=""):
    before=snapshot(t);actual=call(port,t,query)
    assert actual==expected,(port,actual,expected)
    assert snapshot(t)==before

def rejected(message,status=409):
    return status,{"detail":("invalid input: " if status==400 else "resource not found: " if status==404 else "conflict: ")+message}

def pair(root,db,enabled):
    original=f.env_for
    # Both are API-only. Test-native feature flags do not launch Workers,
    # supply user credentials, configure external endpoints or permit I/O.
    if enabled:
        f.env_for=lambda root,db:dict(original(root,db),VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="true",
            VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="true",VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH="true",
            VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH="true")
    r=c=None
    try:
        a=root/"rust";b=root/"c";a.mkdir();b.mkdir()
        r=f.start(f.RUST,a,db);c=f.start(f.C,b,db)
        return r,c
    except BaseException:
        if c:f.stop(c)
        if r:f.stop(r)
        raise
    finally:f.env_for=original

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-auto-publish-") as tmp:
        root=Path(tmp);off=root/"off";off.mkdir();r,c=pair(off,db,False);rp,cp=r[2],c[2]
        try:
            for profile,expected in (
                ({},(200,{"status":"skipped","detail":"no automatic publishing platforms selected"})),
                ({"auto_publish":False,"auto_publish_platforms":["bilibili"]},(200,{"status":"skipped","detail":"automatic publishing disabled"})),
                ({"auto_publish":False,"auto_publish_platforms":None},rejected("auto_publish_platforms must be an array",400)),
                ({"auto_publish_platforms":["douyin"]},rejected("automatic publish cannot silently drop unfinished Douyin/Xiaohongshu/Kuaishou targets")),
                ({"auto_publish_platforms":["bilibili"]},rejected("native Bilibili publishing disabled")),
                ({"auto_publish_platforms":["bilibili"]*5},rejected("too many auto publish platform targets",400)),
                ({"auto_publish_platforms":[1]},rejected("invalid auto publish platform",400)),
                ({"auto_publish_platforms":[" Bilibili"]},rejected("unknown auto publish platform",400))):
                publish_profile(profile)
                for port in (rp,cp):t,_=seed();expect(port,t,expected)
            print("PASS original raw settings, list validation and disabled native feature gates",flush=True)
        finally:f.stop(c);f.stop(r)
        on=root/"on";on.mkdir();r,c=pair(on,db,True);rp,cp=r[2],c[2]
        try:
            publish_profile({"auto_publish":True,"auto_publish_platforms":["bilibili"]})
            setting("publish.platforms",{"bilibili":False})
            for port in (rp,cp):t,_=seed();expect(port,t,rejected("native Bilibili publishing disabled"))
            setting("publish.platforms",{"bilibili":True})
            for profile,config,assets,meta in (
                ({"auto_publish_platforms":["bilibili","bilibili"]},None,("video_final",),True),
                ({"auto_publish_platforms":["bilibili","douyin"]},{"fixture":True,"source_recovery":{},"after_render_publish":{},
                   "after_render_input":{},"manual_download_only":True,"manual_download_enqueued":True,"parallel_echo":True,
                   "p1_first":True,"subtitle_resume_plan":{"retain":True},"publish":{"bilibili":None}},("video_raw",),False),
                ({"auto_publish_platforms":["bilibili"]},{"auto_publish_platforms":["douyin","kuaishou"],"auto_publish":"not bool"},("video_final",),True),
                ({"auto_publish_platforms":["xiaohongshu"]},["scalar-legacy"],("video_final",),True)):
                publish_profile(profile);states=[]
                for port in (rp,cp):
                    flows=(("failed","render","failed",config),) if config is not None else ()
                    t,old=seed(meta=meta,assets=assets,flows=flows);before=snapshot(t)
                    got=call(port,t);assert got[0]==200,got
                    body=got[1];assert body["status"]=="pending" and body["detail"]=="automatic native publish stage scheduled"
                    after=snapshot(t);states.append(after);gen=len(old)+1
                    raw=config.get("auto_publish_platforms",profile["auto_publish_platforms"]) if isinstance(config,dict) else profile["auto_publish_platforms"]
                    targets=list(dict.fromkeys(raw))
                    if config is None:new={"auto_publish":True,"auto_publish_platforms":targets,"auto_publish_dubbing_job_id":None}
                    elif isinstance(config,dict):
                        new={k:v for k,v in config.items() if k not in DROP|{"after_render_publish","after_render_input"}}
                        new.update(auto_publish=True,auto_publish_platforms=targets,auto_publish_dubbing_job_id=None)
                    else:new=config
                    assert after["flows"]==before["flows"]+[[gen,"running","publish",new]],(after,new)
                    assert after["jobs"]==before["jobs"]+[[gen,"publish","pending",0,1,{},True]]
                    assert after["task"]==["rendered",None,None,"rust"]
                    assert after["events"]==[["workflow.restarted_from_stage",{"generation":gen,"stage":"publish"},True]]
                    expect(port,t,rejected("a queued, successful or uncertain publication blocks restart; verify external outcome first"))
                assert states[0]==states[1]
            print("PASS selected platform order/dedup, raw fallback+metadata, config/ledger and irreversible repeated admission fence",flush=True)
            publish_profile({"auto_publish_platforms":["bilibili"]})
            for opts,expected in (
                ({"state":"published"},(200,{"status":"complete","detail":"task already published"})),
                ({"state":"canceled"},rejected("task already stopped or publishing; no automatic replay")),
                ({"state":"publishing"},rejected("task already stopped or publishing; no automatic replay")),
                ({"assets":()},rejected("stage publish requires an existing V2 video_final asset")),
                ({"meta":False},rejected("manual publication requires validated Bilibili metadata")),
                ({"owner":"python"},rejected("V2 task not found",404)),
                ({"owner":"python","flows":(("failed","render","failed",{}),)},rejected("V2-owned task not found",404)),
                ({"flows":(("paused","render","pending",{}),)},rejected("another workflow is active or paused; stop or resume it before restarting")),
                ({"flows":(("unknown","render","failed",{}),)},rejected("uncertain external workflow must be reconciled first")),
                ({"receipt":("unknown",None)},rejected("a queued, successful or uncertain publication blocks restart; verify external outcome first")),
                ({"receipt":("failed","external")},rejected("a queued, successful or uncertain publication blocks restart; verify external outcome first")),
                ({"flows":(("succeeded","publish","succeeded",{}),)},rejected("a queued, successful or uncertain publication blocks restart; verify external outcome first")),
                ({"flows":(("running","publish","failed",{"auto_publish":True,"auto_publish_platforms":["bilibili"]}),)},rejected("same stage already running with different settings; cannot mutate an active generation"))):
                for port in (rp,cp):t,_=seed(**opts);expect(port,t,expected)
            for port in (rp,cp):
                t,old=seed(flows=(("running","publish","failed",{"auto_publish":True,"auto_publish_platforms":["bilibili"],"auto_publish_dubbing_job_id":None}),))
                expect(port,t,(200,{"status":"failed","job_id":old[0][1],"detail":"automatic native publish stage scheduled"}))
                t,old=seed(flows=(("succeeded","dubbing","succeeded",{}),))
                oldjob=old[0][1];dub=f"v2/fixture/{t}/dub.mp4"
                sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES(gen_random_uuid(),'{t}','video_dubbed','{dub}')")
                sql(f"UPDATE operation_inbox SET dubbing_model_status='succeeded',dubbing_output_video_key='{dub}',"
                    f" dubbing_source_video_key='v2/fixture/{t}/raw',dubbing_source_srt_key='v2/fixture/{t}/srt',"
                    f" dubbing_model_job_id=gen_random_uuid(),dubbing_run_created_at=now() WHERE id='{oldjob}'")
                expect(port,t,rejected("automatic P2 requires the selected successful V2 YouDub job and latest dubbed video"),"?dubbing_job_id="+str(uuid4()))
                # Newer asset blocks old selected dubbing proof.
                newer=str(uuid4());sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES('{newer}','{t}','video_dubbed','{dub}-new',now()+interval '1 minute')")
                expect(port,t,rejected("automatic P2 requires the selected successful V2 YouDub job and latest dubbed video"),"?dubbing_job_id="+oldjob)
                sql(f"DELETE FROM assets WHERE id='{newer}'")
                got=call(port,t,"?dubbing_job_id="+oldjob);assert got[0]==200,got
                assert snapshot(t)["flows"][-1][3]["auto_publish_dubbing_job_id"]==oldjob
            publish_profile({"auto_publish_platforms":["douyin"]})
            for port in (rp,cp):
                t,_=seed();expect(port,t,rejected("P2 requires a Bilibili target",400),"?dubbing_job_id="+str(uuid4()))
            publish_profile({"auto_publish_platforms":["bilibili"]})
            t,_=seed();before=snapshot(t)
            for q in ("?dubbing_job_id=bad",f"?dubbing_job_id={uuid4()}&dubbing_job_id={uuid4()}","?dubbing_job_id="):
                rr,cc=call(rp,t,q),call(cp,t,q)
                assert rr==cc and rr[0]==400,(q,rr,cc)
            for port in (rp,cp):assert call(port,t,auth=False)==(401,{"detail":"not authorized"})
            assert call(rp,"bad-id")==call(cp,"bad-id")
            assert snapshot(t)==before
            print("PASS exact owner/receipt/current flow/metadata/asset/P2 fences and malformed/auth",flush=True)
            t,_=seed()
            with ThreadPoolExecutor(max_workers=6) as pool:results=list(pool.map(lambda port:call(port,t),[rp,cp,rp,cp,rp,cp]))
            assert sorted(x[0] for x in results)==[200]+[409]*5,results
            assert len(snapshot(t)["flows"])==1 and len(snapshot(t)["jobs"])==1
            for port in (rp,cp):
                t,_=seed();before=snapshot(t)
                sql(f"""CREATE FUNCTION fail_auto_publish() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.kind='workflow.restarted_from_stage' AND EXISTS(SELECT 1 FROM vr2_workflows
                    WHERE id=NEW.workflow_id AND task_id='{t}') THEN RAISE EXCEPTION 'fixture failure'; END IF;
                    RETURN NEW; END $$; CREATE TRIGGER fail_auto_publish BEFORE INSERT ON workflow_events
                    FOR EACH ROW EXECUTE FUNCTION fail_auto_publish()""")
                assert call(port,t)[0]==500;assert snapshot(t)==before
                sql("DROP TRIGGER fail_auto_publish ON workflow_events; DROP FUNCTION fail_auto_publish()")
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            assert sql("SELECT count(*) FROM publish_batches")=="0"
            assert sql("SELECT count(*) FROM outbox_events")=="0"
            print("PASS concurrent paired admission exactly once, atomic rollback, no external publish/Worker/batch/outbox",flush=True)
        finally:f.stop(c);f.stop(r)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
