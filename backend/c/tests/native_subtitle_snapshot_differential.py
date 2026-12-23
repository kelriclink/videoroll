#!/usr/bin/env python3
"""Already registered native multi-artifact subtitle checkpoint recovery."""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import urlparse
from uuid import uuid4

import source_recovery_differential as f
from native_subtitle_lease_differential import BINARY,seed,claim,sql,release,setting,GUARD
from native_subtitle_reuse_differential import CFG,rust_run,snap

RAW_SHA=hashlib.sha256(b"synthetic raw identity, never read").hexdigest()
SRT="1\n00:00:00,100 --> 00:00:01,200\n中文\nEnglish\n\n2\n00:00:01,300 --> 00:00:02,400\n后续\n\n".encode()
ASS=("[Script Info]\nScriptType: v4.00+\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
     "Dialogue: 0,0:00:00.10,0:00:01.20,Default,,0,0,0,,中文\\\\NEnglish\n"
     "Dialogue: 0,0:00:01.30,0:00:02.40,Default,,0,0,0,,后续\n").encode()
LOG=b"immutable fixture log"
def hash_(data):return hashlib.sha256(data).hexdigest()
def snapshot(export_ass):
    a={"start_ms":100,"end_ms":1200,"text":"English"}
    b={"start_ms":1300,"end_ms":2400,"text":"Next"}
    display=[{"start_ms":100,"end_ms":1200,"text":"  中文　","secondary_text":" English "},
             {"start_ms":1300,"end_ms":2400,"text":"后续"}]
    target=[{"start_ms":100,"end_ms":1200,"text":"中文"},{"start_ms":1300,"end_ms":2400,"text":"后续"}]
    return {"source":[a,b],"translated":target,"render_display":display,"translation":True,"render_bilingual":True,
            "export_ass":export_ass,"source_video_sha256":RAW_SHA,"subtitle_quality":{
              "version":1,"score":100,"segment_count":2,"source_segment_count":2,"translation_segment_count":2,
              "metrics":{"cps_p50":2.0},"issues":[]},
            "readability":{"input_segments":2,"output_segments":2,"wrapped_segments":0,"split_segments":0},
            "ignored":{"fixture":"quoted [] braces {}"}}
def fixture(root,export_ass=False):
    t,w,j=seed(cfg=CFG,generation=2,workflow_generation=2,task_state="subtitle_ready")
    base=f"v2/sub/{t}/{j}";key=base+"/subtitle.srt";seg=base+"/segments.json";ass=base+"/subtitle.ass"
    raw=f"raw/{t}/unread-source.mp4";log=f"log/{t}/subtitle_{j}.log";op=f"ordinary-test:{j}"
    req={"input":{"type":"storage","key":raw},"artifacts":{"fixture":True},"preserve":"exact"}
    meta=snapshot(export_ass);data=json.dumps(meta,ensure_ascii=False).encode()
    sql(f"""INSERT INTO subtitle_jobs(id,task_id,status,operation_key,progress,request_json,logs_key)
      VALUES('{j}','{t}','queued','{op}',73,'{json.dumps(req)}','{log}');
      INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
      VALUES(gen_random_uuid(),'{t}','video_raw','{raw}','{RAW_SHA}',1),
      (gen_random_uuid(),'{t}','log','{log}','{hash_(LOG)}',{len(LOG)})""")
    logpath=root/log;logpath.parent.mkdir(parents=True,exist_ok=True);logpath.write_bytes(LOG)
    for kind,k,body in [("segments_json",seg,data),("subtitle_srt",key,SRT)]+([("subtitle_ass",ass,ASS)] if export_ass else []):
        path=root/k;path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(body)
        sql(f"""INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES(gen_random_uuid(),'{t}','{kind}','{k}','{hash_(body)}',{len(body)});
        INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES('{k}','{hash_(body)}',{len(body)},'live',now()+interval '4 days');
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{k}','workflow','{w}','{kind}')""")
        if kind!="segments_json":sql(f"INSERT INTO subtitles(id,task_id,version,format,language,storage_key) VALUES(gen_random_uuid(),'{t}',2,'{'srt' if kind=='subtitle_srt' else 'ass'}','zh','{k}')")
    return dict(ids=(t,w,j),key=key,seg=seg,ass=ass,raw=raw,log=log,op=op,root=root,meta=meta)
def start(db,x):
    t,w,j=x["ids"];got=claim(db,x["ids"]);assert got.get("claimed"),got
    token=got["lease_token"]
    sql(f"UPDATE subtitle_jobs s SET status='running',lease_owner=j.lease_token::text,lease_until=j.lease_until,"
        f" heartbeat_at=now() FROM vr2_jobs j WHERE s.id=j.id AND j.id='{j}'")
    return token
def complete(db,x,token,gen=2):
    return subprocess.run([str(BINARY),"complete-snapshot",db,*x["ids"],token,str(gen),x["op"],str(x["root"])],
                          capture_output=True,text=True,timeout=20)
def exact(x):
    t,w,j=x["ids"]
    return sql(f"""SELECT jsonb_build_object('task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
      'flow',(SELECT to_jsonb(w) FROM vr2_workflows w WHERE id='{w}'),
      'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j WHERE workflow_id='{w}'),
      'mirror',(SELECT to_jsonb(s) FROM subtitle_jobs s WHERE id='{j}'),
      'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a WHERE task_id='{t}'),
      'subtitles',(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM subtitles s WHERE task_id='{t}'),
      'objects',(SELECT jsonb_agg(to_jsonb(o) ORDER BY storage_key) FROM storage_objects o WHERE storage_key LIKE 'v2/sub/{t}/%'),
      'refs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_id,role) FROM storage_object_refs r WHERE storage_key LIKE 'v2/sub/{t}/%'),
      'events',(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM workflow_events e WHERE workflow_id='{w}'))::text""")
def rewrite(x,key,data):
    # Make a new immutable synthetic checkpoint identity deliberately valid
    # at the DB level; semantic timing/schema gate must reject it nonetheless.
    (x["root"]/key).write_bytes(data)
    sql(f"UPDATE assets SET sha256='{hash_(data)}',size_bytes={len(data)} WHERE storage_key='{key}';"
        f"UPDATE storage_objects SET checksum_sha256='{hash_(data)}',size_bytes={len(data)} WHERE storage_key='{key}'")
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-current-subtitle-snapshot-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD);subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),
                 VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false",VIDEOROLL_V2_ASR_ENDPOINT="http://127.0.0.1:1/audio/transcriptions")
        setting("subtitle.auto_profile",{"auto_dub_p2":False,"auto_publish":False,"auto_publish_platforms":[]})
        for export in (False,True):
            setting("workflow.global_pause",{"paused":False})
            r,c=fixture(root,export),fixture(root,export)
            rr=rust_run(env,r)
            assert rr["job"][0]=="succeeded" and rr["job"][3]["reused"] is True
            assert rr["job"][3]["no_speech"] is False and rr["job"][3]["cues"]==2 and rr["job"][3]["aligned_cues"]==2
            assert (rr["job"][3]["ass_key"] is not None)==export
            assert rr["render"]==["pending",0,5,{},"vr2:FLOW:render:2",True,True]
            setting("workflow.global_pause",{"paused":False})
            token=start(db,c);p=complete(db,c,token);assert p.returncode==0,p.stderr
            cc=snap(c);assert cc==rr,(cc,rr)
            assert (root/r["log"]).read_bytes()==LOG and (root/c["log"]).read_bytes()==LOG
            assert not (root/r["raw"]).exists() and not (root/c["raw"]).exists()
            before=exact(c);assert complete(db,c,token).returncode==0 and exact(c)==before
            assert (root/c["key"]).read_bytes()==SRT and (root/r["key"]).read_bytes()==SRT
        assert "deny-" not in glog.read_text(),glog.read_text()
        print("PASS guarded real Rust/C current-job snapshot success with/without ASS, exact Unicode SRT timing/text receipt/quality/mirror, no ASR/render and read-only replay",flush=True)
        for mode in ("bad_seg_hash","seg_missing","seg_depth","schema","no_speech","quality_count","timing","text",
                     "raw_digest","ass_missing","ass_registry","srt_latest","subtitle_version","ref","gc","mirror",
                     "generation","token","expiry","owner","operation","cursor","parallel","auto_dub","collision"):
            x=fixture(root,export_ass=mode.startswith("ass_"));token=start(db,x);t,w,j=x["ids"]
            if mode=="bad_seg_hash":sql(f"UPDATE assets SET sha256=repeat('f',64) WHERE storage_key='{x['seg']}'")
            elif mode=="seg_missing":(root/x["seg"]).unlink()
            elif mode=="seg_depth":rewrite(x,x["seg"],b'{"ignored":'+b'['*128+b'0'+b']'*128+b'}')
            elif mode in ("schema","no_speech","quality_count","timing","text","raw_digest"):
                md=x["meta"]
                if mode=="schema":del md["render_display"]
                elif mode=="no_speech":md["no_speech"]=True
                elif mode=="quality_count":md["subtitle_quality"]["segment_count"]=3
                elif mode=="timing":md["render_display"][0]["end_ms"]=1199
                elif mode=="text":md["render_display"][0]["text"]="different"
                elif mode=="raw_digest":md["source_video_sha256"]="f"*64
                rewrite(x,x["seg"],json.dumps(md,ensure_ascii=False).encode())
            elif mode=="ass_missing":(root/x["ass"]).unlink()
            elif mode=="ass_registry":sql(f"UPDATE storage_objects SET state='deleting' WHERE storage_key='{x['ass']}'")
            elif mode=="srt_latest":sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','subtitle_srt','sub/{t}/foreign.srt',now()+interval '1 hour')")
            elif mode=="subtitle_version":sql(f"UPDATE subtitles SET version=1 WHERE storage_key='{x['key']}'")
            elif mode=="ref":sql(f"DELETE FROM storage_object_refs WHERE storage_key='{x['seg']}'")
            elif mode=="gc":sql(f"INSERT INTO storage_workdirs(path_key,task_id,workflow_id,state,due_at) VALUES('v2/sub/{t}','{t}','{w}','deleting',now())")
            elif mode=="mirror":sql(f"UPDATE subtitle_jobs SET lease_owner='other' WHERE id='{j}'")
            elif mode=="generation":sql(f"UPDATE vr2_workflows SET generation=3 WHERE id='{w}'")
            elif mode=="token":token=str(uuid4())
            elif mode=="expiry":release(x["ids"])
            elif mode=="owner":sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{t}'")
            elif mode=="operation":sql(f"UPDATE vr2_jobs SET operation_key='wrong:{j}' WHERE id='{j}'")
            elif mode=="cursor":sql(f"UPDATE vr2_workflows SET current_stage='render' WHERE id='{w}'")
            elif mode=="parallel":sql(f"UPDATE vr2_workflows SET configuration=configuration||'{{\"parallel_youdub\":true}}' WHERE id='{w}'")
            elif mode=="auto_dub":sql(f"UPDATE vr2_workflows SET configuration=configuration||'{{\"auto_dub_p2\":true}}' WHERE id='{w}'")
            elif mode=="collision":sql(f"INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,status,request_json,runtime_engine)"
                f" VALUES(gen_random_uuid(),'{w}','{t}','render',2,'vr2:{w}:render:2','pending','{{\"wrong\":true}}','rust-v2')")
            before=exact(x);p=complete(db,x,token)
            assert p.returncode!=0 and exact(x)==before,(mode,p.stderr)
            release(x["ids"])
        # An unchanged segment object OR exact workflow-ref row hold
        # crosses current native expiry; neither may fabricate settlement.
        for table in ("storage_objects","storage_object_refs"):
            x=fixture(root);token=start(db,x);t,w,j=x["ids"]
            sql(f"UPDATE vr2_jobs SET lease_until=clock_timestamp()+interval '8 seconds' WHERE id='{j}'")
            before=exact(x)
            holder=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                    stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,bufsize=1)
            pending=None
            try:
                holder.stdin.write(f"BEGIN; SELECT storage_key FROM {table} WHERE storage_key='{x['seg']}' FOR UPDATE; SELECT 'LOCKED';\n")
                holder.stdin.flush();assert holder.stdout.readline().strip()==x["seg"];assert holder.stdout.readline().strip()=="LOCKED"
                pending=subprocess.Popen([str(BINARY),"complete-snapshot",db,*x["ids"],token,"2",x["op"],str(root)],
                                         stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                for _ in range(40):
                    if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock'"
                           " AND query LIKE 'SELECT a.sha256,a.size_bytes::text FROM assets a JOIN storage_objects%')")=="t":break
                    assert pending.poll() is None;time.sleep(.1)
                else:raise AssertionError(f"snapshot completion didn't wait on {table}")
                assert sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t"
                while sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t":time.sleep(.1)
                holder.stdin.write("COMMIT;\\q\n");holder.stdin.flush();holder.wait(timeout=5);assert holder.returncode==0
                out,err=pending.communicate(timeout=10);assert pending.returncode!=0,(out,err)
                assert exact(x)==before
            finally:
                if holder.poll() is None:holder.terminate();holder.wait(timeout=5)
                if pending and pending.poll() is None:pending.kill();pending.communicate(timeout=5)
        print("PASS real segment registry/workflow-ref lock wait crosses native expiry; unchanged proof and stage",flush=True)
        x=fixture(root,True);token=start(db,x);t,w,j=x["ids"];before=exact(x)
        sql(f"""CREATE FUNCTION fixture_reject_snapshot() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.job_id='{j}' AND NEW.kind='job.succeeded' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END $$;
          CREATE TRIGGER fixture_reject_snapshot BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION fixture_reject_snapshot()""")
        try:assert complete(db,x,token).returncode!=0 and exact(x)==before
        finally:sql("DROP TRIGGER fixture_reject_snapshot ON workflow_events; DROP FUNCTION fixture_reject_snapshot()")
        with ThreadPoolExecutor(max_workers=4) as pool:results=list(pool.map(lambda _:complete(db,x,token),range(4)))
        assert all(p.returncode==0 for p in results),results
        assert len(snap(x)["events"])==1 and snap(x)["render"][0]=="pending"
        print("PASS metadata/schema/timing/source and artifact proof fences, unsupported gates/Render collision, post-lock expiry, atomic rollback and duplicate once-only completion",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
