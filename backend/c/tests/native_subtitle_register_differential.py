#!/usr/bin/env python3
"""Current-job canonical SRT receipt registration, synthetic files only."""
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
from native_subtitle_reuse_differential import TEXT,SHA,CFG,rust_run

def fixture(root,*,asset=True,nullable=False,registry=False,status="downloaded"):
    t,w,j=seed(cfg=CFG,generation=2,workflow_generation=2,task_state=status)
    key=f"v2/sub/{t}/{j}/subtitle.srt";seg=f"v2/sub/{t}/{j}/segments.json"
    raw=f"raw/{t}/unread-source.mp4";log=f"log/{t}/subtitle_{j}.log";op=f"ordinary-test:{j}"
    metadata=json.dumps({"export_ass":False,"subtitle_quality":{"segment_count":1},"readability":{},
        "translated":[{"start_ms":0,"end_ms":1000,"text":"synthetic SRT only"}]}).encode()
    req={"input":{"type":"storage","key":raw},"artifacts":{"fixture":True}}
    for k,data in ((key,TEXT),(seg,metadata),(log,TEXT)):
        path=root/k;path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(data)
    sql(f"""INSERT INTO subtitle_jobs(id,task_id,status,operation_key,progress,request_json,logs_key)
        VALUES('{j}','{t}','queued','{op}',73,'{json.dumps(req)}','{log}');
      INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
        VALUES(gen_random_uuid(),'{t}','video_raw','{raw}',NULL,NULL),
        (gen_random_uuid(),'{t}','segments_json','{seg}','{hashlib.sha256(metadata).hexdigest()}',{len(metadata)}),
        (gen_random_uuid(),'{t}','log','{log}','{SHA}',{len(TEXT)})""")
    if asset:
        sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES(gen_random_uuid(),'{t}','subtitle_srt','{key}',"
            f"{'NULL' if nullable else repr(SHA)},{'NULL' if nullable else len(TEXT)})")
    if registry:sql(f"INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)"
        f" VALUES('{key}','{SHA}',{len(TEXT)},'live',now()+interval '4 days')")
    return dict(ids=(t,w,j),key=key,raw=raw,log=log,op=op,root=root)
def start(db,x):
    t,w,j=x["ids"];got=claim(db,x["ids"]);assert got.get("claimed"),got
    token=got["lease_token"]
    sql(f"UPDATE subtitle_jobs s SET status='running',lease_owner=j.lease_token::text,lease_until=j.lease_until,"
        f" heartbeat_at=now() FROM vr2_jobs j WHERE s.id=j.id AND j.id='{j}'")
    return token
def register(db,x,token,*,sha=SHA,size=len(TEXT),generation=2):
    return subprocess.run([str(BINARY),"register-srt",db,*x["ids"],token,str(generation),x["op"],sha,str(size),str(x["root"])],
                          capture_output=True,text=True,timeout=20)
def snap(x):
    t,w,j=x["ids"];key=x["key"]
    return json.loads(sql(f"""SELECT jsonb_build_object(
      'task',(SELECT jsonb_build_array(status,error_code,error_message) FROM tasks WHERE id='{t}'),
      'registry',(SELECT jsonb_build_array(state,checksum_sha256,size_bytes,retain_until>now()+interval '47 hours',
         retain_until>now()+interval '95 hours',lease_until IS NULL) FROM storage_objects WHERE storage_key='{key}'),
      'refs',(SELECT COALESCE(jsonb_agg(jsonb_build_array(owner_type,owner_id='{w}',role) ORDER BY owner_id),'[]')
        FROM storage_object_refs WHERE storage_key='{key}'),
      'asset',(SELECT COALESCE(jsonb_agg(jsonb_build_array(kind,sha256,size_bytes) ORDER BY id),'[]') FROM assets WHERE task_id='{t}' AND storage_key='{key}'),
      'subtitle',(SELECT COALESCE(jsonb_agg(jsonb_build_array(version,format,language) ORDER BY id),'[]')
        FROM subtitles WHERE task_id='{t}' AND storage_key='{key}'))"""))
def exact(x):
    t,w,j=x["ids"];key=x["key"]
    return sql(f"""SELECT jsonb_build_object('task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
      'flow',(SELECT to_jsonb(w) FROM vr2_workflows w WHERE id='{w}'),
      'job',(SELECT to_jsonb(j) FROM operation_inbox j WHERE id='{j}'),
      'mirror',(SELECT to_jsonb(s) FROM subtitle_jobs s WHERE id='{j}'),
      'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a WHERE storage_key='{key}'),
      'subtitles',(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM subtitles s WHERE storage_key='{key}'),
      'object',(SELECT to_jsonb(o) FROM storage_objects o WHERE storage_key='{key}'),
      'refs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY owner_type,owner_id,role) FROM storage_object_refs r WHERE storage_key='{key}'),
      'events',(SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM workflow_events e WHERE workflow_id='{w}'))::text""")
def main():
    db=f.initialize()
    with tempfile.TemporaryDirectory(prefix="vr-current-srt-register-") as tmp:
        root=Path(tmp);src=root/"guard.c";so=root/"guard.so";glog=root/"guard.log"
        src.write_text(GUARD);subprocess.run(["cc","-shared","-fPIC","-O2","-Wall","-Wextra",str(src),"-o",str(so)],check=True)
        env=dict(f.env_for(root,db),LD_PRELOAD=str(so),GUARD_PG_PORT=str(urlparse(db).port),GUARD_LOG=str(glog),
                 VIDEOROLL_V2_DUBBING_BACKEND="",VIDEOROLL_V2_REMOTE_RENDER="false",VIDEOROLL_V2_ASR_ENDPOINT="http://127.0.0.1:1/audio/transcriptions")
        setting("subtitle.auto_profile",{"auto_dub_p2":False,"auto_publish":False,"auto_publish_platforms":[]})
        for nullable,registry,status in ((False,False,"downloaded"),(True,True,"downloaded"),(False,False,"published")):
            setting("workflow.global_pause",{"paused":False})
            r,c=fixture(root,nullable=nullable,registry=registry,status=status),fixture(root,nullable=nullable,registry=registry,status=status)
            # Actual Rust current checkpoint reuse calls ensure_task_asset
            # for snapshot and SRT, then settles. Pause trigger prevents
            # Render. Compare ONLY the SRT registration subset.
            rr=rust_run(env,r);assert rr["job"][0]=="succeeded" and rr["job"][3]["reused"] is True
            assert rr["job"][3]["no_speech"] is False and rr["render"][0]=="pending"
            setting("workflow.global_pause",{"paused":False})
            token=start(db,c);p=register(db,c,token);assert p.returncode==0,p.stderr
            assert snap(c)==snap(r),(snap(c),snap(r))
            assert snap(c)["task"][0]==("published" if status=="published" else "subtitle_ready")
            assert snap(c)["asset"]==[["subtitle_srt",None,None] if nullable else ["subtitle_srt",SHA,len(TEXT)]]
            assert snap(c)["refs"]==[["workflow",True,"subtitle_srt"]] and snap(c)["subtitle"]==[[2,"srt","zh"]]
            t,w,j=c["ids"]
            assert sql(f"SELECT state FROM vr2_jobs WHERE id='{j}'")=="running"
            assert sql(f"SELECT count(*) FROM vr2_jobs WHERE workflow_id='{w}' AND stage='render'")=="0"
            assert (root/c["key"]).read_bytes()==TEXT and (root/r["key"]).read_bytes()==TEXT
            assert not (root/r["raw"]).exists() and (root/r["log"]).read_bytes()==TEXT
            p=register(db,c,token);assert p.returncode==0 and snap(c)==snap(r),p.stderr
            release(c["ids"])
        assert "deny-" not in glog.read_text(),glog.read_text()
        print("PASS actual guarded Rust current checkpoint ensure_srt vs C registration, asset/registry/ref/subtitle version/task parity, nullable existing proof and published protection; C remains running",flush=True)
        # Current pre-created bytes with no asset ledger entry may be registered
        # exactly once, without pretending stage completion.
        x=fixture(root,asset=False);token=start(db,x)
        with ThreadPoolExecutor(max_workers=4) as pool:results=list(pool.map(lambda _:register(db,x,token),range(4)))
        assert all(p.returncode==0 for p in results),results
        s=snap(x);assert s["asset"]==[["subtitle_srt",SHA,len(TEXT)]] and s["subtitle"]==[[2,"srt","zh"]]
        assert s["refs"]==[["workflow",True,"subtitle_srt"]] and s["task"][0]=="subtitle_ready"
        release(x["ids"])
        for mode in ("bad_hash","bad_size","missing","symlink","registry","registry_hash","asset_hash","foreign_asset",
                     "foreign_subtitle","workdir","mirror","token","expire","cancel","owner","generation","operation","cursor"):
            x=fixture(root,registry=mode.startswith("registry"));token=start(db,x);t,w,j=x["ids"]
            key=x["key"];path=root/key;sha=SHA;size=len(TEXT)
            if mode=="bad_hash":sha="f"*64
            elif mode=="bad_size":size+=1
            elif mode=="missing":path.unlink()
            elif mode=="symlink":path.unlink();path.symlink_to(root/x["log"])
            elif mode=="registry":sql(f"UPDATE storage_objects SET state='deleting' WHERE storage_key='{key}'")
            elif mode=="registry_hash":sql(f"UPDATE storage_objects SET checksum_sha256=repeat('f',64) WHERE storage_key='{key}'")
            elif mode=="asset_hash":sql(f"UPDATE assets SET sha256=repeat('f',64) WHERE storage_key='{key}'")
            elif mode in ("foreign_asset","foreign_subtitle"):
                other=seed()[0]
                if mode=="foreign_asset":sql(f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) VALUES(gen_random_uuid(),'{other}','subtitle_srt','{key}','{SHA}',{len(TEXT)})")
                else:sql(f"INSERT INTO subtitles(id,task_id,version,format,language,storage_key) VALUES(gen_random_uuid(),'{other}',2,'srt','zh','{key}')")
            elif mode=="workdir":sql(f"INSERT INTO storage_workdirs(path_key,task_id,workflow_id,state,due_at) VALUES('v2/sub/{t}','{t}','{w}','deleting',now())")
            elif mode=="mirror":sql(f"UPDATE subtitle_jobs SET lease_owner='foreign' WHERE id='{j}'")
            elif mode=="token":token=str(uuid4())
            elif mode=="expire":release(x["ids"])
            elif mode=="cancel":sql(f"UPDATE tasks SET status='canceled' WHERE id='{t}'")
            elif mode=="owner":sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{t}'")
            elif mode=="generation":sql(f"UPDATE vr2_workflows SET generation=3 WHERE id='{w}'")
            elif mode=="operation":sql(f"UPDATE vr2_jobs SET operation_key='wrong:{j}' WHERE id='{j}'")
            elif mode=="cursor":sql(f"UPDATE vr2_workflows SET current_stage='render' WHERE id='{w}'")
            before=exact(x);p=register(db,x,token,sha=sha,size=size)
            assert p.returncode!=0 and exact(x)==before,(mode,p.stderr)
            release(x["ids"])
        # Object row lock wait either passes lease expiry or permits a
        # synthetic same-size byte replacement between initial hash and
        # final proof. All registry/asset/subtitle changes must roll back.
        for mode in ("expire","changed_file"):
            x=fixture(root,registry=True);token=start(db,x);t,w,j=x["ids"]
            expected=TEXT
            if mode=="expire":
                sql(f"UPDATE vr2_jobs SET lease_until=clock_timestamp()+interval '8 seconds' WHERE id='{j}'")
            before=exact(x)
            holder=subprocess.Popen(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                                    stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,bufsize=1)
            pending=None
            try:
                holder.stdin.write(f"BEGIN; SELECT storage_key FROM storage_objects WHERE storage_key='{x['key']}' FOR UPDATE; SELECT 'LOCKED';\n")
                holder.stdin.flush();assert holder.stdout.readline().strip()==x["key"];assert holder.stdout.readline().strip()=="LOCKED"
                pending=subprocess.Popen([str(BINARY),"register-srt",db,*x["ids"],token,"2",x["op"],SHA,str(len(TEXT)),str(root)],
                                         stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                for _ in range(40):
                    if sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock'"
                           " AND query LIKE 'INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)%')")=="t":break
                    assert pending.poll() is None;time.sleep(.1)
                else:raise AssertionError("SRT register did not wait on object row")
                assert sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t"
                if mode=="expire":
                    while sql(f"SELECT lease_until>clock_timestamp() FROM vr2_jobs WHERE id='{j}'")=="t":time.sleep(.1)
                else:
                    expected=b"X"+TEXT[1:];path=root/x["key"]
                    replacement=path.with_name("synthetic-replaced.srt");replacement.write_bytes(expected);replacement.replace(path)
                holder.stdin.write("COMMIT;\\q\n");holder.stdin.flush();holder.wait(timeout=5);assert holder.returncode==0
                out,err=pending.communicate(timeout=10);assert pending.returncode!=0,(out,err)
                assert exact(x)==before and (root/x["key"]).read_bytes()==expected,mode
            finally:
                if holder.poll() is None:holder.terminate();holder.wait(timeout=5)
                if pending and pending.poll() is None:pending.kill();pending.communicate(timeout=5)
            release(x["ids"])
        print("PASS live object row-lock expiry and same-size replacement across hash/lock, exact rollback/no overwrite",flush=True)
        # Atomic rollback after registering object/ref and asset but before
        # legacy subtitle publication; file never overwritten.
        x=fixture(root,asset=False);token=start(db,x);t,w,j=x["ids"];before=exact(x)
        sql(f"""CREATE FUNCTION reject_srt_registration() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF NEW.storage_key='{x['key']}' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END $$;
        CREATE TRIGGER reject_srt_registration BEFORE INSERT ON subtitles FOR EACH ROW EXECUTE FUNCTION reject_srt_registration()""")
        try:assert register(db,x,token).returncode!=0 and exact(x)==before
        finally:sql("DROP TRIGGER reject_srt_registration ON subtitles; DROP FUNCTION reject_srt_registration()")
        assert register(db,x,token).returncode==0 and (root/x["key"]).read_bytes()==TEXT
        print("PASS new synthetic canonical registration once, hash/size/owner/path/GC/lease/operation fences, object lock expiry rollback and atomic legacy subtitle failure; no stage settlement",flush=True)
if __name__=="__main__":
    try:main()
    finally:
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
