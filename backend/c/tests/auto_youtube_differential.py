#!/usr/bin/env python3
"""Actual isolated V1 /auto/youtube Rust vs C; API-only, no Worker."""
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

PATH="/api/v1/auto/youtube"
def call(port,payload=None,*,raw=None,auth=True,mime="application/json"):
    body=raw if raw is not None else json.dumps(payload).encode()
    headers={"content-type":mime}
    if auth:headers["x-videoroll-v2-internal-token"]=f.TOKEN
    req=Request(f"http://127.0.0.1:{port}"+PATH,data=body,method="POST",headers=headers)
    try:r=urlopen(req,timeout=30)
    except HTTPError as e:r=e
    with r:
        text=r.read()
        try:value=json.loads(text)
        except ValueError:value=text.decode(errors="replace")
        return r.status,value

def snapshot(task):
    return json.loads(sql(f"""SELECT jsonb_build_object(
        'task',(SELECT jsonb_build_object('source_type',source_type,'canonical',source_url LIKE 'https://www.youtube.com/watch?v=%',
            'license',source_license,'proof',source_proof_url,'state',status,'priority',priority,'origin',origin_kind,
            'run_id_valid',origin_run_id~'^[a-f0-9]{{32}}$','restart',restart_generation,'created_by',created_by,
            'retry',retry_count,'owner',runtime_owner,'runtime_origin',runtime_origin) FROM tasks WHERE id='{task}'),
        'ingest',(SELECT jsonb_build_array(platform,published_at IS NULL) FROM ingested_videos WHERE task_id='{task}'),
        'flow',(SELECT jsonb_build_array(generation,state,current_stage,configuration) FROM vr2_workflows WHERE task_id='{task}'),
        'job',(SELECT jsonb_build_array(stage,generation,status,attempt_count,max_attempts,runtime_engine,request_json,
                    lease_token IS NULL,operation_key='vr2:'||workflow_id::text||':download:1')
                    FROM operation_inbox WHERE task_id='{task}' AND runtime_engine='rust-v2'),
        'event',(SELECT jsonb_build_array(kind,details->'generation',details->>'video_id'=(SELECT source_id FROM ingested_videos WHERE task_id='{task}'),
                    job_id IS NULL) FROM workflow_events WHERE workflow_id=(SELECT id FROM vr2_workflows WHERE task_id='{task}')))"""))

def foreign(video,visible):
    task=str(uuid4())
    sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status,runtime_owner)"
        f" VALUES('{task}','youtube','https://youtu.be/{video}','authorized','created','python');"
        f"INSERT INTO ingested_videos(id,platform,source_id,task_id) VALUES(gen_random_uuid(),'youtube','{video}','{task}')")
    if visible:sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES(gen_random_uuid(),'{task}',1,'failed','download')")
    return task

def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-auto-youtube-") as tmp:
        root=Path(tmp);rroot=root/"rust";croot=root/"c";rroot.mkdir();croot.mkdir()
        rust=f.start(f.RUST,rroot,db);c=None
        try:
            c=f.start(f.C,croot,db);rp=rust[2];cp=c[2]
            for idx,(license,proof,switch) in enumerate(((None,None,True),("own","https://example.invalid/proof",False),
                 ("cc","\u2003\t ",None),("unknown","http://example.invalid/p",True),(None,None,None))):
                value=[]
                for prefix,port in (("RustAuto",rp),("CAutoXXX",cp)):
                    video=prefix+f"{idx:03d}"
                    payload={"url":"https://youtu.be/"+video,"auto_publish":switch,"proof_url":proof,"ignored":"field"}
                    if idx==4:del payload["auto_publish"]
                    if license is not None:payload["license"]=license
                    code,body=call(port,payload)
                    assert code==201 and body["source_id"]==video and not body["deduped"] and body["pipeline_job_id"],(port,code,body)
                    assert set(body)=={"task_id","source_id","pipeline_job_id","deduped"}
                    state=snapshot(body["task_id"]);value.append(state)
                    assert state["task"]["license"]==(license or "authorized")
                    assert state["task"]["proof"]==(proof if proof and proof.strip() else None)
                    config={"legacy_auto_runtime_profile":True,"youtube_auto_policy_v1":True}
                    if switch is not None:config["auto_publish"]=switch
                    # Pre-fix Rust release ignored overrides. Compare all other fields unchanged.
                    if port==rp and state["flow"][3]=={"legacy_auto_runtime_profile":True}:
                        config={"legacy_auto_runtime_profile":True}
                    assert state["flow"]==[1,"running","download",config],state
                    expected={"task_id":body["task_id"],"pipeline_job_id":None,"deduped":True,"source_id":video}
                    assert call(port,{**payload,"auto_publish":not switch,"proof_url":"https://example.invalid/other"})==(200,expected)
                    assert snapshot(body["task_id"])==state
                    state["flow"][3].pop("auto_publish",None)
                    state["flow"][3].pop("youtube_auto_policy_v1",None)
                assert value[0]==value[1],value
            print("PASS exact admission DTO, canonical source, durable task/dedupe/proof/job/event and saved runtime policy",flush=True)
            # Rust and C compete on one source; one fresh task only.
            video="CrossAuto01";payload={"url":"https://www.youtube.com/watch?v="+video,"proof_url":"https://example.invalid/one"}
            with ThreadPoolExecutor(max_workers=6) as pool:
                results=list(pool.map(lambda port:call(port,payload),[rp,cp,rp,cp,cp,rp]))
            assert sorted(x[0] for x in results)==[200]*5+[201],results
            assert len({x[1]["task_id"] for x in results})==1
            assert sql(f"SELECT count(*) FROM ingested_videos WHERE source_id='{video}'")=="1"
            assert sql(f"SELECT count(*) FROM tasks WHERE source_url='https://www.youtube.com/watch?v={video}'")=="1"
            for idx,visible in enumerate((False,True)):
                for prefix,port in (("RustForX",rp),("CForXXXX",cp)):
                    video=prefix+f"{idx:03d}";task=foreign(video,visible)
                    status,body=call(port,{"url":"https://youtu.be/"+video})
                    if visible:assert status==200 and body["deduped"] and body["task_id"]==task and body["pipeline_job_id"] is None
                    else:assert status==409 and body=={"detail":"conflict: YouTube video belongs to the original V1 workflow"},(port,status,body)
            print("PASS shared Rust/C source lock and ownership-visible dedupe; no foreign admission",flush=True)
            # Malformed serde requests and domain rejection must not write.
            total=sql("SELECT count(*) FROM tasks")
            bad=[({"url":"https://youtu.be/Reject00001","license":"bogus"},400),
                 ({"url":"https://youtu.be/Reject00001","proof_url":"not-a-url"},400),
                 ({"url":"https://youtu.be/Reject00001","proof_url":"https://user:secret@example.invalid"},400),
                 ({"url":"https://youtu.be/Reject00001","proof_url":"ftp://example.invalid/x"},400),
                 ({"url":"https://youtu.be/Reject00001","proof_url":"https://example.invalid/"+'x'*2048},400),
                 ({"url":"https://example.invalid/watch?v=Reject00001"},400),
                 ({"url":"https://youtu.be/short"},400),({"url":None},422),
                 ({},422),({"url":"https://youtu.be/Reject00001","license":None},422),
                 ({"url":"https://youtu.be/Reject00001","auto_publish":"true"},422),
                 ({"url":"https://youtu.be/Reject00001","proof_url":1},422)]
            for payload,status in bad:
                rr,cc=call(rp,payload),call(cp,payload)
                assert rr[0]==cc[0]==status,(payload,rr,cc)
                if status==400:assert rr==cc,(payload,rr,cc)
            for port in (rp,cp):
                assert call(port,raw=b'{"url":"https://youtu.be/Reject00001","url":"https://youtu.be/Reject00002"}')[0]==422
                assert call(port,raw=b'{')[0]==400
                denied=call(port,{"url":"https://youtu.be/Reject00001"},auth=False)
                assert denied==(401,{"detail":"not authorized"}),(port,denied)
                assert call(port,{"url":"https://youtu.be/Reject00001"},mime="text/plain")[0]==415
            assert sql("SELECT count(*) FROM tasks")==total
            # Force eventual enqueue failure at final event write; no partial
            # task, source ledger, workflow or inbox survives.
            sql("""CREATE FUNCTION auto_youtube_event_failure() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN IF NEW.kind='workflow.started' AND NEW.details->>'video_id' LIKE 'FailAuto%'
                THEN RAISE EXCEPTION 'fixture event failure'; END IF; RETURN NEW; END $$;
                CREATE TRIGGER auto_youtube_event_failure BEFORE INSERT ON workflow_events
                FOR EACH ROW EXECUTE FUNCTION auto_youtube_event_failure()""")
            for port,video in ((rp,"FailAuto001"),(cp,"FailAuto002")):
                assert call(port,{"url":"https://youtu.be/"+video})[0]==500
                assert sql(f"SELECT count(*) FROM ingested_videos WHERE source_id='{video}'")=="0"
                assert sql(f"SELECT count(*) FROM tasks WHERE source_url='https://www.youtube.com/watch?v={video}'")=="0"
            sql("DROP TRIGGER auto_youtube_event_failure ON workflow_events; DROP FUNCTION auto_youtube_event_failure()")
            assert sql("SELECT count(*) FROM tasks")==total
            assert sql("SELECT count(*) FROM assets")=="0"
            assert sql("SELECT count(*) FROM publish_jobs")=="0"
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print("PASS domain/typed rejection, internal auth, transaction rollback, no Worker/media/publish",flush=True)
        finally:
            if c:f.stop(c)
            f.stop(rust)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
