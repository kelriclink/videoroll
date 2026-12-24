#!/usr/bin/env python3
"""Old intent + mixed native SAU state projection, no worker/external."""
import argparse,json,pathlib,tempfile,subprocess,time
from concurrent.futures import ThreadPoolExecutor
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from uuid import uuid4
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,js
from manual_publish_admission_differential import start_trace,stop_trace,assert_trace

def read(port,t,job=None,auth=True,query=""):
    h={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    url=f"http://127.0.0.1:{port}/api/v1/tasks/{t}/social_publish_jobs"+(f"/{job}" if job is not None else "")+query
    try:r=urlopen(Request(url,headers=h),timeout=10)
    except HTTPError as e:r=e
    with r:
        data=r.read()
        try:v=json.loads(data)
        except ValueError:v=data.decode("utf8","replace")
        return r.status,v,r.headers.get("Content-Type")
def task(owner="rust"):
    t=str(uuid4());f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','own','rendered','{owner}')");return t
def batch(t,runtime="rust-mixed-v1"):
    b=str(uuid4());f.sql(f"INSERT INTO publish_batches(id,task_id,state,request_json) VALUES('{b}','{t}','active',{js({'runtime':runtime})})");return b
def legacy(t,state="queued",*,offset=1,id=None,platform="douyin",account=None,ext=None,url=None):
    id=id or str(uuid4());account=account or str(uuid4());p=platform
    a=f.literal(ext) if ext is not None else "NULL";u=f.literal(url) if url is not None else "NULL"
    f.sql(f"""INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,task_id,stage,generation,request_json,attempt_count,max_attempts,
        sau_platform,sau_account_id,sau_video_key,sau_fingerprint,sau_job_id,sau_external_id,sau_external_url,created_at,updated_at)
        VALUES('{id}','v2:sau:intent:{id}','{state}','rust-v2','{t}','sau_publish',0,'{{"synthetic_private_metadata":"do not return"}}',3,1,
        '{p}','{account}','v2/render/{t}/fixture.mp4','fixture-fp','{uuid4()}',{a},{u},'2026-01-01T00:00:00Z'::timestamptz+interval '{offset} seconds',now())""")
    return id
def native(t,b,state="submitted",*,offset=1,id=None,platform="xiaohongshu",account=None,verified=False,ext=None,url=None):
    id=id or str(uuid4());a=f.literal(ext) if ext is not None else "NULL";u=f.literal(url) if url is not None else "NULL"
    response={"synthetic_secret":"must remain redacted"}
    if verified is not None:response["receipt_verified"]=verified
    f.sql(f"""INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,account_id,response_json,external_id,external_url,created_at)
    VALUES('{id}','{t}','{b}','{platform}','{state}',{f.literal(account) if account else 'NULL'},{js(response)},{a},{u},'2026-02-01T00:00:00Z'::timestamptz+interval '{offset} seconds')""")
    return id
def snapshot(t):
    return f.sql(f"""SELECT jsonb_build_object('task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
      'jobs',(SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p WHERE task_id='{t}'),
      'batch',(SELECT jsonb_agg(to_jsonb(b) ORDER BY id) FROM publish_batches b WHERE task_id='{t}'),
      'ops',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o WHERE task_id='{t}'))""")
def main():
    a=argparse.ArgumentParser();a.add_argument("--fixture-netns",action="store_true",required=True);a.add_argument("--baseline",action="store_true");args=a.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-social-read-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root);rust=start_trace(root,db);c=f.start(f.C,root,db);count=0
            def pair(name,t,job=None,**kw):
                nonlocal count
                count+=1;x=read(rust[2],t,job,**kw);y=read(c[2],t,job,**kw)
                if args.baseline:print("BASELINE",name,x if name!="cap" else (x[0],len(x[1])),y[0],flush=True)
                else:assert x==y,(name,x,y)
                return x
            t=task();pair("empty",t);h=task("python");pair("historical visible empty",h)
            b=batch(t);old=[]
            for i,s in enumerate(("queued","dispatching","accepted","submitted","published","unknown","failed"),1):
                old.append(legacy(t,s,offset=i,ext="fixture-id" if s=="published" else None))
                pair("legacy "+s,t,old[-1])
            jobs=[]
            for i,(s,ver,ext,url) in enumerate((("submitted",False,None,None),("submitted",False,"",""),("submitted","false",None,None),("submitted",True,None,None),("submitted",None,None,None),("submitted",False,"x",None),("submitted",False,None,"url"),("published",False,None,None),("unknown",False,None,None),("failed",False,None,None)),1):
                jobs.append(native(t,b,s,offset=i,verified=ver,ext=ext,url=url))
                pair("native "+str(i),t,jobs[-1])
            native(t,b,"published",platform="bilibili");native(t,batch(t,"legacy"),"published")
            # Native detail wins over same old intent UUID, while list keeps both.
            native(t,b,"published",id=old[0],offset=30,ext="same-id")
            before=snapshot(t);pair("native precedence same id",t,old[0]);x=pair("mixed list",t)
            assert x[0]==200 and [r["job_id"] for r in x[1]][:len(old)]==list(reversed(old))
            assert all(r["response"] is None for r in x[1]) and "synthetic_private_metadata" not in json.dumps(x)
            assert snapshot(t)==before
            pair("detail upper",t.upper(),jobs[0].upper());pair("detail simple",t.replace("-",""),jobs[0].replace("-",""))
            pair("detail braced","%7B"+t+"%7D","%7B"+jobs[0]+"%7D")
            pair("detail urn","urn%3Auuid%3A"+t,"urn%3Auuid%3A"+jobs[0])
            pair("list query",t,query="?limit=1");pair("detail query",t,jobs[0],query="?x=y")
            pair("unauth list",t,auth=False);pair("unauth malformed","bad","bad",auth=False)
            pair("bad task list","bad");pair("bad task detail","bad",jobs[0]);pair("bad job",t,"bad")
            pair("missing task",str(uuid4()));pair("wrong task",h,jobs[0]);pair("missing detail",t,str(uuid4()))
            pair("encoded question",t,jobs[0]+"%3Ffake");pair("encoded hash",t,jobs[0]+"%23fake")
            # Exact old-first truncation: 98 old intents, 5 native jobs.
            cap=task();cb=batch(cap)
            ids=[str(uuid4()) for _ in range(98)]
            values=[]
            for i,id in enumerate(ids):
                values.append(f"('{id}','v2:sau:intent:{id}','queued','rust-v2','{cap}','sau_publish',0,'{{}}',1,1,'douyin','{uuid4()}','fixture','fp','2026-01-01T00:00:00Z'::timestamptz+interval '{i} seconds')")
            f.sql("INSERT INTO operation_inbox(id,operation_key,status,runtime_engine,task_id,stage,generation,request_json,attempt_count,max_attempts,sau_platform,sau_account_id,sau_video_key,sau_fingerprint,created_at) VALUES "+",".join(values))
            nn=[native(cap,cb,offset=i) for i in range(5)]
            before=snapshot(cap);x=pair("cap",cap)
            assert x[0]==200 and len(x[1])==100 and [j["job_id"] for j in x[1]]==list(reversed(ids))+list(reversed(nn))[:2]
            assert snapshot(cap)==before
            # Historical visibility is not limited to native Rust ownership.
            hb=batch(h);ho=legacy(h,ext="old historical");hn=native(h,hb,verified=False)
            before=snapshot(h);pair("historical old detail",h,ho);pair("historical mixed detail",h,hn);pair("historical populated list",h);assert before==snapshot(h)
            # Native tie breaker is id descending; legacy ordering priority survives truncation.
            tie=task();tb=batch(tie);one=native(tie,tb,offset=1);two=native(tie,tb,offset=1)
            x=pair("native timestamp tie",tie);assert [r["job_id"] for r in x[1]]==sorted((one,two),reverse=True)
            a1=legacy(cap,offset=99);a2=legacy(cap,offset=100)
            before=snapshot(cap);x=pair("old-only cap",cap);assert [r["job_id"] for r in x[1]]==[a2,a1]+list(reversed(ids)) and snapshot(cap)==before
            # Corrupt old projection is an original typed decode failure.
            corrupt=task();bad=legacy(corrupt);f.sql(f"UPDATE operation_inbox SET sau_platform=NULL WHERE id='{bad}'")
            before=snapshot(corrupt);x=pair("corrupt old list",corrupt);assert x[0]==500
            x=pair("corrupt old detail",corrupt,bad);assert x[0]==500 and snapshot(corrupt)==before
            if not args.baseline:
                # Legacy list/detail decode hidden typed columns before redaction.
                hidden=task();hid=legacy(hidden);hb2=batch(hidden)
                for col in ("request_json","sau_platform_options"):
                    for label,value in (("scalar","'false'::jsonb"), ("nested decimals","'{\"secret\":[1.25,-2e-30,null]} '::jsonb"),
                                        ("depth127","(repeat('[',127)||'0'||repeat(']',127))::jsonb")):
                        f.sql(f"UPDATE operation_inbox SET {col}={value} WHERE id='{hid}'")
                        before=snapshot(hidden);x=pair(col+" valid "+label,hidden,hid);assert x[0]==200 and x[1]["response"] is None
                        assert pair(col+" list "+label,hidden)[0]==200 and before==snapshot(hidden)
                    for label,value in (("nonfinite number","'1e309'::jsonb"), ("depth128","(repeat('[',128)||'0'||repeat(']',128))::jsonb")):
                        f.sql(f"UPDATE operation_inbox SET {col}={value} WHERE id='{hid}'")
                        before=snapshot(hidden);assert pair(col+" invalid "+label,hidden,hid)[0]==500
                        assert pair(col+" list invalid "+label,hidden)[0]==500 and before==snapshot(hidden)
                    f.sql(f"UPDATE operation_inbox SET {col}='{{}}'::jsonb WHERE id='{hid}'")
                # Valid finite numbers near the host float bound and oversized
                # hidden fields are deliberately held, never returned as DTOs.
                for value in ("'1.5e308'::jsonb", "to_jsonb(repeat('x',262145))"):
                    f.sql(f"UPDATE operation_inbox SET request_json={value} WHERE id='{hid}'")
                    before=snapshot(hidden);assert read(rust[2],hidden,hid)[0]==200
                    assert read(c[2],hidden,hid)[0]==503 and read(c[2],hidden)[0]==503 and before==snapshot(hidden)
                # A known invalid second field dominates a bounded first field.
                f.sql(f"UPDATE operation_inbox SET sau_platform_options='1e309'::jsonb WHERE id='{hid}'")
                before=snapshot(hidden);assert pair("known invalid beats hold",hidden,hid)[0]==500 and before==snapshot(hidden)
                f.sql(f"UPDATE operation_inbox SET request_json='{{}}',sau_platform_options='{{}}' WHERE id='{hid}'")
                # Chrono may panic on PostgreSQL infinity, so only assert safe C
                # refusal; no Rust wire-parity claim on this unqualified case.
                for col in ("sau_dispatched_at","sau_accepted_at","finished_at","created_at","updated_at"):
                    f.sql(f"UPDATE operation_inbox SET {col}='infinity'::timestamptz WHERE id='{hid}'")
                    before=snapshot(hidden);assert read(c[2],hidden,hid)[0]==500 and read(c[2],hidden)[0]==500 and before==snapshot(hidden)
                    f.sql(f"UPDATE operation_inbox SET {col}='2026-01-01 UTC'::timestamptz WHERE id='{hid}'")
                f.sql(f"UPDATE operation_inbox SET updated_at='10000-01-01 UTC'::timestamptz WHERE id='{hid}'")
                before=snapshot(hidden);assert read(rust[2],hidden,hid)[0]==200 and read(c[2],hidden,hid)[0]==503 and before==snapshot(hidden)
                f.sql(f"UPDATE operation_inbox SET request_json='1e309'::jsonb WHERE id='{hid}'")
                native(hidden,hb2,id=hid)
                before=snapshot(hidden);assert pair("native detail precedes invalid legacy",hidden,hid)[0]==200
                assert pair("legacy list remains invalid",hidden)[0]==500 and before==snapshot(hidden)
                # Legacy rows outside the original first-100 selection never
                # influence list qualification, but detail still checks them.
                legacy(cap,offset=101)  # 101 legacy rows; oldest is now excluded
                f.sql(f"UPDATE operation_inbox SET request_json='1e309'::jsonb WHERE id='{ids[0]}'")
                before=snapshot(cap);assert pair("invalid old row outside cap",cap)[0]==200
                assert pair("invalid old detail outside cap",cap,ids[0])[0]==500 and before==snapshot(cap)
                # Raw response_json can contain arbitrary metadata; do not return it.
                large=task();lb=batch(large);lj=native(large,lb)
                f.sql(f"UPDATE publish_jobs SET response_json=jsonb_build_object('receipt_verified',false,'fixture',repeat('x',2100000)) WHERE id='{lj}'")
                x=pair("redact huge hidden response",large,lj);assert x[0]==200 and x[1]["response"] is None and x[1]["state"]=="unknown"
                f.sql(f"UPDATE publish_jobs SET external_url=repeat('x',2100000) WHERE id='{lj}'")
                before=snapshot(large);held=read(c[2],large,lj);assert held[0]==501 and before==snapshot(large),held
                held=read(c[2],large);assert held[0]==501 and before==snapshot(large),held
                # Aggregate exceeds budget although each individual row fits.
                f.sql(f"UPDATE publish_jobs SET external_url=repeat('x',1100000) WHERE id='{lj}'")
                lj2=native(large,lb);f.sql(f"UPDATE publish_jobs SET external_url=repeat('y',1100000) WHERE id='{lj2}'")
                before=snapshot(large);held=read(c[2],large);assert held[0]==501 and before==snapshot(large),held
                # Blocked DB read stays off-loop and expires; no side effect.
                command="SET application_name='social_read_fixture_lock';BEGIN;LOCK TABLE publish_jobs IN ACCESS EXCLUSIVE MODE;SELECT pg_sleep(7);COMMIT;"
                proc=subprocess.Popen(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",command],stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                try:
                    for _ in range(40):
                        if f.sql("SELECT count(*) FROM pg_stat_activity WHERE application_name='social_read_fixture_lock' AND wait_event='PgSleep'")=="1":break
                        time.sleep(.05)
                    else:raise RuntimeError("fixture lock unavailable")
                    with ThreadPoolExecutor(max_workers=1) as pool:
                        fut=pool.submit(read,c[2],t,jobs[0]);time.sleep(.15)
                        start=time.monotonic()
                        with urlopen(f"http://127.0.0.1:{c[2]}/health",timeout=1.5) as r:assert r.status==200
                        assert time.monotonic()-start<1.5
                        assert fut.result()[0]==500
                finally:assert proc.wait(timeout=12)==0
                assert read(c[2],t,jobs[0])==read(rust[2],t,jobs[0])
            print("PASS social publish read cases",count,flush=True)
        finally:
            if c:f.stop(c)
            if rust:stop_trace(rust);assert_trace(rust[3])
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
