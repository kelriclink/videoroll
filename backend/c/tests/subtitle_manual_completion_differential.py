#!/usr/bin/env python3
"""Canonical manual subtitle admission differential, owned synthetic ledgers only.
No media, model, Worker, provider call or production state.
"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
import os
from pathlib import Path
import secrets
import shutil
import tempfile
import time
from http.client import RemoteDisconnected
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4

import canonical_import_presets_wire as wire
import subtitle_retranslate_completion_differential as base
from subtitle_embedding_dir_error_differential import namespace,binary_check

OLD_CONFIG={"subtitle":{"target_lang":"en","saved":True},"render":{"video_codec":"h264","saved":True},
            "source_recovery":{"old":True},"manual_download_only":True,"manual_download_enqueued":True,
            "after_render_publish":{"old":True},"after_render_input":{"old":True},
            "subtitle_resume_plan":{"old":True},"selective_retranslate":{"retained":True},
            "legacy_auto_runtime_profile":True,"auto_publish":True,"auto_publish_platforms":["bilibili"],
            "dubbing":{"enabled":True},"parallel_echo":True,"parallel_youdub":True,"p1_first":True,
            "post_publish_p2":"old","post_publish_auto_append":True,"preserved":"marker"}

def seed(pg, *, owner="rust",status="downloaded",prior=None,stage="cleanup",raw=True,srt=False,
         mirror=None,publish=None,timestamp=None,previous_config=OLD_CONFIG):
    t,w,j=map(str,(uuid4(),uuid4(),uuid4()))
    base.write(pg,f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) "
                  f"VALUES('{t}','local','own','{status}','{owner}')")
    if timestamp:
        assert timestamp in ("infinity","10000-01-01 00:00:00+00")
        base.write(pg,f"UPDATE tasks SET created_at='{timestamp}' WHERE id='{t}'")
    if prior:
        base.write(pg,f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) "
                      f"VALUES('{w}','{t}',1,'{prior}','{stage}',{base.literal(previous_config)})")
        job_stage="publish" if publish in ("native","skipped") else "subtitle"
        job_state="unknown" if publish=="native" else "succeeded"
        result={"skipped":"synthetic"} if publish=="skipped" else None
        base.write(pg,f"INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,result) "
                      f"VALUES('{j}','{t}','{w}',1,'{job_stage}','fixture:{j}','{job_state}',{base.literal(result)})")
    for kind,key,exists in (("video_raw",f"v2/raw/{t}/marker.mp4",raw),
                            ("subtitle_srt",f"v2/sub/{t}/{j}/subtitle.srt",srt)):
        if exists:
            base.write(pg,f"INSERT INTO assets(id,task_id,kind,storage_key) "
                          f"VALUES(gen_random_uuid(),'{t}','{kind}','{key}')")
    if mirror:
        base.write(pg,f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key) "
                      f"VALUES(gen_random_uuid(),'{t}','{mirror}','fixture:{t}')")
    if publish in ("legacy","historical"):
        ext="NULL" if publish=="historical" else "'synthetic-identity'"
        base.write(pg,f"INSERT INTO publish_jobs(id,task_id,platform,state,external_id,meta_json) "
                      f"VALUES(gen_random_uuid(),'{t}','bilibili','failed',{ext},'{{}}')")
    if publish=="historical":
        base.write(pg,f"INSERT INTO operation_inbox(id,task_id,operation_key,runtime_engine,status,request_json) "
                      f"VALUES(gen_random_uuid(),'{t}','cutover-fixture:{t}','rust-task-cutover','completed','{{}}')")
    return t,w,j,"",""

def call(port,t,token,body,auth=True):
    h={"Content-Type":"application/json"}
    if auth:h["x-videoroll-v2-internal-token"]=token
    request=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/actions/subtitle",method="POST",
                    data=json.dumps(body,ensure_ascii=False).encode(),headers=h)
    try:r=urlopen(request,timeout=20)
    except HTTPError as e:r=e
    with r:
        content=r.headers.get("Content-Type","")
        return r.status,content,json.load(r) if content.startswith("application/json") else r.read().decode()

@contextmanager
def owned_root():
    root=Path(tempfile.mkdtemp(prefix="vr-b78-",dir="/tmp"))
    owned=root.lstat();cleanup={"safe":False}
    try:yield root,cleanup
    finally:
        current=root.lstat()
        if cleanup["safe"] and (current.st_dev,current.st_ino)==(owned.st_dev,owned.st_ino):
            shutil.rmtree(root);assert not root.exists()
        else:print("HOLD fixture root retained",root,flush=True)

def expected_configuration(body,prior):
    # Explicit field groups from original SubtitleAction (unknown fields ignored).
    label=("asr_engine","asr_language","asr_model","translate_enabled","translate_provider",
           "translate_model_provider_id","translate_model_id","target_lang","translate_style",
           "bilingual","formats","translate_batch_size","translate_parallelism","translate_enable_summary","translate_glossary")
    render=("burn_in","soft_sub","ass_style","video_codec","use_intel_gpu","video_crf","video_preset",
            "primary_font_scale_percent","secondary_font_scale_percent")
    config=json.loads(json.dumps(OLD_CONFIG)) if prior else {}
    for key in ("source_recovery","manual_download_only","manual_download_enqueued","after_render_publish",
                "after_render_input","subtitle_resume_plan","p1_first","parallel_echo","parallel_youdub",
                "post_publish_p2","post_publish_auto_append"):
        config.pop(key,None)
    sub={k:body[k] for k in label if body.get(k) is not None}
    ren={k:body[k] for k in render if body.get(k) is not None}
    if body.get("resume"):sub["resume"]=True
    if body.get("youtube_subtitle_mode") is not None or body.get("prefer_youtube_subtitles") is not None:
        mode=(body.get("youtube_subtitle_mode") or "").strip().lower()
        if not mode:mode="off" if body.get("prefer_youtube_subtitles") is False else "target"
        sub.update(prefer_youtube_subtitles=mode!="off",youtube_subtitle_mode=mode)
    config.setdefault("subtitle",{}).update(sub)
    config.setdefault("render",{}).update(ren)
    config.update(auto_publish=False,auto_publish_platforms=[])
    return config

def main():
    assert __debug__
    namespace()
    binaries=[Path(os.environ["VIDEOROLL_B78_"+k]) for k in ("RUST","C")]
    for binary,k in zip(binaries,("RUST","C")):binary_check(binary,"VIDEOROLL_B78_"+k+"_SHA256")
    with owned_root() as (root,cleanup):
        env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C"}
        pg=base.OwnedPG(root,env);instances=[];launch_uncertain=False
        try:
            db=pg.start();pg.verify();token=secrets.token_hex(32)
            for i,binary in enumerate(binaries):
                work=root/str(i);work.mkdir();launch_uncertain=True
                instances.append(wire.launch(binary,work,db,token,env));launch_uncertain=False
            ports=[i[2] for i in instances]
            pg.assert_snapshot_equivalence()
            successes=refusals=0
            chrono_disconnects=chrono_http500=0
            def chrono_pair(seeds,body,label):
                nonlocal chrono_disconnects,chrono_http500
                log=root/"0"/"api.log"
                assert log.is_file() and not log.is_symlink() and log.is_relative_to(root)
                prior=log.stat().st_size
                disconnected=False
                try:a=call(ports[0],seeds[0][0],token,body)
                except (RemoteDisconnected,ConnectionResetError):
                    disconnected=True
                    for _ in range(30):
                        with log.open("rb") as handle:
                            end=handle.seek(0,os.SEEK_END)
                            assert end>=prior
                            handle.seek(max(prior,end-65536))
                            tail=handle.read(65536).decode(errors="replace")
                        if "panicked at" in tail and "NaiveDateTime + TimeDelta" in tail and "overflow" in tail:
                            break
                        time.sleep(.1)
                    else:raise AssertionError("missing fresh bounded original Chrono overflow marker")
                b=call(ports[1],seeds[1][0],token,body)
                assert b==(500,"application/json",{"detail":"internal server error"}),b
                if disconnected:
                    chrono_disconnects+=1
                    print("HOLD",label,"original disconnect with observed Chrono overflow; C actual HTTP500",flush=True)
                else:
                    assert a==b,(label,a,b)
                    chrono_http500+=1
                    print("PASS",label,"exact actual HTTP500",flush=True)
                assert all(wire.request(p,"/health")[0]==200 for p in ports)
            def pair_seeds(**kw):return [seed(pg,**kw),seed(pg,**kw)]
            def compare_rows(seeds):
                a,b=[base.normalized(base.rows(pg,s[0]),s) for s in seeds]
                assert a==b,(a,b)
                return a
            def positive(body,**kw):
                nonlocal successes
                seeds=pair_seeds(**kw)
                results=[call(p,s[0],token,body) for p,s in zip(ports,seeds)]
                for s,r in zip(seeds,results):
                    assert r[0]==200 and r[2]["status"]=="pending",r
                    rows=base.rows(pg,s[0]);flow=rows["vr2_workflows"][-1]
                    assert flow["configuration"]==expected_configuration(body,kw.get("prior")),flow
                    assert rows["operation_inbox"][-1]["id"]==r[2]["job_id"] and rows["tasks"][0]["status"]=="downloaded"
                compare_rows(seeds)
                if successes==0:pg.assert_snapshot_equivalence()
                before=pg.snapshot()
                for p,s,r in zip(ports,seeds,results):
                    with ThreadPoolExecutor(max_workers=4) as pool:
                        assert list(pool.map(lambda _:call(p,s[0],token,body),range(4)))==[r]*4
                changed=[call(p,s[0],token,{"translate_batch_size":2 if body.get("translate_batch_size")!=2 else 3})
                         for p,s in zip(ports,seeds)]
                assert changed[0]==changed[1] and changed[0][0]==409 and pg.snapshot()==before
                for state in ("awaiting","running","succeeded","failed","unknown","canceled"):
                    for r in results:
                        base.write(pg,f"UPDATE vr2_jobs SET state='{state}' WHERE id='{r[2]['job_id']}'")
                    before=pg.snapshot()
                    actual=[call(p,s[0],token,body) for p,s in zip(ports,seeds)]
                    assert all(a[0]==200 and a[2]==dict(r[2],status=state) for a,r in zip(actual,results)),(state,actual)
                    assert pg.snapshot()==before
                successes+=1
            def refusal(body,expect,detail=None,**kw):
                nonlocal refusals
                seeds=pair_seeds(**kw);before=pg.snapshot()
                a,b=[call(p,s[0],token,body) for p,s in zip(ports,seeds)]
                assert a==b and a[0]==expect,(body,kw,a,b)
                if detail:assert a[2]["detail"].endswith(detail),a
                assert pg.snapshot()==before
                refusals+=1
            full={"resume":True,"burn_in":False,"soft_sub":True,"ass_style":"fixture-style","video_codec":"av1",
                  "use_intel_gpu":True,"video_crf":255,"video_preset":"fixture-preset","primary_font_scale_percent":25,
                  "secondary_font_scale_percent":300,"asr_engine":"openvino","asr_language":"en","asr_model":"fixture-model",
                  "translate_enabled":True,"translate_provider":"openai","translate_model_provider_id":"\u00a0missing-id\u3000",
                  "translate_model_id":"unresolved-model","target_lang":"zh","translate_style":"fixture-tone","bilingual":True,
                  "formats":["ass","srt","srt"],"prefer_youtube_subtitles":False,"youtube_subtitle_mode":"\u3000 AUTO_SOURCE \u00a0",
                  "translate_batch_size":50,"translate_parallelism":8,"translate_enable_summary":True,
                  "translate_glossary":{"Σ":"sigma","İ":"i-dot"},"auto_publish":False,"publish_payload":None,
                  "ignored_unknown":{"marker":True}}
            positive({})
            positive(full,prior="succeeded",srt=True,mirror="running")
            positive({k:None for k in full if k!="resume"},prior="failed")
            positive({"resume":False,"prefer_youtube_subtitles":False,"youtube_subtitle_mode":"\u3000 ",
                      "formats":[],"asr_engine":"auto","translate_glossary":{"源词":"术语"}},prior="succeeded")
            positive({"asr_engine":"cloudflare-workers-ai","asr_model":"synthetic","translate_provider":"invented-no-resolve",
                      "youtube_subtitle_mode":"target","translate_batch_size":1,"translate_parallelism":1},
                     prior="succeeded",publish="skipped",timestamp="10000-01-01 00:00:00+00")
            # Original restart_at only mutates an object configuration. A
            # historical JSON null/array/string/bool/number is carried forward
            # literally, then the active generation cannot match object overrides.
            nonobjects=(None,[],["marker"],"marker",True,7)
            for old in nonobjects:
                seeds=pair_seeds(prior="succeeded",previous_config=old)
                body={"translate_batch_size":1}
                actual=[call(p,s[0],token,body) for p,s in zip(ports,seeds)]
                assert all(a[0]==200 and a[2]["status"]=="pending" for a in actual),(old,actual)
                normalized=compare_rows(seeds)
                assert len(normalized["vr2_workflows"])==2 and normalized["vr2_workflows"][-1]["configuration"]==old
                assert normalized["operation_inbox"][-1]["generation"]==2
                before=pg.snapshot()
                a,b=[call(p,s[0],token,body) for p,s in zip(ports,seeds)]
                assert a==b and a[0]==409 and pg.snapshot()==before,(old,a,b)
            # Read visibility before business values; typed extractor precedes it.
            absent=str(uuid4());before=pg.snapshot()
            a,b=[call(p,absent,token,{"translate_batch_size":0}) for p in ports]
            assert a==b and a[0]==404 and pg.snapshot()==before
            refusal({"translate_batch_size":0},404,owner="python")
            refusal({},404,owner="python",status="published",prior="succeeded")
            refusal({"translate_batch_size":0},400,"translation batch size must be 1..50",owner="python",prior="succeeded")
            for status in ("canceled","published","publishing"):refusal({},409,status=status)
            refusal({"translate_batch_size":0},400,"translation batch size must be 1..50",status="published")
            refusal({},409,raw=False)
            refusal({},409,prior="paused")
            refusal({},409,prior="unknown")
            refusal({},409,prior="running",stage="render")
            refusal({},409,prior="succeeded",publish="native")
            refusal({},409,publish="legacy")
            refusal({},409,publish="historical")
            refusal({"translate_glossary":[],"translate_batch_size":0},400,"translate_glossary must be an object")
            for glossary in ({"ΟΣ":"one","οσ":"two"},{"İ":"one","i\u0307":"two"},{"ＡＢ":"one","ab":"two"},
                             {" -- ":"no"},{"x":" "},{"x"*241:"y"},{str(i):"one" for i in range(65)}):
                refusal({"translate_glossary":glossary,"translate_batch_size":0},400,
                        "invalid translation glossary (maximum 64 distinct bounded term mappings)")
            for n in (-2147483648,0,51):
                refusal({"translate_batch_size":n,"translate_parallelism":0},400,"translation batch size must be 1..50")
            for n in (0,9):
                refusal({"translate_parallelism":n,"asr_engine":"invalid"},400,"translation parallelism must be 1..8")
            for body in ({"asr_engine":"invalid"},{"asr_engine":"auto","asr_model":"not-valid"},
                         {"asr_model":"not-valid"},{"auto_publish":True},{"publish_payload":{}}):
                refusal(dict(body,formats=["vtt"]),400,"selected legacy subtitle source, engine, summary or automatic publish option has no native V2 equivalent")
            refusal({"formats":["vtt"],"primary_font_scale_percent":0},400,"only srt and ass subtitle formats supported by V2")
            for n in (0,301,4294967295):
                refusal({"primary_font_scale_percent":n,"youtube_subtitle_mode":"invalid"},400,"subtitle font scales must be 25..300")
            refusal({"youtube_subtitle_mode":"invalid","video_codec":"h265"},400,"youtube_subtitle_mode must be off, target or auto_source")
            refusal({"video_codec":"h265"},400,"V2 supports only h264 or av1 render codec")
            refusal({"ass_style":"x"*65536},400,"workflow overrides exceed 64KB",owner="python",prior="succeeded")
            # Chrono invalid read is earlier than business validation; the original
            # panics/disconnects on this corrupt timestamp rather than admitting.
            seeds=pair_seeds(timestamp="infinity")
            before=pg.snapshot();raw_before=[base.rows(pg,s[0]) for s in seeds]
            chrono_pair(seeds,{"translate_batch_size":0},"task timestamp")
            assert [base.rows(pg,s[0]) for s in seeds]==raw_before and pg.snapshot()==before
            # Malformed typed extractor contract is deliberately not promoted.
            seeds=pair_seeds();before=pg.snapshot()
            for bad in ({"resume":None},{"video_crf":256},{"formats":[1]}):
                a,b=[call(p,s[0],token,bad) for p,s in zip(ports,seeds)]
                assert a[0]==422 and b[0]==400,(bad,a,b)
            assert pg.snapshot()==before
            # New-stage receipt must reflect postcommit state, even a failed job.
            seeds=pair_seeds();ids=",".join("'"+s[0]+"'" for s in seeds)
            base.write(pg,f"""CREATE FUNCTION b78_failed() RETURNS trigger LANGUAGE plpgsql AS $$
              BEGIN IF NEW.task_id IN ({ids}) AND NEW.generation=1 THEN NEW.status='failed'; END IF;
              RETURN NEW; END $$; CREATE TRIGGER b78_failed BEFORE INSERT ON operation_inbox
              FOR EACH ROW EXECUTE FUNCTION b78_failed()""")
            actual=[call(p,s[0],token,{}) for p,s in zip(ports,seeds)]
            assert all(a[0]==200 and a[2]["status"]=="failed" for a in actual),actual
            compare_rows(seeds)
            base.write(pg,"DROP TRIGGER b78_failed ON operation_inbox; DROP FUNCTION b78_failed()")
            # The original workflow() eagerly decodes the committed workflow
            # before reading its stage receipt, even during compatible replay.
            seeds=pair_seeds();ids=",".join("'"+s[0]+"'" for s in seeds)
            base.write(pg,f"""CREATE FUNCTION b78_workflow_chrono() RETURNS trigger LANGUAGE plpgsql AS $$
              BEGIN IF NEW.task_id IN ({ids}) AND NEW.generation=1 AND NEW.engine='rust-v2' THEN
              NEW.created_at='infinity'; END IF; RETURN NEW; END $$;
              CREATE TRIGGER b78_workflow_chrono BEFORE INSERT ON pipeline_runs
              FOR EACH ROW EXECUTE FUNCTION b78_workflow_chrono()""")
            chrono_pair(seeds,{},"committed workflow timestamp")
            normalized=compare_rows(seeds)
            assert len(normalized["vr2_workflows"])==1 and normalized["vr2_workflows"][0]["created_at"]=="infinity"
            assert len(normalized["operation_inbox"])==1 and normalized["operation_inbox"][0]["status"]=="pending"
            base.write(pg,"DROP TRIGGER b78_workflow_chrono ON pipeline_runs; DROP FUNCTION b78_workflow_chrono()")
            before=pg.snapshot();raw_before=[base.rows(pg,s[0]) for s in seeds]
            chrono_pair(seeds,{},"committed workflow timestamp replay")
            assert [base.rows(pg,s[0]) for s in seeds]==raw_before and pg.snapshot()==before
            # A suppressed INSERT commits the workflow and task update, then
            # returns the original 502 both initially and on compatible replay.
            seeds=pair_seeds();ids=",".join("'"+s[0]+"'" for s in seeds)
            base.write(pg,f"""CREATE FUNCTION b78_missing() RETURNS trigger LANGUAGE plpgsql AS $$
              BEGIN IF NEW.task_id IN ({ids}) AND NEW.generation=1 THEN RETURN NULL; END IF;
              RETURN NEW; END $$; CREATE TRIGGER b78_missing BEFORE INSERT ON operation_inbox
              FOR EACH ROW EXECUTE FUNCTION b78_missing()""")
            a,b=[call(p,s[0],token,{}) for p,s in zip(ports,seeds)]
            assert a==b and a[0]==502,(a,b)
            normalized=compare_rows(seeds)
            assert len(normalized["vr2_workflows"])==1 and not normalized["operation_inbox"] and normalized["tasks"][0]["status"]=="downloaded"
            base.write(pg,"DROP TRIGGER b78_missing ON operation_inbox; DROP FUNCTION b78_missing()")
            before=pg.snapshot()
            assert [call(p,s[0],token,{}) for p,s in zip(ports,seeds)]==[a,b] and pg.snapshot()==before
            seeds=pair_seeds();ids=",".join("'"+s[0]+"'" for s in seeds)
            base.write(pg,f"""CREATE FUNCTION b78_rollback() RETURNS trigger LANGUAGE plpgsql AS $$
              BEGIN IF NEW.task_id IN ({ids}) AND NEW.generation=1 THEN RAISE EXCEPTION 'synthetic rollback'; END IF;
              RETURN NEW; END $$; CREATE TRIGGER b78_rollback BEFORE INSERT ON operation_inbox
              FOR EACH ROW EXECUTE FUNCTION b78_rollback()""")
            before=pg.snapshot();a,b=[call(p,s[0],token,{}) for p,s in zip(ports,seeds)]
            assert a==b and a[0]==500 and pg.snapshot()==before
            for p,s in zip(ports,seeds):assert call(p,s[0],token,{},auth=False)[0]==401
            assert pg.snapshot()==before
            assert chrono_disconnects+chrono_http500==3
            print(f"PASS {successes} full manual admission pairs, six actual stage state replays each, four concurrent same-config requests per role, {len(nonobjects)} preserved nonobject config/replay conflicts, {refusals} exact unchanged refusal pairs; missing task, Chrono {chrono_http500} exact actual HTTP500 pairs + {chrono_disconnects} observed disconnect/C500 holds, 3 extractor holds, postcommit failed/missing502, rollback and auth",flush=True)
        finally:
            failures=[]
            for instance in reversed(instances):
                try:
                    wire.stop(instance);assert instance[0].poll() is not None
                    try:os.killpg(instance[0].pid,0)
                    except ProcessLookupError:pass
                    else:raise AssertionError("fixture API process group remains")
                except BaseException as err:failures.append(err)
            for instance in instances:
                try:wire.trace_check(instance,pg.socket)
                except BaseException as err:failures.append(err)
            try:pg.close()
            except BaseException as err:failures.append(err)
            cleanup["safe"]=not failures and not launch_uncertain
            if failures:raise RuntimeError("fixture cleanup or trace failed") from failures[0]
            assert not launch_uncertain
        for binary,k in zip(binaries,("RUST","C")):binary_check(binary,"VIDEOROLL_B78_"+k+"_SHA256")
        print("PASS private process/PG traces and owned cleanup",flush=True)

if __name__=="__main__":main()
