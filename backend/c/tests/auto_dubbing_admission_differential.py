#!/usr/bin/env python3
"""Original/C automatic P2 admission; no model, process or external calls."""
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
from auto_subtitle_handoff_differential import seed as media_seed,snapshot,CONFIG,DROP

OVERRIDES={"auto_dub_p2":True,"dubbing":{"enabled":True},"auto_publish":False,"auto_publish_platforms":[]}
SUB=("succeeded","subtitle","succeeded",{})
SKIP=lambda reason:(200,{"status":"skipped","detail":reason,"dubbing_job_id":None})
REJECT=lambda reason:(409,{"detail":"conflict: "+reason})

def call(port,t,auth=True):
    headers={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/actions/auto_dubbing",data=b"ignored",method="POST",headers=headers)
    try:r=urlopen(req,timeout=30)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        try:rbody=json.loads(raw)
        except ValueError:rbody=raw.decode(errors="replace")
        return r.status,rbody

def seed(*,source="youtube",origin="youtube_auto",flows=(SUB,),speech=None,**opts):
    opts.setdefault("assets",("video_raw","subtitle_srt"))
    t,old=media_seed(flows=flows,**opts)
    sql(f"UPDATE tasks SET source_type={lit(source)},runtime_origin={lit(origin) if origin is not None else 'NULL'} WHERE id='{t}'")
    if speech is not None:
        sql(f"UPDATE operation_inbox SET result_json={lit(json.dumps({'no_speech':speech}))}::jsonb "
            f" WHERE id=(SELECT id FROM vr2_jobs WHERE task_id='{t}' AND stage='subtitle' AND state='succeeded' ORDER BY generation DESC LIMIT 1)")
    return t,old

def expect(port,t,result):
    before=snapshot(t);actual=call(port,t)
    assert actual==result,(port,t,actual,result)
    assert snapshot(t)==before

def pair(root,db,mode):
    original=f.env_for
    if mode=="youdub":
        # Presence-only predicate, deliberately nonexistent/false paths.
        f.env_for=lambda root,db:dict(original(root,db),VIDEOROLL_V2_YOUDUB_PYTHON="/bin/false",
            VIDEOROLL_V2_YOUDUB_BRIDGE=str(root/"never-executed"))
    elif mode=="echo":
        f.env_for=lambda root,db:dict(original(root,db),VIDEOROLL_V2_DUBBING_BACKEND="index-echo")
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
    with tempfile.TemporaryDirectory(prefix="vr-auto-dubbing-") as tmp:
        root=Path(tmp);off=root/"off";off.mkdir();r,c=pair(off,db,"off")
        try:
            for profile in ({},{"auto_dub_p2":False,"auto_publish":True},{"auto_dub_p2":"true"}):
                setting("subtitle.auto_profile",profile)
                for port in (r[2],c[2]):
                    t,_=seed(state="published",source="local",origin=None);expect(port,t,SKIP("automatic P2 is disabled"))
            setting("subtitle.auto_profile",{"auto_dub_p2":True,"auto_publish":False,"auto_publish_platforms":[]})
            for opts,expected in (
                ({"source":"local"},REJECT("automatic P2 requires an automatic YouTube task")),
                ({"origin":"youtube_manual"},REJECT("automatic P2 requires an automatic YouTube task")),
                ({"origin":None},(500,{"detail":"internal server error"})),
                ({"owner":"python","flows":()},(404,{"detail":"resource not found: V2 task not found"})),
                ({"owner":"python"},REJECT("automatic P2 requires an automatic YouTube task")),
                ({"state":"published"},REJECT("task state forbids a new dubbing stage")),
                ({"state":"publishing"},REJECT("task state forbids a new dubbing stage")),
                ({"state":"canceled"},REJECT("task state forbids a new dubbing stage")),
                ({"speech":True,"assets":()},SKIP("no speech: no P2 voiceover needed")),
                ({"flows":()},REJECT("automatic P2 needs Chinese subtitles and source video")),
                ({"assets":("video_raw",)},REJECT("automatic P2 needs Chinese subtitles and source video")),
                ({"assets":("subtitle_srt",)},REJECT("automatic P2 needs Chinese subtitles and source video")),
                ({},(502,{"detail":"upstream temporarily unavailable"})),
                ({"speech":"true"},(502,{"detail":"upstream temporarily unavailable"})),
                ({"flows":(SUB,("running","dubbing","pending",{}))},(502,{"detail":"upstream temporarily unavailable"}))):
                for port in (r[2],c[2]):t,_=seed(**opts);expect(port,t,expected)
            print("PASS raw independent profile, visibility/origin/status/no-speech/readiness and configured precedence",flush=True)
        finally:f.stop(c);f.stop(r)
        on=root/"on";on.mkdir();r,c=pair(on,db,"youdub");rp,cp=r[2],c[2]
        try:
            setting("subtitle.auto_profile",{"auto_dub_p2":True,"auto_publish":True,"auto_publish_platforms":["douyin"]})
            for config in ({},CONFIG,["old"]):
                states=[]
                for port in (rp,cp):
                    t,old=seed(flows=(("succeeded","subtitle","succeeded",config),))
                    before=snapshot(t);reply=call(port,t)
                    assert reply[0]==200 and reply[1]["status"]=="queued" and reply[1]["detail"]=="native YouDub stage scheduled",reply
                    after=snapshot(t);states.append(after)
                    expected={k:v for k,v in config.items() if k not in DROP}|OVERRIDES if isinstance(config,dict) else config
                    assert after["flows"]==before["flows"]+[[2,"running","dubbing",expected]]
                    assert after["jobs"]==before["jobs"]+[[2,"dubbing","pending",0,5,{},True]]
                    assert after["task"]==["rendered",None,None,"rust"]
                    assert after["events"]==[["workflow.restarted_from_stage",{"generation":2,"stage":"dubbing"},True]]
                    expect(port,t,(200,{**reply[1],"detail":"existing YouDub stage reused"}))
                assert states[0]==states[1]
            # Existing dubbing job reuse is independent of current workflow
            # state and comes before new-generation publication fence.
            for state in ("pending","running","awaiting","succeeded","unknown"):
                for port in (rp,cp):
                    t,old=seed(flows=(SUB,("failed","dubbing",state,{})),receipt=("unknown",None))
                    expected=REJECT("YouDub result uncertain: no automatic replay") if state=="unknown" else (200,{
                        "status":"succeeded" if state=="succeeded" else "queued",
                        "detail":"existing YouDub result ready" if state=="succeeded" else "existing YouDub stage reused",
                        "dubbing_job_id":old[-1][1]})
                    expect(port,t,expected)
            for opts,result in (
                ({"receipt":("draft",None)},REJECT("a queued, successful or uncertain publication blocks restart; verify external outcome first")),
                ({"receipt":("failed","external")},REJECT("a queued, successful or uncertain publication blocks restart; verify external outcome first")),
                ({"flows":(SUB,("unknown","render","failed",{}))},REJECT("uncertain external workflow must be reconciled first")),
                ({"flows":(SUB,("paused","render","pending",{}))},REJECT("another workflow is active or paused; stop or resume it before restarting")),
                ({"flows":(SUB,("running","render","running",{}))},REJECT("another workflow is active or paused; stop or resume it before restarting")),
                ({"flows":(SUB,("running","dubbing","failed",{}))},REJECT("same stage already running with different settings; cannot mutate an active generation")),
                ({"flows":(SUB,("running","dubbing",None,OVERRIDES))},(502,{"detail":"upstream temporarily unavailable"}))):
                for port in (rp,cp):t,_=seed(**opts);expect(port,t,result)
            for port in (rp,cp):
                t,old=seed(flows=(SUB,("running","dubbing","failed",OVERRIDES)))
                expect(port,t,(200,{"status":"queued","detail":"native YouDub stage scheduled","dubbing_job_id":old[-1][1]}))
                t,_=seed(flows=(SUB,("failed","dubbing","failed",{})))
                assert call(port,t)[0]==200 and len(snapshot(t)["flows"])==3
            t,_=seed();before=snapshot(t)
            for port in (rp,cp):assert call(port,t,auth=False)==(401,{"detail":"not authorized"})
            assert snapshot(t)==before
            assert call(rp,"bad-id")==call(cp,"bad-id")
            print("PASS configured dummy runtime, durable stage/override, reuse and publication/active-state fences",flush=True)
            t,_=seed()
            with ThreadPoolExecutor(max_workers=6) as pool:results=list(pool.map(lambda port:call(port,t),[rp,cp,rp,cp,rp,cp]))
            assert all(x[0]==200 for x in results) and len({x[1]["dubbing_job_id"] for x in results})==1,results
            assert len(snapshot(t)["flows"])==2
            for port in (rp,cp):
                t,_=seed();before=snapshot(t)
                sql(f"""CREATE FUNCTION fail_auto_dub() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN IF NEW.kind='workflow.restarted_from_stage' AND EXISTS(SELECT 1 FROM vr2_workflows
                    WHERE id=NEW.workflow_id AND task_id='{t}') THEN RAISE EXCEPTION 'fixture failure'; END IF;
                    RETURN NEW; END $$; CREATE TRIGGER fail_auto_dub BEFORE INSERT ON workflow_events
                    FOR EACH ROW EXECUTE FUNCTION fail_auto_dub()""")
                assert call(port,t)[0]==500;assert snapshot(t)==before
                sql("DROP TRIGGER fail_auto_dub ON workflow_events; DROP FUNCTION fail_auto_dub()")
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print("PASS six mixed Rust/C one job, event failure complete rollback; no runtime calls",flush=True)
        finally:f.stop(c);f.stop(r)
        echo=root/"echo";echo.mkdir();r,c=pair(echo,db,"echo")
        try:
            # Echo selection makes configured true without Python/bridge;
            # no model is spawned and no Echo-specific flag injected.
            for port in (r[2],c[2]):
                t,_=seed();assert call(port,t)[0]==200
                assert snapshot(t)["flows"][-1][3]==OVERRIDES
            print("PASS explicit Echo configured predicate, inert DB-only admission",flush=True)
        finally:f.stop(c);f.stop(r)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
