#!/usr/bin/env python3
"""Actual canonical standalone POST subtitle/jobs, both browser/HMAC roles.
No Worker, provider, model, external network or real media/account data.
Use exact reviewed artifacts, private net/mnt, owned Unix-only PG.
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import tempfile
import subprocess
import time
from uuid import uuid4
HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[2]
RUST_REF="8c265a10d8cf5ad646abe5a055201677ab93a3a2"
BORROWED={
    "subtitle_retranslate_completion_differential.py":"a0d0a377c6c22a84ecfb16fbd19fef236ab7f6ae4b50190082cdcf48925727ec",
    "subtitle_intel_hardware_differential.py":"eee5828cd5dea7ae0fa42b1adad749e245df951d05aee93e6439daf82f9eeac4",
    "canonical_import_presets_wire.py":"36c90a0a80b989d1a8de9026b6ad2bf06a7bbc49f98bfcb989ecd35fa77605f6",
    "subtitle_embedding_dir_error_differential.py":"e6422ea376a7d16af5d263214d5b582b09f0bfd62b02cce55a8d99351746e394",
}
def digest(path):
    with path.open("rb") as stream:return hashlib.file_digest(stream,"sha256").hexdigest()
def borrowed_fence():
    if not __debug__:raise RuntimeError("fixture assertions required")
    assert all(digest(HERE/name)==sha for name,sha in BORROWED.items())
borrowed_fence() # Before imports: never execute an unfenced borrowed module.
import subtitle_intel_hardware_differential as isolation
import subtitle_retranslate_completion_differential as selective

def git(*args):
    return subprocess.check_output(["git","-C",str(ROOT),*args])
def source_fence():
    borrowed_fence()
    assert digest(Path(__file__).resolve())==os.environ["VIDEOROLL_B79_WIRE_SHA256"]
    assert git("rev-parse","HEAD").decode().strip()==os.environ["VIDEOROLL_B79_HEAD"]
    assert hashlib.sha256(git("diff","--binary","HEAD")).hexdigest()==os.environ["VIDEOROLL_B79_DIRTY_SHA256"]
    assert not git("ls-files","--others","--exclude-standard")
    # Reused original binary was built before an unrelated Bilibili-only
    # Rust addition. All admission/guard/schema source remains unchanged.
    assert git("diff","--name-only",RUST_REF,"HEAD","--","rust/").decode().splitlines()==["rust/src/bilibili_batch_reconcile_v1.rs"]
    closure=("subtitle_jobs_create_v1","legacy_contracts","storage","task_manual","subtitle_resume_v1",
             "subtitle_retranslate_v1","social_publish","scheduler","domain","auth","api","browser_gateway_v1",
             "legacy_service_v1","parity","config","settings","providers","outbox_dispatcher","maintenance_publish_timeout_v1",
             "media/index_translate","media/youtube_subtitles","error","lib")
    for path in [f"rust/src/{name}.rs" for name in closure]+["rust/Cargo.toml","rust/Cargo.lock","rust/docs/LEGACY_ROUTE_CATALOG.json"]:
        assert git("hash-object",path)==git("rev-parse",RUST_REF+":"+path)


P="/subtitle/jobs"
write=selective.write
literal=selective.literal
normalize=selective.normalized

class PrivatePG(isolation.PrivatePG):
    LABEL="org.videoroll.fixture.b79"
    def __init__(self,root,env):
        super().__init__(root,env)
        self.name="vr-b79-subtitle-"+self.owner
    snapshot=selective.OwnedPG.snapshot

def call(item,body,*,auth=True,content_type="application/json",raw=None):
    instance,_,role,_=item
    headers={}
    if content_type is not None:headers["Content-Type"]=content_type
    if auth:headers.update(isolation.API if role=="api" else isolation.HMAC)
    data=raw if raw is not None else json.dumps(body,ensure_ascii=False).encode()
    # Explicit numeric loopback TCP only; no proxy or redirect machinery,
    # and no Location-bearing response is accepted.
    conn=http.client.HTTPConnection("127.0.0.1",instance[2],timeout=20)
    try:
        conn.request("POST",("/api/v1" if role=="api" else "")+P,body=data,headers=headers)
        r=conn.getresponse()
        assert r.getheader("Location") is None and not 300<=r.status<400
        blob=r.read(65537);assert len(blob)<=65536
        mime=r.getheader("Content-Type")
        def unique(entries):
            result={}
            for k,v in entries:assert k not in result;result[k]=v
            return result
        value=json.loads(blob,object_pairs_hook=unique) if mime and mime.startswith("application/json") else blob.decode("utf-8")
        return r.status,mime,value
    finally:conn.close()

def asset(pg,root,task,kind,key,data,create=True):
    path=root/key
    assert path.is_relative_to(root)
    if create:path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(data)
    digest=hashlib.sha256(data).hexdigest()
    write(pg,f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) "
             f"VALUES(gen_random_uuid(),'{task}','{kind}','{key}','{digest}',{len(data)})")
    return digest

UNSET=object()
def seed(pg,root,*,owner="rust",status="downloaded",origin="local",created_by=None,
         prior=UNSET,prior_state="failed",prior_stage="render",legacy=None,
         native=True,raw=True,srt=False,legacy_resume=False):
    t,w,j=map(str,(uuid4(),uuid4(),uuid4()))
    creator="NULL" if created_by is None else "'"+created_by+"'"
    write(pg,f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,origin_kind,created_by) "
             f"VALUES('{t}','local','own','{status}','{owner}','{origin}',{creator})")
    if prior is not UNSET:
        write(pg,f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) "
                 f"VALUES('{w}','{t}',4,'{prior_state}','{prior_stage}',{literal(prior)})")
    key=f"v2/raw/{t}/original.mp4" if native else f"raw/{t}/video.mp4"
    data=b"synthetic media bytes";digest=hashlib.sha256(data).hexdigest()
    if raw:asset(pg,root,t,"video_raw",key,data)
    if srt:asset(pg,root,t,"subtitle_srt",f"sub/{t}/fixture.srt",b"synthetic historical SRT")
    if legacy:write(pg,f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key) VALUES('{j}','{t}','{legacy}','fixture:{j}')")
    if legacy_resume:
        assert legacy=="failed" and not native
        a=json.dumps([{"start":0.0,"end":1.0,"text":"synthetic source"}]).encode()
        b=json.dumps([{"start":0.0,"end":1.0,"text":"synthetic translated"}]).encode()
        source=f"sub/{t}/segments_{hashlib.sha256(a).hexdigest()[:16]}_0123456789ab.json"
        final=f"sub/{t}/subtitle_segments_{hashlib.sha256(b).hexdigest()[:16]}_0123456789ab.json"
        asset(pg,root,t,"segments_json",source,a);asset(pg,root,t,"segments_json",final,b)
        old={"input":{"key":key},"artifacts":{"source_segments_key":source,"final_subtitle_segments_key":final},"translate":{"enabled":True}}
        write(pg,f"UPDATE subtitle_jobs SET request_json={literal(old)} WHERE id='{j}'")
    return (t,w,j,key,digest)

def request_for(seed,extra):
    return {"task_id":seed[0],"input":{"key":seed[3]},**(extra(seed) if callable(extra) else extra)}

def rows(pg,t):
    # Full task-local ledgers and ownership, no other task data in output.
    pieces=[]
    for table,where,order in [
        ("tasks",f"id='{t}'","id"),("vr2_workflows",f"task_id='{t}'","generation"),
        ("operation_inbox",f"task_id='{t}'","generation,id"),
        ("workflow_events",f"workflow_id IN (SELECT id FROM vr2_workflows WHERE task_id='{t}')","kind,id"),
        ("assets",f"task_id='{t}'","kind,storage_key,sha256,size_bytes,id"),("storage_object_refs",f"owner_id='{t}'","storage_key,role"),
        ("subtitle_jobs",f"task_id='{t}'","id"),("publish_jobs",f"task_id='{t}'","id"),
        ("publish_batches",f"task_id='{t}'","id")]:
        pieces.extend([f"'{table}'",f"(SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY {order}),'[]') FROM {table} x WHERE {where})"])
    return json.loads(pg.sql("SELECT jsonb_build_object("+",".join(pieces)+")"))

def same_ledger(pg,seeds):
    states=[rows(pg,s[0]) for s in seeds]
    for state in states:
        assert state["publish_batches"]==state["publish_jobs"]==[]
    normalized=[normalize(state,s) for state,s in zip(states,seeds)]
    assert all(x==normalized[0] for x in normalized[1:]),normalized
    return states

def compare_receipts(results,seeds,states,expected):
    assert all(r[0]==expected for r in results),results
    if expected==200:
        assert all(r[1]=="application/json" and set(r[2])=={"job_id","status"} for r in results)
        statuses={r[2]["status"] for r in results};assert len(statuses)==1,results
        for r,s,state in zip(results,seeds,states):
            assert any(row["id"]==r[2]["job_id"] for table in ("operation_inbox","subtitle_jobs") for row in state[table]),r
    else:assert all(r==results[0] for r in results[1:]),results

def main():
    assert __debug__
    isolation.private_namespace()
    source_fence()
    rust=isolation.artifact("VIDEOROLL_RUST_TEST_BINARY","VIDEOROLL_B79_RUST_SHA256")
    c=isolation.artifact("VIDEOROLL_C_TEST_BINARY","VIDEOROLL_B79_C_SHA256")
    root=Path(tempfile.mkdtemp(prefix="vr-b79-subtitle-",dir="/tmp"))
    initial=root.stat();identity=(initial.st_dev,initial.st_ino)
    instances=[];retired=[];cleanup_errors=[];success=False
    print("Owned B79 root",root,flush=True)
    env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C",
        "VIDEOROLL_V2_INDEX_ENDPOINT":"http://127.0.0.1:9/v1/chat/completions",
        "VIDEOROLL_V2_NATIVE_OUTBOX_ONLY":"true","VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH":"true",
        "VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH":"true"}
    pg=PrivatePG(root,env)
    try:
        db=pg.start();pg.verify(pg.container)
        for role in ("api","service"):
            for binary in (rust,c):
                home=root/(("rust" if binary==rust else "c")+"-"+role);home.mkdir()
                instance=isolation.launch(binary,home,db,role,env)
                item=(instance,home,role,binary==c);instances.append(item);isolation.ready(instance)
        selective.settings(pg)
        pairs=refusals=chrono_disconnects=chrono_http500=0
        def chrono_group(seeds):
            nonlocal chrono_disconnects,chrono_http500
            expected=(500,"application/json",{"detail":"internal server error"})
            for m,s in zip(instances,seeds):
                # SQLx binary decoding of the synthetic infinity timestamp
                # can panic inside Chrono before AppError::into_response.
                # Count only the genuine observed disconnect with fresh log
                # category, never fabricate a Rust HTTP 500.
                owned_log=m[1]/"api.log";offset=owned_log.stat().st_size
                try:result=call(m,request_for(s,{}))
                except http.client.RemoteDisconnected:
                    assert not m[3],"C must return its safe HTTP 500"
                    deadline=time.monotonic()+1.0
                    fresh=b""
                    while time.monotonic()<deadline:
                        end=owned_log.stat().st_size
                        assert offset<=end<=offset+65536,"fresh overflow log exceeds bound"
                        with owned_log.open("rb") as stream:
                            stream.seek(offset);fresh=stream.read(65536)
                        if b"NaiveDateTime + TimeDelta" in fresh and b"overflowed" in fresh:break
                        time.sleep(.025)
                    assert b"NaiveDateTime + TimeDelta" in fresh and b"overflowed" in fresh,"missing fresh Chrono panic category"
                    chrono_disconnects+=1
                else:
                    assert result==expected,result
                    if not m[3]:chrono_http500+=1
                assert isolation.request(m[0][2],"/health",{},2)[0]==200

        def seed_group(**kw):return [seed(pg,m[1],**kw) for m in instances]
        def run_group(seeds,extra={},**args):
            req=[request_for(s,extra) for s in seeds]
            with ThreadPoolExecutor(max_workers=4) as pool:
                return [x.result() for x in [pool.submit(call,m,b,**args) for m,b in zip(instances,req)]]
        def refuse(expected_status,extra={},*,seeds=None,**kw):
            nonlocal refusals
            seeds=seed_group(**kw) if seeds is None else seeds
            before=pg.snapshot();got=run_group(seeds,extra)
            assert all(r==got[0] and r[0]==expected_status for r in got),got
            assert pg.snapshot()==before
            refusals+=1
        def positive(extra={},*,seeds=None,**kw):
            nonlocal pairs
            seeds=seed_group(**kw) if seeds is None else seeds
            got=run_group(seeds,extra)
            assert all(r[0]==200 for r in got),got
            state=same_ledger(pg,seeds)
            compare_receipts(got,seeds,state,200)
            assert all(r[2]["status"]=="queued" for r in got)
            pairs+=1;return seeds,got,state
        # Authentication and JSON media type cannot enter admission.
        seeds=seed_group()
        before=pg.snapshot()
        for m,s in zip(instances,seeds):
            assert call(m,request_for(s,{}),auth=False)[0]==401
        bad=run_group(seeds,content_type="text/plain")
        assert all(r==bad[0] and r[0]==415 for r in bad),bad
        for m,s in zip(instances,seeds):
            assert call(m,{},raw=b"{")[0]==400
        assert pg.snapshot()==before
        # Last duplicate decoded key and normalized map order before config.
        seeds=seed_group()
        got=[]
        for m,s in zip(instances,seeds):
            body=b'{"runtime_profile":true,"runtime_profile":false,'+json.dumps(request_for(s,{})).encode()[1:]
            got.append(call(m,{},raw=body))
        states=same_ledger(pg,seeds);compare_receipts(got,seeds,states,200)
        assert all(x["vr2_workflows"][-1]["configuration"]["standalone_subtitle_runtime_profile"] is False for x in states)
        pairs+=1
        defaults=positive()
        explicit={"asr":{"engine":"openvino","model":"fixture","language":"en"},"translate":{"enabled":True,"batch_size":8,"bilingual":True},
                  "output":{"formats":["srt","ass"],"render":{"burn_in":True,"video_codec":"h264","video_crf":27}}}
        positive(explicit,prior={"subtitle":{"stale":1},"render":{"old":1},"after_render_publish":{"stale":1},
            "auto_dub_p2":True,"dubbing":{"stale":True},"parallel_echo":True,"sentinel":"retained"})
        positive({"after_render":{"publish":True,"runtime_profile":True}},origin="youtube_home_scan")
        positive({},created_by="auto_youtube;fixture")
        positive({"runtime_profile":False},origin="auto_youtube")
        for value in (None,[],[1,2],"sentinel",5,True):
            _,_,state=positive(prior=value)
            assert all(x["vr2_workflows"][-1]["configuration"]==value for x in state)
        positive(native=False)
        typed_seeds,_,_=positive({"translate":{"batch_size":1}})
        typed_ids=",".join("'"+s[0]+"'" for s in typed_seeds)
        write(pg,f"UPDATE vr2_workflows SET configuration=jsonb_set(configuration,'{{subtitle,translate_batch_size}}','1.0'::jsonb) WHERE task_id IN ({typed_ids})")
        refuse(409,{"translate":{"batch_size":1}},seeds=typed_seeds)
        resume=positive({"resume":True},native=False,legacy="failed",legacy_resume=True,srt=True)
        assert all(x["vr2_workflows"][-1]["configuration"]["subtitle_resume_plan"]["original_translated"] for x in resume[2])
        payload={"platforms":["bilibili"],"meta":{"title":"Synthetic admission","typeid":1,"tags":["fixture"],"copyright":1},
                 "platform_options":{"bilibili":{"typeid_mode":"meta"}}}
        after=positive({"after_render":{"publish":True,"publish_payload":payload}})
        assert all(x["vr2_workflows"][-1]["configuration"]["auto_publish"] for x in after[2])
        canonical={"account_id":None,"platforms":payload["platforms"],"account_ids":{},"video_key":None,
                   "video_parts":None,"cover_key":None,"typeid_mode":None,"meta":payload["meta"],
                   "platform_meta":{},"platform_options":payload["platform_options"],
                   "skip_review":False,"force_retry":False,"fresh_batch":False}
        assert all(x["vr2_workflows"][-1]["configuration"]["after_render_publish"]==canonical for x in after[2])
        explicit_payload={**canonical,"video_key":"","cover_key":"","video_parts":[]}
        explicit_after={"after_render":{"publish":True,"payload":explicit_payload}}
        # Explicit empty options map/key/parts and omitted Options must
        # serialize identically, including active replay without new rows.
        other=positive(explicit_after)
        assert all(x["vr2_workflows"][-1]["configuration"]["after_render_publish"]==canonical for x in other[2])
        before=pg.snapshot()
        assert run_group(after[0],explicit_after)==after[1]
        assert run_group(other[0],{"after_render":{"publish":True,"publish_payload":payload}})==other[1]
        assert pg.snapshot()==before
        # Value last-wins even within typed publish payload, with exact ledger.
        seeds=seed_group();got=[]
        for m,s in zip(instances,seeds):
            body=json.dumps(request_for(s,{"after_render":{"publish":True,"publish_payload":payload}})).encode()
            old=b'"platforms":';assert body.count(old)==1
            body=body.replace(old,b'"platforms":null,"platforms":',1)
            got.append(call(m,{},raw=body))
        state=same_ledger(pg,seeds);compare_receipts(got,seeds,state,200)
        assert all(x["vr2_workflows"][-1]["configuration"]["after_render_publish"]==canonical for x in state)
        pairs+=1
        # Preserve UUID spelling, meta and maps without semantic rewriting.
        account="0123456789ABCDEF0123456789ABCDEF"
        custom={**payload,"account_id":account,"account_ids":{"bilibili":account},
                "platform_meta":{"bilibili":payload["meta"]},"video_key":"synthetic/video.mp4",
                "cover_key":"synthetic/cover.jpg","typeid_mode":"meta"}
        custom_state=positive({"after_render":{"publish":True,"publish_payload":custom}})[2]
        assert all(x["vr2_workflows"][-1]["configuration"]["after_render_publish"]=={**canonical,**custom} for x in custom_state)
        for bad in ({"unknown":1},{"platforms":"bilibili"},{"account_ids":None},{"account_ids":{"bilibili":1}},
                    {"force_retry":None},{"video_parts":{}},{"platforms":["bilibili","bilibili"]},
                    {"video_parts":[{}]},{"video_key":"bad/../file"}):
            refuse(400,{"after_render":{"publish":True,"publish_payload":{**payload,**bad}}})
        # Actual mode0 selective delegates original aligned snapshot semantics.
        sel=[selective.seed(pg,m[1]) for m in instances]
        sel=[(s[0],s[1],s[2],f"v2/raw/{s[0]}/original.mp4",s[4]) for s in sel]
        extra={"runtime_profile":False,"selective_retranslate":{"indices":[1,2,1]}}
        selected=positive(extra,seeds=sel)
        assert all(x["vr2_workflows"][-1]["configuration"]["selective_retranslate"]["indices"]==[1,2] for x in selected[2])
        for invalid in ({"resume":None},{"output_prefix":"bad"},{"input":{"key":"v2/raw/../bad"}},
                        {"translate":{"batch_size":51}},{"output":{"formats":["vtt"]}},
                        {"asr":{"engine":"auto","model":"invalid"}},{"unexpected":True},
                        {"after_render":{"publish":True}},{"runtime_profile":"true"}):
            refuse(400,invalid)
        refuse(409,lambda s:{"input":{"key":f"v2/raw/{s[0]}/other.mp4"}})
        refuse(409,raw=False);refuse(409,srt=True)
        for state in ("published","canceled","publishing"):refuse(409,status=state)
        refuse(404,owner="python",legacy="running") # invisible task even with legacy owner
        invalid_base={"selective_retranslate":{"indices":[1],"base_translated_segments_key":12}}
        refuse(400,invalid_base)
        refuse(404,invalid_base,owner="python",legacy="running")
        refuse(409,lambda s:{**invalid_base,"input":{"key":f"v2/raw/{s[0]}/other.mp4"}})
        for state in ("paused","unknown"):refuse(409,prior={},prior_state=state)
        refuse(409,prior={},prior_state="running",prior_stage="render")
        refuse(400,{"after_render":{"publish":True,"runtime_profile":True}})
        # Visible Python task with original active row: early reuse before raw.
        seeds=seed_group(owner="python",prior={},legacy="running")
        before=pg.snapshot()
        got=run_group(seeds,lambda s:{"input":{"key":f"v2/raw/{s[0]}/older.mp4"}})
        assert all(r[0]==200 and r[2]=={"job_id":s[2],"status":"running"} for r,s in zip(got,seeds)),got
        assert pg.snapshot()==before
        before=pg.snapshot()
        got=run_group(seeds,invalid_base)
        assert all(r[0]==200 and r[2]=={"job_id":s[2],"status":"running"} for r,s in zip(got,seeds)),got
        assert pg.snapshot()==before
        # Invalid task timestamps decode before legacy early reuse.
        seeds=seed_group(legacy="running")
        ids=",".join("'"+s[0]+"'" for s in seeds)
        write(pg,f"UPDATE tasks SET created_at='infinity' WHERE id IN ({ids})")
        before=pg.snapshot()
        chrono_group(seeds)
        assert pg.snapshot()==before,"pre-read overflow must not mutate any row"
        seeds=seed_group(prior={})
        ids=",".join("'"+s[0]+"'" for s in seeds)
        write(pg,f"UPDATE vr2_workflows SET configuration='{{\"bad\":1e309}}'::jsonb WHERE task_id IN ({ids})")
        refuse(500,seeds=seeds)
        # Same-generation replay, changed settings, terminal receipt mapping.
        for sset,original,_ in (defaults,selected):
            is_sel=sset is selected[0]
            req=extra if is_sel else {}
            before=pg.snapshot()
            for m,s,r in zip(instances,sset,original):
                with ThreadPoolExecutor(max_workers=4) as pool:
                    replay=list(pool.map(lambda _:call(m,request_for(s,req)),range(4)))
                assert replay==[r]*4,replay
            assert pg.snapshot()==before
            refuse(409,{"selective_retranslate":{"indices":[2]}} if is_sel else {"translate":{"enabled":True}},seeds=sset)
            for state,want in (("running",200),("succeeded",200),("failed",409 if is_sel else 200),("unknown",409)):
                for result in original:write(pg,f"UPDATE vr2_jobs SET state='{state}' WHERE id='{result[2]['job_id']}'")
                before=pg.snapshot()
                got=run_group(sset,req)
                if want==200:assert all(r[0]==200 and r[2]["status"]==state for r in got),got
                else:assert all(r==got[0] and r[0]==want for r in got),got
                assert pg.snapshot()==before
        # New concurrent submissions share the exact task lock across API and HMAC.
        for api,service in ((instances[0],instances[2]),(instances[1],instances[3])):
            s=seed(pg,api[1]);body=request_for(s,{})
            with ThreadPoolExecutor(max_workers=4) as pool:
                got=list(pool.map(lambda i:call(api if i%2==0 else service,body),range(8)))
            assert all(r==got[0] and r[0]==200 for r in got),got
            state=rows(pg,s[0]);assert len(state["vr2_workflows"])==len(state["operation_inbox"])==1
        # Inject postcommit states via disposable PG triggers only.
        for mode,want in (("failed",200),("missing",502),("rollback",500),("deferred",500),("workflow_invalid",500)):
            seeds=seed_group();ids=",".join("'"+s[0]+"'" for s in seeds)
            action={"failed":"NEW.status='failed'; RETURN NEW;","missing":"RETURN NULL;",
                    "rollback":"RAISE EXCEPTION 'synthetic admission failure';","deferred":"RAISE EXCEPTION 'synthetic deferred failure';",
                    "workflow_invalid":"NEW.created_at='infinity'; RETURN NEW;"}[mode]
            table="pipeline_runs" if mode=="workflow_invalid" else "operation_inbox"
            timing="CREATE CONSTRAINT TRIGGER b79_fault AFTER INSERT" if mode=="deferred" else "CREATE TRIGGER b79_fault BEFORE INSERT"
            tail=" DEFERRABLE INITIALLY DEFERRED" if mode=="deferred" else ""
            write(pg,f"CREATE FUNCTION b79_fault() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN IF NEW.task_id IN ({ids}) THEN {action} END IF; RETURN NEW; END $$; {timing} ON {table}{tail} FOR EACH ROW EXECUTE FUNCTION b79_fault()")
            try:
                before=pg.snapshot()
                if mode=="workflow_invalid":
                    chrono_group(seeds)
                    states=same_ledger(pg,seeds)
                    assert all(len(x["vr2_workflows"])==1 and x["vr2_workflows"][0]["created_at"]=="infinity"
                               and len(x["operation_inbox"])==1 and x["tasks"][0]["status"]=="downloaded" for x in states)
                    committed=pg.snapshot()
                    assert committed!=before
                    # The already committed active generation must remain
                    # unmodified on repeating the same request.
                    chrono_group(seeds)
                    assert pg.snapshot()==committed
                else:
                    got=run_group(seeds)
                    states=same_ledger(pg,seeds);compare_receipts(got,seeds,states,want)
                    if mode in ("rollback","deferred"):assert pg.snapshot()==before and all(not x["vr2_workflows"] for x in states)
                    else:
                        assert all(len(x["vr2_workflows"])==1 and x["tasks"][0]["status"]=="downloaded" for x in states)
                        if mode=="failed":assert all(r[2]["status"]=="failed" for r in got)
                        if mode=="missing":assert all(not x["operation_inbox"] for x in states)
            finally:write(pg,f"DROP TRIGGER b79_fault ON {table}; DROP FUNCTION b79_fault()")
        # Selective mode0 must not admit a failed newly committed stage
        # as ordinary failed-success; both selective and ordinary missing
        # receipt cases leave the committed workflow intact.
        for mode,want in (("failed",409),("missing",502)):
            seeds=[selective.seed(pg,m[1]) for m in instances]
            seeds=[(s[0],s[1],s[2],f"v2/raw/{s[0]}/original.mp4",s[4]) for s in seeds]
            ids=",".join("'"+s[0]+"'" for s in seeds)
            action="NEW.status='failed'; RETURN NEW;" if mode=="failed" else "RETURN NULL;"
            write(pg,f"CREATE FUNCTION b79_selective_fault() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN IF NEW.task_id IN ({ids}) AND NEW.generation=2 THEN {action} END IF; RETURN NEW; END $$; CREATE TRIGGER b79_selective_fault BEFORE INSERT ON operation_inbox FOR EACH ROW EXECUTE FUNCTION b79_selective_fault()")
            try:
                got=run_group(seeds,extra)
                states=same_ledger(pg,seeds);compare_receipts(got,seeds,states,want)
                assert all(len(x["vr2_workflows"])==2 for x in states)
                assert all(len(x["operation_inbox"])==(2 if mode=="failed" else 1) for x in states)
            finally:write(pg,"DROP TRIGGER b79_selective_fault ON operation_inbox; DROP FUNCTION b79_selective_fault()")
        # Do not overlap four extra traced listeners with the original
        # quartet. Exact independent stop/trace/absence in all cases.
        for m in reversed(instances):
            # Record attempted shutdown before the only signalling call;
            # an uncertain stop is never retried by finally.
            retired.append(m)
            try:isolation.stop_owned(m[0])
            except BaseException as e:
                cleanup_errors.append("transition stop "+type(e).__name__)
                raise
            isolation.traced_children_absent(m[0])
        native_disabled=dict(env,VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH="false")
        instances.clear()
        for role in ("api","service"):
            for binary in (rust,c):
                home=root/(("rust" if binary==rust else "c")+"-no-mixed-"+role);home.mkdir()
                instance=isolation.launch(binary,home,db,role,native_disabled)
                item=(instance,home,role,binary==c);instances.append(item);isolation.ready(instance)
        refuse(409,{"after_render":{"publish":True,"publish_payload":payload}})
        success=True
        assert chrono_disconnects+chrono_http500==6
        print(f"PASS {pairs} complete standalone Rust/C positives across browser+HMAC, {refusals} exact unchanged refusal cases, active/receipt/rollback/concurrency and no publication ledgers; Chrono: {chrono_disconnects} genuine Rust overflow disconnect holds, {chrono_http500} actual Rust HTTP500 results, C500 and health/ledger invariant",flush=True)
    finally:
        for m in reversed(instances+[m for m in retired if m not in instances]):
            if m not in retired:
                try:isolation.stop_owned(m[0])
                except Exception as e:cleanup_errors.append("stop "+type(e).__name__)
            try:isolation.traced_children_absent(m[0])
            except Exception as e:cleanup_errors.append("absence "+type(e).__name__)
            try:isolation.trace_check(m[0],pg.socket,root/"NEVER_EXECUTE",0,m[3])
            except Exception as e:cleanup_errors.append("trace "+type(e).__name__)
        try:pg.close()
        except Exception as e:cleanup_errors.append("PG "+type(e).__name__)
        try:
            source_fence()
            assert isolation.artifact("VIDEOROLL_RUST_TEST_BINARY","VIDEOROLL_B79_RUST_SHA256")==rust
            assert isolation.artifact("VIDEOROLL_C_TEST_BINARY","VIDEOROLL_B79_C_SHA256")==c
        except Exception as e:cleanup_errors.append("post-fence "+type(e).__name__)
        if success and not cleanup_errors:
            current=root.lstat()
            assert root.parent==Path("/tmp") and root.name.startswith("vr-b79-subtitle-") and (current.st_dev,current.st_ino)==identity
            shutil.rmtree(root);assert not root.exists()
            print("PASS exact private process/PG/temp cleanup",flush=True)
        else:print("HOLD retained B79 root",root,cleanup_errors,flush=True)
        assert not cleanup_errors
if __name__=="__main__":main()