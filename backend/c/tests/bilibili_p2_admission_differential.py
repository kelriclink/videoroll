#!/usr/bin/env python3
"""Native P2 admission only; no actual P2 worker or external platform."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import pathlib
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from urllib.parse import quote
from uuid import uuid4
import os
import source_recovery_differential as f
from manual_publish_admission_differential import start_trace,stop_trace,assert_trace

def init(root):
    sock=root/"pg";sock.mkdir(mode=0o777);os.chmod(sock,0o777)
    f.sh("docker","run","-d","--pull=never","--network","none","--name",f.CONTAINER,
        "-v",str(sock)+":/var/run/postgresql","-e","POSTGRES_PASSWORD="+f.PASSWORD,"pgvector/pgvector:pg18")
    f.created=True
    for _ in range(120):
        if subprocess.run(["docker","exec",f.CONTAINER,"pg_isready","-h","127.0.0.1","-U","postgres"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode==0 and (sock/".s.PGSQL.5432").exists():break
        time.sleep(.25)
    else:raise RuntimeError("private PG unavailable")
    for file in [f.ROOT/"backend/c/tests/bootstrap_legacy_for_integration.sql",*sorted((f.ROOT/"migrations/sql").glob("*.sql"))]:
        with file.open("rb") as src:
            res=subprocess.run(["docker","exec","-i",f.CONTAINER,"psql","-U","postgres","-q","-v","ON_ERROR_STOP=1"],stdin=src,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
            if res.returncode:raise RuntimeError(("fixture migration",file.name))
    return f"postgresql://postgres:{f.PASSWORD}@localhost/postgres?host="+quote(str(sock),safe="")
def js(v):return f.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"
def seed(aid,*,owner="rust",srt=True,parallel=False,pubstate="succeeded",receipt=None,dubstate="succeeded",key_owner=None,legacy=False,storage="live",title="【熟肉】Fixture"):
    t,p,d,w0,w1=[str(uuid4()) for _ in range(5)]
    raw=f"v2/raw/{t}/raw.mp4";sub=f"v2/sub/{t}/subtitle.srt"
    video=f"v2/dubbing/{key_owner or t}/dub.mp4" if not legacy else f"dub/{t}/dub.mp4"
    receipt={"native_bilibili":True,"confirmed":True,"parts":1,"aid":aid,"bvid":"BVfixture"} if receipt is None else receipt
    f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,publish_meta_json)
    VALUES('{t}','local','own','published','{owner}',{js({"title":title})});
    INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
    VALUES('{w0}','{t}',1,'succeeded','publish','{{}}'),('{w1}','{t}',2,'succeeded','dubbing',{js({"parallel_echo":parallel})});
    INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result,available_at)
    VALUES('{p}','{w0}','{t}','publish',1,'fixture:{p}','{pubstate}',{js(receipt)},now()),
          ('{d}','{w1}','{t}','dubbing',2,'fixture:{d}','{dubstate}','{{}}',now());
    INSERT INTO publish_jobs(id,task_id,platform,state,aid,bvid,response_json,meta_json)
    VALUES('{p}','{t}','bilibili','published','{aid}','BVfixture',{js(receipt)},'{{}}');
    INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{t}','video_raw','{raw}'),('{uuid4()}','{t}','video_dubbed','{video}');
    INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
    VALUES('{video}','{'a'*64}',100,'{storage}',now()+interval '2 days');
    UPDATE operation_inbox SET dubbing_source_video_key='{raw}',dubbing_source_srt_key='{sub if srt else ""}',
    dubbing_output_video_key='{video}',dubbing_model_job_id='{uuid4()}',dubbing_model_status='succeeded',dubbing_run_created_at=now()
    WHERE id='{d}';
    UPDATE operation_inbox SET bili_sync_source_key='{sub}',bili_sync_aid={aid},bili_sync_bvid='BVfixture',bili_sync_parts=1,
    bili_sync_state='submitted',bili_sync_created_at=now(),bili_sync_submitted='{{"original-p1-proof":{{"cid":41001}}}}'
    WHERE id='{p}';""")
    if storage=='live':f.sql(f"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{video}','task','{t}','video_dubbed')")
    if srt:f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{t}','subtitle_srt','{sub}')")
    return t,p,d,video
def call(port,case,body,auth=True,mime="application/json",raw=False):
    t,p=case[:2]
    headers={}
    if auth:headers["x-videoroll-v2-internal-token"]=f.TOKEN
    if mime:headers["Content-Type"]=mime
    try:r=urlopen(Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/publish_jobs/{p}/append_p2",data=body if raw else json.dumps(body).encode(),headers=headers,method="POST"),timeout=15)
    except HTTPError as e:r=e
    with r:
        content=r.read()
        try:value=json.loads(content)
        except ValueError:value=content.decode("utf-8","replace")
        return r.status,value,r.headers.get("Content-Type")
def snapshot(c):
    t,p,d,k=c
    return json.loads(f.sql(f"""SELECT jsonb_build_object('task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
        'pub',(SELECT to_jsonb(p) FROM publish_jobs p WHERE id='{p}'),
        'operations',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o WHERE task_id='{t}'),
        'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a WHERE task_id='{t}'),
        'storage',(SELECT to_jsonb(o) FROM storage_objects o WHERE storage_key='{k}'),
        'refs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY owner_type,owner_id,role) FROM storage_object_refs r WHERE owner_id IN ('{t}','{p}')),
        'append',(SELECT to_jsonb(p2) FROM vr2_bilibili_p2_appends p2 WHERE publish_job_id='{p}'))"""))
def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.add_argument("--baseline",action="store_true");parser.add_argument("--stress16",action="store_true");a=parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    orig=f.env_for;f.env_for=lambda root,db:dict(orig(root,db),VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="true",VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="false")
    rust=None;c=None
    with tempfile.TemporaryDirectory(prefix="vr-p2-admit-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root);rust=start_trace(root,db);c=f.start(f.C,root,db)
            aid=800000
            def make(**kw):
                nonlocal aid
                aid+=1;return seed(aid,**kw)
            def pair(name,case,body=None,**kw):
                body={"dubbing_job_id":case[2]} if body is None else body
                r=call(rust[2],case,body,**kw);s=call(c[2],case,body,**kw)
                if a.baseline:print("BASELINE",name,r,s[0],flush=True)
                elif name.startswith("typed"):assert r[0]==s[0] and r[2]==s[2],(name,r,s)
                else:assert r==s,(name,r,s)
                return r,s
            case=make()
            # Rust creates exact fixture intent; in final test C replays same
            # request against the shared original row, no extra update.
            x,y=pair("positive/replay",case)
            assert x[0]==200
            before=snapshot(case)
            pair("same replay",case)
            assert snapshot(case)==before
            pair("distinct title",case,{"dubbing_job_id":case[2],"title":"Different"})
            assert snapshot(case)==before
            for name,state in (("unknown","unknown"),("published","published"),("failed limit","failed")):
                f.sql(f"UPDATE vr2_bilibili_p2_appends SET state='{state}',attempt=32 WHERE publish_job_id='{case[1]}'")
                before=snapshot(case);pair(name,case);assert snapshot(case)==before
            # Typed/path/auth failures precede semantic admission.
            for name,body in (("typed missing",{}),("typed null",{"dubbing_job_id":None}),("typed invalid UUID",{"dubbing_job_id":"bad"}),
                ("typed extra",{"dubbing_job_id":case[2],"extra":1}),("typed title",{"dubbing_job_id":case[2],"title":1})):
                pair(name,case,body)
            pair("typed duplicate",case,('{"dubbing_job_id":"'+case[2]+'","dubbing_job_id":"'+case[2]+'"}').encode(),raw=True)
            pair("bad task path",("bad",case[1],case[2],case[3]))
            pair("bad pub path",(case[0],"bad",case[2],case[3]))
            pair("wrong MIME",case,mime=None);pair("wrong auth",case,auth=False)
            for name,fixture in (("wrong owner",make(owner="python")),("no SRT",make(srt=False)),("not live",make(storage="deleting")),
                ("dub not succeeded",make(dubstate="failed")),("P1 not succeeded",make(pubstate="failed")),("foreign asset",make(key_owner=str(uuid4()))),
                ("receipt not native",make(receipt={"native_bilibili":False})),("receipt parts2",make(receipt={"native_bilibili":True,"confirmed":True,"parts":2,"aid":2,"bvid":"BVx"})),
                ("receipt aid missing",make(receipt={"native_bilibili":True,"confirmed":True,"parts":1,"bvid":"BVx"}))):
                before=snapshot(fixture);pair(name,fixture);assert before==snapshot(fixture)
            for body in ({"title":"x"*81},{"title":"bad\ncontrol"}):
                fixture=make();before=snapshot(fixture);pair("invalid title",fixture,{"dubbing_job_id":fixture[2],**body});assert before==snapshot(fixture)
            fixture=make();f.sql(f"UPDATE operation_inbox SET dubbing_source_video_key='v2/stale' WHERE id='{fixture[2]}'")
            before=snapshot(fixture);pair("stale raw",fixture);assert before==snapshot(fixture)
            fixture=make();f.sql(f"UPDATE operation_inbox SET dubbing_source_srt_key='v2/stale' WHERE id='{fixture[2]}'")
            before=snapshot(fixture);pair("stale SRT",fixture);assert before==snapshot(fixture)
            # Historical exact branch gate is disabled in this fixture.
            fixture=make();f.sql(f"DELETE FROM operation_inbox WHERE id='{fixture[1]}'")
            before=snapshot(fixture);pair("historical disabled",fixture);assert before==snapshot(fixture)
            f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('publish.platforms','{\"bilibili\":false}',1)")
            fixture=make();before=snapshot(fixture);pair("platform disabled",fixture);assert before==snapshot(fixture)
            f.sql("DELETE FROM app_settings WHERE key='publish.platforms'")
            if not a.baseline:
                def cfirst(fixture):
                    before=snapshot(fixture)
                    req={"dubbing_job_id":fixture[2]}
                    x=call(c[2],fixture,req);assert x[0]==200,x
                    after=snapshot(fixture)
                    assert after["append"]["state"]=="queued" and after["append"]["attempt"]==1
                    for k in ("task","pub","assets","storage"):assert before[k]==after[k],k
                    refs=[r for r in after["refs"] if r["owner_type"]=="native_bilibili_p2"]
                    assert len(refs)==1 and refs[0]["storage_key"]==fixture[3] and refs[0]["role"]=="p2_video"
                    for k in before["operations"]:
                        q=next(v for v in after["operations"] if v["id"]==k["id"])
                        assert all(q[x]==k[x] for x in k if not x.startswith("p2_") and x!="updated_at")
                    assert call(rust[2],fixture,req)==x and snapshot(fixture)==after
                    return x
                fixture=make();cfirst(fixture);cfirst(make(srt=False,parallel=True))
                t,p,d,k=fixture
                # Distinct verified source output replaces old reference only on retry.
                nd,nw=str(uuid4()),str(uuid4());nk=f"v2/dubbing/{t}/retry.mp4"
                f.sql(f"""INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage,configuration)
                    VALUES('{nw}','{t}',3,'succeeded','dubbing','{{}}');
                    INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,result,available_at)
                    VALUES('{nd}','{nw}','{t}','dubbing',3,'fixture:{nd}','succeeded','{{}}',now());
                    INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{t}','video_dubbed','{nk}');
                    INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
                    VALUES('{nk}','{'b'*64}',100,'live',now()+interval '2 days');
                    UPDATE operation_inbox SET dubbing_source_video_key='v2/raw/{t}/raw.mp4',
                    dubbing_source_srt_key='v2/sub/{t}/subtitle.srt',dubbing_output_video_key='{nk}',
                    dubbing_model_job_id='{uuid4()}',dubbing_model_status='succeeded',dubbing_run_created_at=now() WHERE id='{nd}';
                    UPDATE vr2_bilibili_p2_appends SET state='failed',uploaded_filename='old',uploaded_cid=123,last_error='fixture',
                    operator_evidence='{{"fixture":true}}',claimed_at=now(),finished_at=now() WHERE publish_job_id='{p}';""")
                req={"dubbing_job_id":nd};x=call(c[2],fixture,req);assert x[0]==200,x
                after=snapshot(fixture);assert after["append"]["attempt"]==2
                for k0 in ("uploaded_filename","uploaded_cid","last_error","operator_evidence","claimed_at","finished_at"):assert after["append"][k0] is None,k0
                refs=[r for r in after["refs"] if r["owner_type"]=="native_bilibili_p2"]
                assert len(refs)==1 and refs[0]["storage_key"]==nk
                assert call(rust[2],fixture,req)==x and snapshot(fixture)==after
                fixture=make();req={"dubbing_job_id":fixture[2]}
                with ThreadPoolExecutor(max_workers=6) as pool:
                    rows=list(pool.map(lambda i:call(c[2] if i<2 else rust[2],fixture,req),range(6)))
                assert all(v==rows[0] and v[0]==200 for v in rows),rows
                assert snapshot(fixture)["append"]["attempt"]==1
                if a.stress16:
                    fixture=make();req={"dubbing_job_id":fixture[2]}
                    with ThreadPoolExecutor(max_workers=16) as pool:
                        rows=list(pool.map(lambda i:call(c[2] if i<2 else rust[2],fixture,req),range(16)))
                    print("16-way stress statuses:",[v[0] for v in rows],flush=True)
                    assert rows[0][0]==200 and rows[1]==rows[0],rows
                    assert all(v==rows[0] or v[0]==500 for v in rows[2:]),rows
                    after=snapshot(fixture)
                    assert after["append"]["attempt"]==1
                    assert len([r for r in after["refs"] if r["owner_type"]=="native_bilibili_p2"])==1
                    assert call(c[2],fixture,req)==call(rust[2],fixture,req)==rows[0] and snapshot(fixture)==after
                # One AID is owned by at most one intent under cross-runtime race.
                aid+=1;one,two=seed(aid),seed(aid)
                with ThreadPoolExecutor(max_workers=2) as pool:
                    rows=list(pool.map(lambda v:call(v[0],v[1],{"dubbing_job_id":v[1][2]}),[(c[2],one),(rust[2],two)]))
                assert sorted(x[0] for x in rows)==[200,409],rows
                assert sum(snapshot(x)["append"] is not None for x in (one,two))==1
                for constraint in (False,True):
                    fixture=make();before=snapshot(fixture)
                    f.sql("""CREATE FUNCTION p2_fixture_fault() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN
                        IF NEW.owner_type='native_bilibili_p2' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END$$;""")
                    clause="CONSTRAINT TRIGGER p2_fixture_fault AFTER INSERT ON storage_object_refs DEFERRABLE INITIALLY DEFERRED" if constraint else "TRIGGER p2_fixture_fault BEFORE INSERT ON storage_object_refs"
                    f.sql("CREATE "+clause+" FOR EACH ROW EXECUTE FUNCTION p2_fixture_fault()")
                    try:
                        r,s=pair("injected rollback",fixture);assert r[0]==500 and snapshot(fixture)==before
                    finally:f.sql("DROP TRIGGER p2_fixture_fault ON storage_object_refs;DROP FUNCTION p2_fixture_fault()")
                    cfirst(fixture)
                fixture=make(legacy=True);before=snapshot(fixture)
                assert call(c[2],fixture,{"dubbing_job_id":fixture[2]})[0]==501 and before==snapshot(fixture)
            print("PASS native P2 baseline/refusal, C-first, retry, race, rollback and same receipt",flush=True)
        finally:
            if c:f.stop(c)
            if rust:stop_trace(rust);assert_trace(rust[3])
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":raise SystemExit("Retired unsafe legacy fixture; use bilibili_historical_p2_admission_differential.py with the reviewed private isolation wrapper.")
