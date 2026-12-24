#!/usr/bin/env python3
"""Typed explicit batch differential, isolated native intake only."""
import argparse,json,pathlib,subprocess,tempfile
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import sau_direct_intake_fixture as h
import sau_direct_typed_differential as typed

A,B,f=h.A,typed.B,h.f
def target(p="xiaohongshu",account=A):
    return {"platform":p,"account_id":account,"key":f"{p}:{account}"}
def batch(t,targets=None,mixed=False,sql=None):
    b=h.batch(t,mixed)
    if targets is not None or sql is not None:
        f.sql(f"UPDATE publish_batches SET expected_targets={sql if sql is not None else h.js(targets)} WHERE id='{b}'")
    return b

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
            def make(t,p="xiaohongshu",a=A,targets=None,**batchopts):
                b=batch(t,targets,**batchopts)
                body=typed.make(t,p,a,cover=True);body["batch_id"]=b
                return body,b
            def request(body,engine):
                p=body["platform"]
                return typed.raw_request(port,p,body) if engine=="r" else typed.driver(root,db,marker,p,body)
            def pair(setup,ok=True):
                rt=h.task();ct=h.task()
                rb=setup(rt);cb=setup(ct);before_r=h.state(rt);before_c=h.state(ct)
                rr=request(rb,"r");cr=request(cb,"c")
                if ok:
                    assert rr[0]==cr[0]==200,(rr,cr)
                    assert h.normalize(h.state(rt),rt)==h.normalize(h.state(ct),ct),(h.normalize(h.state(rt),rt),h.normalize(h.state(ct),ct))
                    snap=h.state(ct)
                    assert request(cb,"r")==request(cb,"c")==cr and h.state(ct)==snap
                    assert snap["task"]==before_c["task"] and snap["batches"]==before_c["batches"]
                else:
                    assert rr==cr and rr[0]>=400 and h.state(rt)==before_r and h.state(ct)==before_c,(rr,cr)
                return cr
            pair(lambda t:make(t,targets=[target(),target("kuaishou",B)])[0])
            pair(lambda t:make(t,p="kuaishou",a=B,targets=[target("kuaishou",B),{"platform":"bilibili","account_id":2,"key":False}])[0])
            pair(lambda t:make(t,targets=[{"platform":"xiaohongshu","account_id":A,"key":""}]+[target("douyin",str(i)) for i in range(63)])[0])
            for targets in (
                [],{},[target()]*2,[target(),{"platform":"invalid"}],
                [target(),{"platform":"douyin","account_id":"aa","key":"mismatch"}],
                [target("douyin",str(i)) for i in range(65)],
                [{"platform":"xiaohongshu","account_id":A.replace("-","")}],
                [{"platform":"xiaohongshu","account_id":None}],
                [target("kuaishou",B)],
            ):
                pair(lambda t:make(t,targets=targets)[0],False)
            pair(lambda t:{**make(t)[0],"batch_id":batch(h.task())},False)
            pair(lambda t:{**make(t,targets=[target("kuaishou",B)])[0],"account_id":B},False)
            pair(lambda t:make(t,sql="'null'::jsonb")[0],False)
            for value in ("1e309","-1e309","["*128+"0"+"]"*128):
                pair(lambda t:make(t,sql=f.literal('[{"platform":"xiaohongshu","account_id":"'+A+'","extra":'+value+'}]')+"::jsonb")[0],False)
            for value in ("2e308","1.25"):
                t=h.task();body,_=make(t,sql=f.literal('[{"platform":"xiaohongshu","account_id":"'+A+'","extra":'+value+'}]')+"::jsonb")
                before=h.state(t);assert request(body,"c")[0]==501 and h.state(t)==before
            t=h.task();body,_=make(t,targets=[target(),target("douyin","x"*513)]);before=h.state(t)
            assert request(body,"c")[0]==501 and h.state(t)==before
            t=h.task();body,_=make(t,sql=f"jsonb_build_array(jsonb_build_object('platform','xiaohongshu','account_id','{A}','extra',repeat('x',131073)))")
            before=h.state(t);assert request(body,"c")[0]==501 and h.state(t)==before
            # Actual prior ordering, copy and rebind. The original receipt
            # is read from the resulting row, not the supplied input media.
            def historical(t,state="submitting",binding="none",mixed=False,invalid=False):
                body,b=make(t,mixed=mixed)
                old=(b if binding=="exact" else batch(t) if binding=="other" else None)
                j=h.prior(t,old,state)
                if state in ("submitted","published"):
                    f.sql(f"UPDATE publish_jobs SET cover_key='synthetic',meta_json='[1,2]'::jsonb,external_id='old-external',external_url='https://example.invalid/receipt',started_at='infinity',finished_at='2020-01-01' WHERE id='{j}'")
                if invalid:
                    f.sql(f"UPDATE publish_jobs SET response_json='1e309'::jsonb WHERE id='{j}'")
                body["video"]={"key":"not-owned.mp4"}
                return body
            for state,binding in (("submitted","other"),("published","none"),("unknown","none"),("submitting","none"),("submitting","exact")):
                pair(lambda t:historical(t,state,binding))
            pair(lambda t:historical(t,"unknown","exact",True))
            def opaque_meta(t):
                body,b=make(t);old=batch(t);j=h.prior(t,old,"published")
                raw='{"huge":1e309,"depth":'+'['*128+'0'+']'*128+'}'
                f.sql(f"UPDATE publish_jobs SET meta_json={f.literal(raw)}::jsonb WHERE id='{j}'")
                return body
            pair(opaque_meta)
            for state,binding,mixed in (("submitting","other",False),("unknown","other",False),("published","none",True),("submitting","none",True)):
                pair(lambda t:historical(t,state,binding,mixed),False)
            for state,binding in (("published","other"),("unknown","none"),("submitting","none"),("submitting","exact")):
                pair(lambda t:historical(t,state,binding,invalid=True),False)
            def priority(t):
                body,b=make(t);h.prior(t,b,"unknown");h.prior(t,batch(t),"published");return body
            pair(priority)
            def chronology(t):
                body,b=make(t,mixed=True);j=h.prior(t,None,"submitting")
                f.sql(f"UPDATE publish_jobs SET started_at='infinity' WHERE id='{j}'")
                return body
            pair(chronology,False)
            # Same task + batch requests across both runtimes serialize under
            # the original task lock, preserving one native dispatch.
            t=h.task();body,b=make(t)
            with ThreadPoolExecutor(max_workers=6) as ex:
                results=list(ex.map(lambda x:request(body,x),"rcrcrc"))
            assert len({json.dumps(x,sort_keys=True) for x in results})==1 and results[0][0]==200,results
            after=h.state(t);assert len(after["jobs"])==len(after["events"])==len(after["ops"])==1
            t=h.task();first,b=make(t);second={**first,"batch_id":batch(t)}
            with ThreadPoolExecutor(max_workers=2) as ex:
                results=list(ex.map(lambda x:request(*x),[(first,"r"),(second,"c")]))
            assert sorted(x[0] for x in results)==[200,409],results
            after=h.state(t);assert len(after["jobs"])==len(after["ops"])==1
            t=h.task();first,b=make(t,targets=[target(),target("kuaishou",B)])
            second={**first,"platform":"kuaishou","account_id":B,"cover":None,"video":{**first["video"],"type":"s3"}}
            with ThreadPoolExecutor(max_workers=2) as ex:
                results=list(ex.map(lambda x:request(*x),[(first,"r"),(second,"c")]))
            assert all(x[0]==200 for x in results),results
            after=h.state(t);assert len(after["jobs"])==len(after["events"])==len(after["ops"])==2
            f.sql("CREATE FUNCTION fixture_batch_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RAISE EXCEPTION 'fixture rollback'; END;$$")
            for table,deferred in (("outbox_events",False),("operation_inbox",True)):
                timing="CONSTRAINT TRIGGER fixture_batch_fail AFTER INSERT" if deferred else "TRIGGER fixture_batch_fail BEFORE INSERT"
                clause=" DEFERRABLE INITIALLY DEFERRED" if deferred else ""
                f.sql(f"CREATE {timing} ON {table}{clause} FOR EACH ROW EXECUTE FUNCTION fixture_batch_fail()")
                try:
                    for engine in ("r","c"):
                        for repair in (False,True):
                            t=h.task();body,b=make(t)
                            if repair:h.prior(t)
                            snap=h.state(t)
                            assert request(body,engine)==(500,{"detail":"internal server error"}) and h.state(t)==snap
                finally:f.sql(f"DROP TRIGGER fixture_batch_fail ON {table}")
            for state,timing in (("published","BEFORE INSERT"),("unknown","BEFORE UPDATE")):
                f.sql(f"CREATE TRIGGER fixture_batch_fail {timing} ON publish_jobs FOR EACH ROW EXECUTE FUNCTION fixture_batch_fail()")
                try:
                    for engine in ("r","c"):
                        t=h.task();body,b=make(t)
                        # Seed before enabling the trigger on INSERT.
                        f.sql("ALTER TABLE publish_jobs DISABLE TRIGGER fixture_batch_fail")
                        try:h.prior(t,None,state)
                        finally:f.sql("ALTER TABLE publish_jobs ENABLE TRIGGER fixture_batch_fail")
                        snap=h.state(t)
                        assert request(body,engine)==(500,{"detail":"internal server error"}) and h.state(t)==snap
                finally:f.sql("DROP TRIGGER fixture_batch_fail ON publish_jobs")
            f.sql("DROP FUNCTION fixture_batch_fail()")
            print("PASS typed explicit native batch target validation, registered input, prior priority/copy/rebind/repair, invalid receipt rollback, mixed ordering, cross-engine concurrency",flush=True)
        finally:
            if rust:h.stop(rust);h.trace(rust[3],root,h.RUST)
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
