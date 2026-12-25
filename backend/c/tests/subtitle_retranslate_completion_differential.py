#!/usr/bin/env python3
"""Actual canonical selective subtitle restart admission; only owned synthetic data.
No Worker, media process, provider calls, external network or live data.
"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from datetime import datetime, timedelta, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import subprocess
import tempfile
from urllib.request import Request, urlopen
from urllib.error import HTTPError
from uuid import uuid4

import canonical_import_presets_wire as wire
from subtitle_embedding_dir_error_differential import namespace, binary_check

FIXTURE_START=datetime.now(timezone.utc)

def literal(value):
    return "'" + json.dumps(value, ensure_ascii=False).replace("'", "''") + "'::jsonb"

def write(pg, query):
    return pg.docker("exec", pg.container, "psql", "-U", "postgres", "-Atq",
                     "-v", "ON_ERROR_STOP=1", "-c", query,
                     stdout=subprocess.PIPE, text=True).stdout.strip()

def settings(pg, provider="fixture", model="model", catalog=None, translate="openai"):
    profile = {"translate_provider": translate, "translate_model_provider_id": provider,
               "translate_model_id": model}
    if catalog is None:
        catalog = {"providers": [{"id": "fixture", "base_url": "http://127.0.0.1:9/v1",
                                 "models": [{"id": "model"}], "api_key_enc": "dbplain:v1:synthetic"}]}
    for key, value in (("subtitle.auto_profile", profile), ("subtitle.model_providers", catalog)):
        write(pg, f"INSERT INTO app_settings(key,value_json,version) VALUES('{key}',{literal(value)},1) "
                  "ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")

def seed(pg, root, *, source=None, snapshot=None, srt=True, srt_file=True, raw=True,
         owner="rust", status="subtitle_ready", mirror=None, confirmed=True, prior=None):
    t,w,j=map(str,(uuid4(),uuid4(),uuid4()))
    config={"subtitle": {"translate_provider":"openai","translate_model_provider_id":"legacy",
                         "translate_model_id":"model","target_lang":"zh"},
            "render":{"burn_in":True},"auto_publish":True,"auto_publish_platforms":["bilibili"],
            "parallel_echo":True,"source_recovery":{"obsolete":True},"sentinel":"preserved"}
    if source is not None:config["subtitle"]=source
    write(pg,f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
       VALUES('{t}','local','own','{status}','{owner}');
       INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
       VALUES('{w}','{t}',1,'succeeded','cleanup',{literal(config)});
       INSERT INTO vr2_jobs(id,task_id,workflow_id,generation,stage,operation_key,state)
       VALUES('{j}','{t}','{w}',1,'subtitle','fixture:{j}','{"succeeded" if confirmed else "failed"}')""")
    def asset(kind,key,data,create=True):
        path=root/key
        assert path.is_relative_to(root)
        if create:
            path.parent.mkdir(parents=True,exist_ok=True)
            path.write_bytes(data)
        write(pg,f"INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) "
                 f"VALUES(gen_random_uuid(),'{t}','{kind}','{key}','{hashlib.sha256(data).hexdigest()}',{len(data)})")
    cues=[{"start_ms":1000*i,"end_ms":1000*i+900,"text":f"source {i}"} for i in range(3)]
    translated=[dict(c,text="译文"+str(i)) for i,c in enumerate(cues)]
    base={"source":cues,"translated":translated,"translation":True}
    if snapshot is not None:base=snapshot(base)
    data=json.dumps(base,ensure_ascii=False,separators=(",",":")).encode()
    key=f"v2/sub/{t}/{j}/segments.json"
    asset("segments_json",key,data)
    if srt:asset("subtitle_srt",key.replace("segments.json","subtitle.srt"),b"synthetic aligned text",srt_file)
    if raw:asset("video_raw",f"v2/raw/{t}/original.mp4",b"ledger-only",False)
    if mirror:
        write(pg,f"INSERT INTO subtitle_jobs(id,task_id,status,operation_key) "
                 f"VALUES(gen_random_uuid(),'{t}','{mirror}','fixture:{t}')")
    if prior:
        write(pg,f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration) "
                 f"VALUES(gen_random_uuid(),'{t}',2,'{prior}','subtitle',{literal(config)})")
    return t,w,j,key,hashlib.sha256(data).hexdigest()

def call(port, t, token, indices, *, auth=True):
    headers={"Content-Type":"application/json"}
    if auth:headers["x-videoroll-v2-internal-token"]=token
    req=Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/actions/subtitle_retranslate",
                data=json.dumps({"indices":indices}).encode(),method="POST",headers=headers)
    try:r=urlopen(req,timeout=20)
    except HTTPError as exc:r=exc
    with r:
        return r.status,r.headers.get("Content-Type"),json.load(r)

def rows(pg,t):
    out={}
    for table,where,order in [
        ("tasks",f"id='{t}'","id"),
        ("vr2_workflows",f"task_id='{t}'","generation"),
        ("operation_inbox",f"task_id='{t}'","generation,id"),
        ("workflow_events",f"workflow_id IN (SELECT id FROM vr2_workflows WHERE task_id='{t}')","kind,id"),
        ("assets",f"task_id='{t}'","kind,id"),
        ("storage_object_refs",f"owner_id='{t}'","storage_key,role"),
        ("subtitle_jobs",f"task_id='{t}'","id")]:
        out[table]=json.loads(pg.sql(f"SELECT coalesce(jsonb_agg(to_jsonb(x) ORDER BY {order}),'[]') FROM {table} x WHERE {where}"))
    return out

def normalized(data, seed):
    t,w,j,_,_=seed
    replace={t:"TASK",w:"SOURCE_FLOW",j:"SOURCE_JOB"}
    for flow in data["vr2_workflows"]:
        replace.setdefault(flow["id"],f"FLOW_{flow['generation']}")
    for job in data["operation_inbox"]:
        replace.setdefault(job["id"],f"JOB_{job['generation']}")
        created=datetime.fromisoformat(job["created_at"])
        deadline=datetime.fromisoformat(job["bili_sync_reference_deadline"])
        assert deadline-created==timedelta(days=7), "migration31 reference deadline drift"
    for table in ("assets","workflow_events","subtitle_jobs"):
        for i,row in enumerate(data[table]):replace.setdefault(row["id"],f"{table}_{i}")
    def norm(v,field=None):
        if isinstance(v,dict):return {k:norm(x,k) for k,x in v.items()}
        if isinstance(v,list):return [norm(x) for x in v]
        if isinstance(v,str):
            if re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?\+00:00",v):
                stamp=datetime.fromisoformat(v)
                if field=="bili_sync_reference_deadline":stamp-=timedelta(days=7)
                assert FIXTURE_START-timedelta(seconds=5)<=stamp<=datetime.now(timezone.utc)+timedelta(seconds=5),field
                return "DEADLINE_PLUS_7D" if field=="bili_sync_reference_deadline" else "TIMESTAMP"
            for a,b in replace.items():v=v.replace(a,b)
        return v
    return norm(data)

@contextmanager
def owned_root():
    root=Path(tempfile.mkdtemp(prefix="vr-b74-",dir="/tmp"))
    owned=root.stat()
    cleanup={"safe":False}
    try:
        yield root,cleanup
    finally:
        current=root.lstat()
        if cleanup["safe"] and (current.st_dev,current.st_ino)==(owned.st_dev,owned.st_ino):
            shutil.rmtree(root)
            assert not root.exists()
        else:
            print("HOLD fixture root retained for cleanup review",root,flush=True)

class OwnedPG(wire.PrivatePG):
    def verify(self):
        assert self.container and re.fullmatch(r"[0-9a-f]{64}",self.container)
        info=json.loads(self.docker("inspect","--type","container",self.container,
                                   stdout=subprocess.PIPE,text=True).stdout)[0]
        assert info["Id"]==self.container and re.fullmatch(r"/vr-b62-presets-[0-9a-f]{24}",info["Name"])
        assert info["HostConfig"]["NetworkMode"]=="none" and not info["HostConfig"]["PortBindings"]
        assert [m["Source"] for m in info["Mounts"] if m["Type"]=="bind" and
                m["Destination"]=="/var/run/postgresql"]==[str(self.socket)]
        assert self.socket.is_relative_to(self.root)

    def snapshot(self):
        # Exactly the original count/sorted full-row JSON text/MD5 digest for
        # every ordinary public table; one psql process/transaction rather
        # than one Docker exec per table. PostgreSQL quotes table identifiers.
        script=r"""
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SELECT coalesce(json_agg(tablename ORDER BY tablename),'[]') FROM pg_tables WHERE schemaname='public';
SELECT format($stmt$SELECT json_build_array(%L,count(*)::text || ':' ||
  md5(coalesce(string_agg(to_jsonb(t)::text, E'\n' ORDER BY to_jsonb(t)::text),'')))::text
  FROM public.%I t$stmt$,tablename,tablename)
FROM pg_tables WHERE schemaname='public' ORDER BY tablename
\gexec
COMMIT;
"""
        output=self.docker("exec","-i",self.container,"psql","-X","-U","postgres","-Atq",
                           "-v","ON_ERROR_STOP=1",input=script,
                           stdout=subprocess.PIPE,text=True).stdout.splitlines()
        names=json.loads(output[0])
        digests=[json.loads(line) for line in output[1:]]
        assert len(names)==len(digests) and [row[0] for row in digests]==names
        assert all(isinstance(row,list) and len(row)==2 and
                   re.fullmatch(r"[0-9]+:[0-9a-f]{32}",row[1]) for row in digests)
        return hashlib.sha256(json.dumps(digests,separators=(",",":")).encode()).hexdigest()

    def assert_snapshot_equivalence(self):
        # Compare independently with the original unbatched algorithm in both
        # the initial and populated fixture state; no concurrent mutations.
        assert self.snapshot()==super().snapshot()
        print("PASS batched/unbatched full-table digest equivalence",flush=True)

    def close(self):
        self.verify()
        ident=self.container
        self.docker("rm","-f","-v",ident,stdout=subprocess.DEVNULL)
        remaining=self.docker("ps","-a","--no-trunc","--filter","id="+ident,
                              "--format","{{.ID}}",stdout=subprocess.PIPE,text=True).stdout.strip()
        assert not remaining
        self.container=None

def main():
    assert __debug__
    namespace()
    binaries=[Path(os.environ["VIDEOROLL_B74_"+k]) for k in ("RUST","C")]
    for binary,k in zip(binaries,("RUST","C")):binary_check(binary,"VIDEOROLL_B74_"+k+"_SHA256")
    with owned_root() as (root,cleanup):
        env={"PATH":"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LC_ALL":"C",
             "VIDEOROLL_V2_INDEX_ENDPOINT":"http://127.0.0.1:9/v1/chat/completions"}
        pg=OwnedPG(root,env)
        instances=[]
        roots=[]
        launch_uncertain=False
        try:
            db=pg.start();pg.verify();token=secrets.token_hex(32)
            for i,binary in enumerate(binaries):
                work=root/str(i);work.mkdir();roots.append(work)
                launch_uncertain=True
                instances.append(wire.launch(binary,work,db,token,env))
                launch_uncertain=False
            ports=[i[2] for i in instances]
            settings(pg)
            pg.assert_snapshot_equivalence()
            refused=successes=0
            def refusal(expect, indices=[1], **kw):
                nonlocal refused
                seeds=[seed(pg,r,**kw) for r in roots]
                before=pg.snapshot()
                a,b=[call(p,s[0],token,indices) for p,s in zip(ports,seeds)]
                assert a==b and a[0]==expect,(kw,indices,a,b)
                assert pg.snapshot()==before
                refused+=1
            def positive(**kw):
                nonlocal successes
                seeds=[seed(pg,r,**kw) for r in roots]
                results=[call(p,s[0],token,[3,1,3,0,-1]) for p,s in zip(ports,seeds)]
                for i,(p,s,r) in enumerate(zip(ports,seeds,results)):
                    assert r[0]==200 and r[2]["status"]=="queued",r
                    before=pg.snapshot()
                    with ThreadPoolExecutor(max_workers=4) as pool:
                        rr=list(pool.map(lambda _:call(p,s[0],token,[1,3]),range(4)))
                    assert rr==[r]*4 and pg.snapshot()==before
                    mismatch=call(p,s[0],token,[2]);assert mismatch[0]==409
                    task,w,j,key,digest=s
                    state=rows(pg,task)
                    assert len(state["vr2_workflows"])==2
                    new=state["vr2_workflows"][-1]
                    assert new["configuration"]["selective_retranslate"]=={
                        "indices":[1,3],"base_segments_key":key,"base_sha256":digest,"source_job_id":j}
                    assert new["configuration"]["auto_publish"] is False
                    assert new["configuration"]["auto_publish_platforms"]==[]
                    assert new["configuration"]["subtitle"]["translate_enabled"] is True
                    assert state["operation_inbox"][-1]["id"]==r[2]["job_id"]
                a,b=[normalized(rows(pg,s[0]),s) for s in seeds]
                assert a==b, (a,b)
                if successes==0:pg.assert_snapshot_equivalence()
                # Existing active generation with a terminal or non-ready job.
                for state,expected in (("running",200),("succeeded",200),("failed",409),("unknown",409)):
                    for s,r in zip(seeds,results):
                        write(pg,f"UPDATE vr2_jobs SET state='{state}' WHERE id='{r[2]['job_id']}'")
                    before=pg.snapshot()
                    a,b=[call(p,s[0],token,[1,3]) for p,s in zip(ports,seeds)]
                    assert a[0]==b[0]==expected
                    if expected!=200:assert a==b,(state,a,b)
                    else:assert a[2]["status"]==b[2]["status"]==state
                    assert pg.snapshot()==before
                successes+=1
            positive()
            positive(source={"translate_provider":"openai","translate_model_provider_id":"\u00a0fixture\u3000",
                             "translate_model_id":"\u3000model\u00a0"})
            settings(pg,provider="\u00a0fixture\u3000", model="\u3000model\u00a0")
            positive(source={"translate_provider":"openai","translate_model_provider_id":"\u00a0legacy\u3000"})
            settings(pg)
            positive(source={"translate_provider":"index_translate"})
            settings(pg,translate="index_translate")
            positive(source={})
            settings(pg)
            refusal(409, status="published")
            refusal(409, mirror="running")
            refusal(409, confirmed=False)
            refusal(409, srt=False)
            refusal(409, srt_file=False)
            refusal(409, raw=False)
            refusal(404, owner="python")
            refusal(409, prior="paused")
            refusal(409, prior="unknown")
            refusal(400, indices=[0,-1])
            refusal(400, indices=[4])
            refusal(400, indices=[1]*5001)
            refusal(409, snapshot=lambda s:dict(s,translation=False))
            refusal(409, snapshot=lambda s:dict(s,translated=[]))
            refusal(400, snapshot=lambda s:dict(s,translated=[dict(c,end_ms=c["start_ms"]) for c in s["translated"]]))
            refusal(409, snapshot=lambda s:dict(s,translated=[dict(c,end_ms=c["end_ms"]+1) for c in s["translated"]]))
            refusal(409, snapshot=lambda s:dict(s,translated=[dict(c,text=" ") for c in s["translated"]]))
            refusal(409, source={"translate_provider":"mock"})
            refusal(404, source={"translate_provider":"openai","translate_model_provider_id":"missing","translate_model_id":"model"})
            # Endpoint validation ordering must match original.
            settings(pg,catalog={"providers":[{"id":"fixture","api_type":"wrong","models":[{"id":"model"}]}]})
            refusal(400)
            settings(pg)
            # A new generation committed with a stage already failed must
            # return 409, not a fictional queued receipt. Both durable ledgers remain.
            seeds=[seed(pg,r) for r in roots]
            ids=",".join("'"+s[0]+"'" for s in seeds)
            write(pg,f"""CREATE FUNCTION b74_state() RETURNS trigger LANGUAGE plpgsql AS $$
               BEGIN IF NEW.task_id IN ({ids}) AND NEW.generation=2 THEN
               NEW.status='failed'; END IF; RETURN NEW; END $$;
               CREATE TRIGGER b74_state BEFORE INSERT ON operation_inbox
               FOR EACH ROW EXECUTE FUNCTION b74_state()""")
            a,b=[call(p,s[0],token,[1]) for p,s in zip(ports,seeds)]
            assert a==b and a[0]==409,(a,b)
            a,b=[normalized(rows(pg,s[0]),s) for s in seeds]
            assert a==b and len(a["vr2_workflows"])==2 and a["operation_inbox"][-1]["status"]=="failed"
            write(pg,"DROP TRIGGER b74_state ON operation_inbox; DROP FUNCTION b74_state()")
            # Suppression of the new job must commit the workflow and return
            # the original unavailable receipt. Retrying the same active
            # generation still yields 502 and creates no replacement job.
            seeds=[seed(pg,r) for r in roots]
            ids=",".join("'"+s[0]+"'" for s in seeds)
            write(pg,f"""CREATE FUNCTION b74_missing() RETURNS trigger LANGUAGE plpgsql AS $$
               BEGIN IF NEW.task_id IN ({ids}) AND NEW.generation=2 THEN
               RETURN NULL; END IF; RETURN NEW; END $$;
               CREATE TRIGGER b74_missing BEFORE INSERT ON operation_inbox
               FOR EACH ROW EXECUTE FUNCTION b74_missing()""")
            a,b=[call(p,s[0],token,[1]) for p,s in zip(ports,seeds)]
            assert a==b and a[0]==502,(a,b)
            ra,rb=[normalized(rows(pg,s[0]),s) for s in seeds]
            assert ra==rb and len(ra["vr2_workflows"])==2 and len(ra["operation_inbox"])==1
            assert ra["tasks"][0]["status"]=="downloaded"
            write(pg,"DROP TRIGGER b74_missing ON operation_inbox; DROP FUNCTION b74_missing()")
            before=pg.snapshot()
            assert [call(p,s[0],token,[1]) for p,s in zip(ports,seeds)]==[a,b]
            assert pg.snapshot()==before
            # Exact database rollback on failure in deterministic creation path.
            seeds=[seed(pg,r) for r in roots]
            ids=",".join("'"+s[0]+"'" for s in seeds)
            write(pg,f"""CREATE FUNCTION b74_fail() RETURNS trigger LANGUAGE plpgsql AS $$
               BEGIN IF NEW.task_id IN ({ids}) AND NEW.generation=2 THEN
               RAISE EXCEPTION 'synthetic admission rollback'; END IF; RETURN NEW; END $$;
               CREATE TRIGGER b74_fail BEFORE INSERT ON operation_inbox
               FOR EACH ROW EXECUTE FUNCTION b74_fail()""")
            before=pg.snapshot()
            a,b=[call(p,s[0],token,[1]) for p,s in zip(ports,seeds)]
            assert a==b and a[0]==500,(a,b)
            assert pg.snapshot()==before
            before=pg.snapshot()
            for p,s in zip(ports,seeds):
                assert call(p,s[0],token,[1],auth=False)[0]==401
            assert pg.snapshot()==before
            print(f"PASS {successes} complete successful Rust/C admission pairs (all task-local ledger rows, concurrent replay, state checks), {refused} exact unchanged refusals, committed failed/missing receipts, trigger rollback and auth",flush=True)
        finally:
            failures=[]
            for instance in reversed(instances):
                try:
                    wire.stop(instance)
                    assert instance[0].poll() is not None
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
        for binary,k in zip(binaries,("RUST","C")):binary_check(binary,"VIDEOROLL_B74_"+k+"_SHA256")
        print("PASS private PG/process trace and owned cleanup",flush=True)

if __name__=="__main__":
    main()
