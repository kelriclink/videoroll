#!/usr/bin/env python3
"""Canonical manual dubbing admission: isolated API-only Rust/C, no execution."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
from uuid import UUID, uuid4

import dubbing_retry_completion_differential as retry
import subtitle_resume_action_differential as base
from knowledge_canonical_get_differential import namespace_check, PATH, request as health

sql,lit,js=retry.sql,retry.lit,retry.js
P1_INVALID,P1_BLOCK=retry.P1_INVALID,retry.P1_BLOCK
MODEL="youdub:voxcpm2"
MOSS="youdub:moss-tts"
ECHO="index-echo:s2st"

class StartupOwnedPG(retry.OwnedPG):
    """B83 only: the inherited init must not exec before final socket identity."""
    def __init__(self,root,env):
        super().__init__(root,env)
        self.startup=False;self.ready=False

    def init(self):
        self.startup=True
        try:
            super().init()
            self.ready=True
        finally:self.startup=False

    def inspect(self):
        final=(999,0,0o1775)
        if self.startup:
            # Fixture.init's first inspect gates all subsequent Docker execs.
            # Observe transitions only on the same already-created container
            # and exact bind; intermediate tuples never authorize operations.
            assert self.container is not None
            deadline=time.monotonic()+5
            for attempt in range(10):
                assert retry.identity(self.root)==self.root_id
                assert retry.identity(self.sock)[:2]==self.sock_id[:2]
                owner=base.OwnedPG.inspect(self)
                assert owner==self.container
                mounts=json.loads(subprocess.run(self.docker("inspect","--format","{{json .Mounts}}",owner),
                    env=self.env,check=True,capture_output=True,text=True,timeout=5).stdout)
                binds=[m for m in mounts if m["Type"]=="bind"]
                assert len(binds)==1 and binds[0]["Source"]==str(self.sock)
                assert binds[0]["Destination"]=="/var/run/postgresql" and binds[0]["RW"] is True
                assert retry.identity(self.root)==self.root_id
                current=retry.identity(self.sock)
                assert current[:2]==self.sock_id[:2]
                if current[2:]==final:
                    # Last independent inherited exact check; require final
                    # again before returning to inherited init.
                    assert super().inspect()==owner
                    assert retry.identity(self.sock)==current
                    return owner
                if attempt==9 or time.monotonic()>=deadline:break
                time.sleep(.1)
            raise AssertionError("owned PG socket startup final identity unavailable")
        owner=super().inspect()
        # After startup, SQL and ordinary cleanup require exact final tuple.
        # On startup failure existing initial/final-only cleanup is unchanged.
        if self.ready and owner is not None:
            assert retry.identity(self.sock)==self.sock_id[:2]+final
        return owner

def call(port,item,token,*,payload=None,raw=None,mime="application/json",auth=True):
    t=item["t"];assert str(UUID(t))==t
    h={"content-type":mime}
    if auth:h["x-videoroll-v2-internal-token"]=token
    body=raw if raw is not None else json.dumps(item["payload"] if payload is None else payload).encode()
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=20)
    try:
        conn.request("POST",f"/api/v1/tasks/{t}/actions/dubbing",body=body,headers=h)
        rsp=conn.getresponse();data=rsp.read(65537)
        assert len(data)<=65536 and rsp.getheader("Location") is None
        content=rsp.getheader("Content-Type").split(";",1)[0].lower()
        if content=="application/json":return rsp.status,json.loads(data)
        assert content=="text/plain"
        return rsp.status,data.decode("utf-8")
    finally:conn.close()

def seed(cfg,*,published=False,model=MODEL,legacy=False,paths=(),assets=("video_raw","subtitle_srt"),
         owner="rust",mutator=None,extra=()):
    flows=(("succeeded","subtitle","succeeded",cfg),)
    if published:flows=(("succeeded","publish","succeeded",{}),)+flows
    t,old=base.seed(state="published" if published else "failed",assets=assets,flows=flows+extra,owner=owner)
    w,j=old[1 if published else 0]
    key=f"raw/{t}/video.mp4" if legacy else f"v2/raw/{t}/source.mp4"
    sql(f"UPDATE assets SET storage_key={lit(key)} WHERE task_id='{t}' AND kind='video_raw'")
    if legacy:
        marker=b"owned synthetic raw marker only"
        for path in paths:
            p=path/key;p.parent.mkdir(parents=True,exist_ok=True);p.write_bytes(marker)
        sql(f"UPDATE assets SET sha256='{hashlib.sha256(marker).hexdigest()}',size_bytes={len(marker)} WHERE task_id='{t}' AND kind='video_raw'")
    p=old[0][1] if published else None
    if published:
        receipt={"native_bilibili":True,"confirmed":True,"parts":1,"aid":123,"bvid":"BVfixture"}
        if mutator:mutator(receipt)
        sql(f"UPDATE vr2_jobs SET result={js(receipt)} WHERE id='{p}';"
            f" INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid) VALUES('{p}','{t}','bilibili','published','123','BVfixture')")
    return {"t":t,"w":w,"j":j,"p":p,"cfg":cfg,
            "payload":{"subtitle_job_id":j,"subtitle_video_key":key,"operation_key":"fixture:manual","model_path":model}}

def physical(item):return retry.physical(item)
def check_refusal(port,item,token,code,detail=None,**kwargs):
    before=physical(item);got=call(port,item,token,**kwargs)
    assert got[0]==code and (detail is None or got[1]=={"detail":detail}),(code,detail,got)
    assert physical(item)==before,"manual refusal changed physical ledger"

def changes(item):
    p=item["payload"]
    return {"manual_dub_operation_key":p["operation_key"],"manual_dub_request":{
        "subtitle_job_id":p["subtitle_job_id"],"source_video_key":p["subtitle_video_key"],
        "model_path":p.get("model_path",MODEL)},"auto_dub_p2":True,
        "dubbing":{"enabled":True,"provider":"moss-tts" if p.get("model_path")==MOSS else "voxcpm2"},
        "auto_publish":False,"auto_publish_platforms":[]}

def expected(item):
    cfg=item["cfg"];p=item["payload"]
    if not isinstance(cfg,dict):return cfg
    c=changes(item)
    if item["p"]:
        c.update(dubbing={"enabled":True},post_publish_p2=item["p"],post_publish_auto_append=False)
        if p.get("model_path")==ECHO:c["parallel_echo"]=True
        return c
    return {**{k:v for k,v in cfg.items() if k not in base.DROP},**c}

def assert_new(item,before,result):
    after=physical(item)
    retry.verify_restart(item,before,after,result,expected(item),"published" if item["p"] else "rendered")
    assert after["events"][-1]["kind"]=="workflow.restarted_from_stage"
    assert after["events"][-1]["job_id"] is None
    assert after["events"][-1]["details"]=={"stage":"dubbing","generation":len(after["flows"])}
    return after

def install_sparse(runtime,model,codec):
    for key in ("backend/app/pipeline.py","submodule/demucs/demucs/api.py","python"):
        p=runtime/key;p.parent.mkdir(parents=True,exist_ok=True);p.write_text("fixture metadata only")
    for parent,count in ((model,4),(codec,2)):
        parent.mkdir()
        for key in ("config.json","model.safetensors.index.json"):(parent/key).write_text("{}")
        if count==4:(parent/"chat_template.jinja").write_text("synthetic")
        for n in range(1,count+1):
            with (parent/f"model-{n:05d}-of-{count:05d}.safetensors").open("wb") as s:
                s.truncate(1_000_000_001)
        assert sum(x.stat().st_blocks*512 for x in parent.iterdir())<1024*1024

def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.add_argument("--parent-netns",required=True)
    for lang in ("rust","c"):
        p.add_argument("--"+lang,type=Path,required=True);p.add_argument("--"+lang+"-sha256",required=True)
    args=p.parse_args();assert __debug__
    bins=[args.rust.resolve(),args.c.resolve()]
    def hashes():
        for binary,digest in zip(bins,(args.rust_sha256,args.c_sha256)):
            assert binary.is_file() and re.fullmatch(r"[0-9a-f]{64}",digest)
            with binary.open("rb") as fd:assert hashlib.file_digest(fd,"sha256").hexdigest()==digest
    hashes();assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net")
    root=Path(tempfile.mkdtemp(prefix="vr-b83-manual-dub-",dir="/tmp"))
    owned=retry.identity(root);assert owned[2:4]==(os.geteuid(),os.getegid())
    clean=False;launch_uncertain=False;stop_uncertain=False;instances=[]
    env={"PATH":PATH,"HOME":str(root),"LC_ALL":"C"}
    def stop_all(pg):
        nonlocal stop_uncertain
        failures=[]
        for api in reversed(instances):
            if not api.attempted:
                try:api.stop()
                except BaseException as exc:failures.append(exc)
            if not api.absent:failures.append(RuntimeError("owned API group absence unproved"))
        for api in instances:
            try:api.trace(pg)
            except BaseException as exc:failures.append(exc)
        instances.clear()
        if failures:stop_uncertain=True;raise failures[0]
    try:
        namespace_check(env,args.parent_netns);pg=StartupOwnedPG(root,env);base.fixture=pg
        try:
            pg.init();token=pg.token
            runtime=root/"runtime";runtime.mkdir();model_dir=root/"model";codec=root/"codec"
            def launch_pair(mode):
                nonlocal launch_uncertain
                paths=[]
                for engine,binary in zip(("rust","c"),bins):
                    path=root/(engine+"-"+mode);path.mkdir();paths.append(path);launch_uncertain=True
                    e=dict(env,VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime),MOSS_TTS_MODEL_DIR=str(model_dir),MOSS_TTS_CODEC_DIR=str(codec))
                    if mode=="echo":e["VIDEOROLL_V2_DUBBING_BACKEND"]="index-echo"
                    if mode=="on":e.update(VIDEOROLL_V2_YOUDUB_PYTHON=str(runtime/"python"),VIDEOROLL_V2_YOUDUB_BRIDGE=str(runtime/"bridge"))
                    api=retry.OwnedApi(binary,path,pg.db,token,e);instances.append(api)
                    launch_uncertain=False;api.wait_ready()
                return [api.instance[2] for api in instances],paths
            ports,paths=launch_pair("off")
            for port in ports:
                item=seed({})
                payload=item["payload"]
                for patch in ({"preview_only":True},{"voice":"custom"},{"model_path":"invalid"}):
                    check_refusal(port,item,token,400,"invalid input: only configured full-video native dubbing without legacy previews is supported",payload={**payload,**patch})
                for key in ("\u2003 ","x"*256):
                    check_refusal(port,item,token,400,"invalid input: operation_key must be 1..255 bytes",payload={**payload,"operation_key":key})
                check_refusal(port,item,token,502,"upstream temporarily unavailable")
                for patch in ({"force_retry":True},{"preview_only":"false"},{"subtitle_job_id":"bad"},{"voice":None}):
                    check_refusal(port,item,token,422,payload={**payload,**patch})
                check_refusal(port,item,token,400,raw=b"{")
                check_refusal(port,item,token,415,mime="text/plain")
                check_refusal(port,item,token,401,"not authorized",auth=False)
            print("PASS typed extraction, model/operation semantics, MIME/auth and disabled backend",flush=True)
            stop_all(pg);ports,paths=launch_pair("on")
            for port in ports:
                item=seed({},model=ECHO)
                check_refusal(port,item,token,409,"conflict: Index-Echo is not the selected backend")
                item=seed({},model=MOSS)
                check_refusal(port,item,token,409,"conflict: MOSS-TTS-v1.5 or its Audio Tokenizer is not installed")
            install_sparse(runtime,model_dir,codec)
            def positive(cfg,published,model,legacy=False):
                pair=[]
                for port,path in zip(ports,paths):
                    item=seed(cfg,published=published,model=model,legacy=legacy,paths=(path,))
                    before=physical(item);r=call(port,item,token);after=assert_new(item,before,r)
                    pair.append(retry.normalized(item,after))
                    if isinstance(cfg,dict):
                        # Same key replay survives P1 state/other workflow fences, but not stale source.
                        assert call(port,item,token)==r and physical(item)==after
                        if model!=ECHO:
                            other=MOSS if model==MODEL else MODEL
                            check_refusal(port,item,token,409,"conflict: YouDub operation key has been used for a different subtitle or raw video",
                                payload={**item["payload"],"model_path":other})
                        if published:
                            check_refusal(port,item,token,409,P1_BLOCK,payload={**item["payload"],"operation_key":"fixture:new-key"})
                        t=item["t"]
                        if published:
                            sql(f"DELETE FROM publish_jobs WHERE id='{item['p']}'")
                            before_replay=physical(item)
                            assert call(port,item,token)==r and physical(item)==before_replay
                        sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES(gen_random_uuid(),'{t}','video_raw','v2/raw/{t}/new.mp4',now()+interval '1 second')")
                        check_refusal(port,item,token,409,"conflict: native YouDub requires the latest original video; source changed")
                assert pair[0]==pair[1],"manual admission physical ledger mismatch"
            for chosen,legacy in ((MODEL,False),(MODEL,True),(MOSS,False)):
                positive(base.CONFIG,False,chosen,legacy)
            for cfg in ({**base.CONFIG,"keep":99},{"post_publish_auto_append":False},{"post_publish_auto_append":"true"},{},["old"],"old",False,None):
                positive(cfg,True,MODEL)
            positive(base.CONFIG,True,MOSS)
            print("PASS ordinary and postpublication exact normalized ledger, original/latest and operation replay, manual never auto-appends",flush=True)
            for field,value in (("confirmed",False),("confirmed","true"),("native_bilibili","true"),("parts","1"),("parts",2),("aid","123"),("bvid","not-BV")):
                for port in ports:
                    item=seed({},published=True,mutator=lambda r:r.update({field:value}))
                    check_refusal(port,item,token,409,P1_INVALID)
            for port,path in zip(ports,paths):
                item=seed({},published=True);sql(f"DELETE FROM publish_jobs WHERE id='{item['p']}'");check_refusal(port,item,token,409,P1_INVALID)
                item=seed({},published=True,assets=("video_raw",));check_refusal(port,item,token,409,"conflict: requested stage needs a translated SRT")
                item=seed({},published=True,assets=("subtitle_srt",));check_refusal(port,item,token,409,"conflict: YouDub source key must reference the task's V2 raw video")
                for state in ("running","paused","unknown"):
                    item=seed({},published=True);sql(f"UPDATE vr2_workflows SET state='{state}' WHERE id='{item['w']}'");check_refusal(port,item,token,409,P1_BLOCK)
                item=seed({},published=True);sql(f"INSERT INTO publish_jobs(id,task_id,platform,state) VALUES(gen_random_uuid(),'{item['t']}','bilibili','draft')");check_refusal(port,item,token,409,P1_BLOCK)
                item=seed({},published=True);t=item["t"];w,p=str(uuid4()),str(uuid4())
                sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',3,'succeeded','publish');"
                    f" INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state,result) VALUES('{p}','{t}','{w}',3,'publish','fixture:{p}','succeeded',(SELECT result FROM vr2_jobs WHERE id='{item['p']}'));"
                    f" INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid) VALUES('{p}','{t}','bilibili','published','123','BVfixture')")
                check_refusal(port,item,token,409,P1_INVALID)
                item=seed({},published=True);t=item["t"];w,p=str(uuid4()),str(uuid4())
                sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{w}','{t}',3,'failed','publish');"
                    f" INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state) VALUES('{p}','{t}','{w}',3,'publish','fixture:{p}','pending')")
                check_refusal(port,item,token,409,P1_BLOCK)
                item=seed({},published=True);sql(f"UPDATE operation_inbox SET p2_state='queued',p2_dubbing_job_id='{item['j']}',p2_aid=123,p2_output_video_key='synthetic',p2_title='fixture',p2_attempt=1,p2_created_at=now() WHERE id='{item['p']}'");check_refusal(port,item,token,409,P1_BLOCK)
                item=seed({},published=True);sql(f"INSERT INTO operation_inbox(id,task_id,runtime_engine,stage,status,operation_key,max_attempts,attempt_count,sau_platform,sau_account_id,sau_video_key,sau_fingerprint) VALUES(gen_random_uuid(),'{item['t']}','rust-v2','sau_publish','queued','fixture:{uuid4()}',1,1,'douyin','{uuid4()}','synthetic','fixture')");check_refusal(port,item,token,409,P1_BLOCK)
                item=seed({},published=True,owner="python");check_refusal(port,item,token,404,"resource not found: V2-owned task not found")
                item=seed({});check_refusal(port,item,token,409,"conflict: completed V2 subtitle job does not belong to this task",payload={**item["payload"],"subtitle_job_id":str(uuid4())})
                item=seed({});check_refusal(port,item,token,409,"conflict: YouDub source key must reference the task's V2 raw video",payload={**item["payload"],"subtitle_video_key":"v2/raw/foreign/source.mp4"})
                item=seed({});t=item["t"];foreign=f"v2/raw/{uuid4()}/source.mp4";item["payload"]["subtitle_video_key"]=foreign
                sql(f"UPDATE assets SET storage_key={lit(foreign)} WHERE task_id='{t}' AND kind='video_raw'")
                check_refusal(port,item,token,409,"conflict: storage key does not match task namespace")
                item=seed({},extra=(("succeeded","subtitle","succeeded",{}),));check_refusal(port,item,token,409,"conflict: native YouDub requires the latest completed subtitle job")
                item=seed({},legacy=True,paths=(path,));sql(f"UPDATE assets SET sha256=repeat('f',64) WHERE task_id='{item['t']}' AND kind='video_raw'");check_refusal(port,item,token,409,"conflict: original asset checksum or size mismatch")
                item=seed({},legacy=True,paths=(path,));sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) VALUES({lit(item['payload']['subtitle_video_key'])},repeat('f',64),1,'live',now()+interval '2 days')");check_refusal(port,item,token,409,"conflict: original asset registry identity mismatch")
                item=seed({},extra=(("paused","render","pending",{}),));check_refusal(port,item,token,409,"conflict: another workflow is active or paused; stop or resume it before restarting")
                item=seed({});sql(f"INSERT INTO publish_jobs(id,task_id,platform,state) VALUES(gen_random_uuid(),'{item['t']}','bilibili','unknown')");check_refusal(port,item,token,409,"conflict: a queued, successful or uncertain publication blocks restart; verify external outcome first")
                for pub in (False,True):
                    item=seed({},published=pub)
                    sql("CREATE FUNCTION b83_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF NEW.kind='workflow.restarted_from_stage' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END$$; CREATE TRIGGER b83_fail BEFORE INSERT ON workflow_events FOR EACH ROW EXECUTE FUNCTION b83_fail()")
                    try:check_refusal(port,item,token,500,"internal server error")
                    finally:sql("DROP TRIGGER b83_fail ON workflow_events; DROP FUNCTION b83_fail()")
                item=seed({},published=True)
                sql("CREATE FUNCTION b83_no_job() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN IF NEW.stage='dubbing' AND NEW.runtime_engine='rust-v2' THEN RETURN NULL; END IF; RETURN NEW; END$$; CREATE TRIGGER b83_no_job BEFORE INSERT ON operation_inbox FOR EACH ROW EXECUTE FUNCTION b83_no_job()")
                try:
                    before=physical(item);assert call(port,item,token)==(502,{"detail":"upstream temporarily unavailable"})
                    after=physical(item);assert len(after["flows"])==len(before["flows"])+1 and after["jobs"]==before["jobs"]
                    assert len(after["events"])==len(before["events"])+1 and after["task"]["status"]=="published"
                    assert after["flows"][-1]["request_json"]==expected(item)
                    assert call(port,item,token)==(502,{"detail":"upstream temporarily unavailable"}) and physical(item)==after
                finally:sql("DROP TRIGGER b83_no_job ON operation_inbox; DROP FUNCTION b83_no_job()")
            for pub in (False,True):
                item=seed({},published=pub);before=physical(item)
                def attempt(port):
                    for _ in range(20):
                        r=call(port,item,token)
                        if r!=(503,{"detail":"workdir scanner busy"}):return r
                        time.sleep(.05)
                    return r
                with ThreadPoolExecutor(max_workers=6) as pool:answers=list(pool.map(attempt,ports*3))
                assert all(r[0]==200 for r in answers) and len({r[1]["job_id"] for r in answers})==1,answers
                assert_new(item,before,answers[0])
            print("PASS publication/refusal fences, ordinary ownership/legacy/latest, transaction rollback, committed missing receipt and cross-runtime concurrency",flush=True)
            for target in ("task","workflow"):
                for engine,port,path in zip(("rust","c"),ports,paths):
                    item=seed({},published=True)
                    if target=="task":sql(f"UPDATE tasks SET created_at='infinity' WHERE id='{item['t']}'")
                    else:
                        r=call(port,item,token);assert r[0]==200
                        sql(f"UPDATE vr2_workflows SET updated_at='infinity' WHERE id=(SELECT workflow_id FROM vr2_jobs WHERE id='{r[1]['job_id']}')")
                    before=physical(item)
                    if engine=="rust":
                        log=path/"api.log";offset=log.stat().st_size
                        try:call(port,item,token)
                        except (http.client.RemoteDisconnected,ConnectionResetError):pass
                        else:raise AssertionError("expected original Chrono disconnect")
                        with log.open("rb") as fd:
                            fd.seek(offset);tail=fd.read(65536)
                        assert b"NaiveDateTime + TimeDelta" in tail and b"overflowed" in tail
                    else:assert call(port,item,token)==(500,{"detail":"internal server error"})
                    assert physical(item)==before and health(port,"/health")[0]==200
            print("PASS two invalid DB Chrono conservative holds; original disconnect/C500, unchanged ledger and healthy",flush=True)
            stop_all(pg);ports,paths=launch_pair("echo")
            for port in ports:
                item=seed({},published=True);check_refusal(port,item,token,409,"conflict: YouDub is not the selected backend")
            positive(base.CONFIG,False,ECHO)
            positive(base.CONFIG,True,ECHO)
            assert sql("SELECT count(*) FROM workflow_events WHERE kind='job.claimed'")=="0"
            print("PASS explicit Echo ordinary/postpublication exact configuration, no Worker/dispatch",flush=True)
        finally:
            failures=[]
            try:stop_all(pg)
            except BaseException as exc:failures.append(exc)
            try:
                pg.close();assert pg.inspect() is None
            except BaseException as exc:failures.append(exc)
            try:hashes()
            except BaseException as exc:failures.append(exc)
            if failures:raise failures[0]
            assert not launch_uncertain and not stop_uncertain;clean=True
    finally:
        if clean and retry.identity(root)==owned:
            shutil.rmtree(root);assert not root.exists();print("B83_PRIVATE_FIXTURE_CLEAN_AND_TRACED",flush=True)
        else:print("HOLD fixture root retained",root,flush=True)

if __name__=="__main__":main()
