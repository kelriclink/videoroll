#!/usr/bin/env python3
"""Typed dormant canonical SAU admission; actual native router, never worker."""
import argparse,json,os,pathlib,subprocess,tempfile
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from uuid import uuid4
from concurrent.futures import ThreadPoolExecutor
import sau_direct_intake_fixture as h

A=h.A
B="11111111-1111-4111-8111-000000000074"
f=h.f

def raw_request(port,p,body):
    req=Request(f"http://127.0.0.1:{port}/sau/{p}/publish",headers={"Content-Type":"application/json","x-videoroll-internal-token":h.TOKEN},data=body if isinstance(body,bytes) else json.dumps(body,ensure_ascii=False).encode(),method="POST")
    try:r=urlopen(req,timeout=12)
    except HTTPError as e:r=e
    with r:return r.status,json.load(r)

def driver(root,db,marker,p,body):
    env={"PATH":os.environ["PATH"],"VR_SAU_INTAKE_FIXTURE_ROOT":str(root),
         "VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db,"VR_SAU_INTAKE_FIXTURE_MARKER":marker}
    trace=root/("typed-"+uuid4().hex+".trace")
    raw=body.decode() if isinstance(body,bytes) else json.dumps(body,ensure_ascii=False)
    r=subprocess.run(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect","-o",str(trace),str(h.DRIVER),"--typed",p,raw],env=env,capture_output=True,text=True,check=True)
    h.trace(trace,root,h.DRIVER);v=json.loads(r.stdout);return v["status"],v["body"]

def make(t,p,account,kind="storage",cover=False):
    key=f"typed/{t}/视频 file.mp4"
    f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{t}','video_raw',{f.literal(key)})")
    result={"platform":p,"task_id":t,"account_id":account,"video":{"key":key},
            "meta":{"title":"　Test 视频　","description":"\t description 中文  ","tags":[" #Tag ","TAG","##Second",12,True,{},""]},
            "platform_options":{"nested":{"a":[1,-2,18446744073709551615],"text":"中文"},"flag":True}}
    if kind!="storage":result["video"]["type"]=kind
    if cover:
        c=f"typed/{t}/封面.png";f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{t}','cover_image',{f.literal(c)})")
        result["cover"]={"type":"s3","key":c}
    return result

def normalize(s,t):
    # Multiple synthetic assets are registered sequentially. The helper
    # normalizes UUIDs/timestamps and verifies original inbox deadline.
    return h.normalize(s,t)

def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    with tempfile.TemporaryDirectory(prefix="vr-sau-intake-") as tmp:
        root=pathlib.Path(tmp);rust=None
        try:
            db=h.init(root);marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            f.sql(f"INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state) VALUES('{A}','xiaohongshu','fixture-direct-xhs','',true,'valid'),('{B}','kuaishou','fixture-direct-ks','',true,'valid')")
            rust=h.launch(root,db,marker);port=rust[2]
            def pair(p,account,mutate=lambda x:x,kind="storage",cover=False,success=True,taskopts=None):
                rt=h.task(**(taskopts or {}));ct=h.task(**(taskopts or {}))
                rb=mutate(make(rt,p,account,kind,cover));cb=mutate(make(ct,p,account,kind,cover));before=h.state(ct)
                rr=raw_request(port,p,rb);cr=driver(root,db,marker,p,cb)
                if success:
                    assert rr[0]==cr[0]==200,(rr,cr)
                    rn,cn=normalize(h.state(rt),rt),normalize(h.state(ct),ct)
                    assert rn==cn,(rn,cn)
                    snap=h.state(ct);assert raw_request(port,p,cb)==cr and driver(root,db,marker,p,cb)==cr and h.state(ct)==snap
                else:
                    assert rr==cr and rr[0]>=400 and h.state(ct)==before,(rr,cr)
                return cr
            pair("xiaohongshu",A,cover=True)
            pair("kuaishou",B,kind="s3",cover=True)
            pair("xiaohongshu",A,lambda x:{**x,"task_id":x["task_id"].replace("-","").upper(),"account_id":x["account_id"].upper(),"meta":{"title":9223372036854775807,"desc":0,"tags":"#One, one， #Two, ##Three"},"platform_options":{},"force_retry":False})
            pair("kuaishou",B,lambda x:{**x,"meta":{"title":1,"tags":list(range(15))},"cover":None})
            for mutate in (
                lambda x:{**x,"platform":"kuaishou"},
                lambda x:{**x,"force_retry":True},
                lambda x:{**x,"video":{"type":"bad","key":"fixture"}},
                lambda x:{**x,"video":{"key":"../secret"}},
                lambda x:{**x,"video":{"key":"not/owned.mp4"}},
                lambda x:{**x,"cover":{"key":"not/owned.png"}},
                lambda x:{**x,"meta":{"title":"　 "}},
                lambda x:{**x,"meta":{"title":"Test","tags":list(range(11))}},
                lambda x:{**x,"meta":[]},
                lambda x:{**x,"platform_options":None},
                lambda x:{**x,"account_id":str(uuid4())},
                lambda x:{**x,"account_id":B},
            ):pair("xiaohongshu",A,mutate,success=False)
            for taskopts in ({"owner":"python"},{"license":"unknown"},{"status":"canceled"}):pair("xiaohongshu",A,success=False,taskopts=taskopts)
            # No runtime calls for unsupported branches; refuse before any
            # transaction writes, preserve the actual task/asset rows.
            for alter in (
                lambda x:{**x,"batch_id":str(uuid4())},
                lambda x:{**x,"meta":{"title":"test","tags":["非ASCII"]}},
                lambda x:{**x,"platform_options":{"fraction":1.5}},
                lambda x:{**x,"platform_options":{"x":"a\u0000b"}},
                lambda x:json.dumps(x).replace('"meta":', '"force_retry":false,"force_retry":true,"meta":').encode()
            ):
                t=h.task();body=alter(make(t,"xiaohongshu",A));before=h.state(t)
                assert driver(root,db,marker,"xiaohongshu",body)[0]==501 and h.state(t)==before
            # Existing receipt from original route can be replayed through
            # typed core even with missing registered input media (original
            # checks media key syntax before prior, ownership only for new).
            t=h.task();body=make(t,"xiaohongshu",A);rr=raw_request(port,"xiaohongshu",body)
            before=h.state(t);body["video"]={"key":"absent-but-valid.mp4"}
            assert driver(root,db,marker,"xiaohongshu",body)==rr and h.state(t)==before
            # New implementation's own transaction and existing-receipt
            # boundaries, not only the fixed driver.
            pair("xiaohongshu",A,taskopts={"status":"published"})
            for flag,value,restore in (("is_active","false","true"),("check_state","'invalid'","'valid'")):
                f.sql(f"UPDATE accounts SET {flag}={value} WHERE id='{A}'")
                try:pair("xiaohongshu",A,success=False)
                finally:f.sql(f"UPDATE accounts SET {flag}={restore} WHERE id='{A}'")
            login=str(uuid4());f.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) VALUES('{login}','fixture-login-{login}','rust-sau-login','pending',{{}}::jsonb)".replace("{}::jsonb",h.js({"platform":"xiaohongshu","account_name":"fixture-direct-xhs"})))
            try:pair("xiaohongshu",A,success=False)
            finally:f.sql(f"DELETE FROM operation_inbox WHERE id='{login}'")
            for st,started in (("submitting",False),("submitting",True),("unknown",False),("published",True)):
                rt=h.task();ct=h.task();rb=make(rt,"xiaohongshu",A);cb=make(ct,"xiaohongshu",A)
                h.prior(rt,status=st,started=started);h.prior(ct,status=st,started=started)
                rr=raw_request(port,"xiaohongshu",rb);cr=driver(root,db,marker,"xiaohongshu",cb)
                assert rr[0]==cr[0]==200 and normalize(h.state(rt),rt)==normalize(h.state(ct),ct)
            t=h.task();body=make(t,"xiaohongshu",A);h.batch(t,mixed=True);before=h.state(t)
            assert raw_request(port,"xiaohongshu",body)==driver(root,db,marker,"xiaohongshu",body) and h.state(t)==before
            for state in ("pending","native_pending"):
                t=h.task();body=make(t,"xiaohongshu",A);key="fixture-owned-"+uuid4().hex
                j=h.prior(t,operation=key)
                f.sql(f"INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,operation_key,status) VALUES('{uuid4()}','publish.dispatch','publish_job','{j}','social_publisher.process_job','{{}}','{key}','{state}')")
                if state=="native_pending":
                    f.sql(f"INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json) VALUES('{uuid4()}','{key}','legacy-fixture','pending','{{}}')")
                before=h.state(t);rr=raw_request(port,"xiaohongshu",body);cr=driver(root,db,marker,"xiaohongshu",body)
                assert rr==cr and rr[0]==409 and h.state(t)==before
            t=h.task();body=make(t,"kuaishou",B)
            with ThreadPoolExecutor(max_workers=6) as pool:
                futures=[pool.submit(driver,root,db,marker,"kuaishou",body) if i%2 else pool.submit(raw_request,port,"kuaishou",body) for i in range(6)]
                receipts=[v.result() for v in futures]
            assert all(x==receipts[0] and x[0]==200 for x in receipts)
            snap=h.state(t);assert len(snap["jobs"])==len(snap["events"])==len(snap["ops"])==1
            f.sql("CREATE FUNCTION fixture_typed_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RAISE EXCEPTION 'fixture rollback'; END;$$")
            for table,deferred in (("outbox_events",False),("operation_inbox",True)):
                timing="CONSTRAINT TRIGGER fixture_typed_fail AFTER INSERT" if deferred else "TRIGGER fixture_typed_fail BEFORE INSERT"
                clause=" DEFERRABLE INITIALLY DEFERRED" if deferred else ""
                f.sql(f"CREATE {timing} ON {table}{clause} FOR EACH ROW EXECUTE FUNCTION fixture_typed_fail()")
                try:
                    for engine in ("rust","c"):
                        t=h.task();body=make(t,"kuaishou",B);snap=h.state(t)
                        out=raw_request(port,"kuaishou",body) if engine=="rust" else driver(root,db,marker,"kuaishou",body)
                        assert out==(500,{"detail":"internal server error"}) and h.state(t)==snap
                finally:f.sql(f"DROP TRIGGER fixture_typed_fail ON {table}")
            f.sql("DROP FUNCTION fixture_typed_fail()")
            print("PASS typed native exact historical replay/repair and legacy collision, account validation, mixed ownership, six-way concurrent intake, immediate/deferred rollback",flush=True)
            print("PASS typed XHS/Kuaishou actual canonical admission: four new/replay pairs; 15 exact no-write refusals; five unsupported no-write holds; original prior receipt ownership ordering",flush=True)
        finally:
            if rust:h.stop(rust);h.trace(rust[3],root,h.RUST)
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
