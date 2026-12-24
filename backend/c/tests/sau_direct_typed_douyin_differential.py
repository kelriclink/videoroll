#!/usr/bin/env python3
"""Canonical Douyin native intake and metadata only; no platform worker."""
import argparse,json,pathlib,subprocess,tempfile
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import sau_direct_intake_fixture as h
import sau_direct_typed_differential as typed
import sau_direct_typed_batch_differential as bat

D="11111111-1111-4111-8111-000000000075"
f=h.f

def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    with tempfile.TemporaryDirectory(prefix="vr-sau-intake-") as tmp:
        root=pathlib.Path(tmp);rust=None
        try:
            db=h.init(root);marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            f.sql(f"INSERT INTO accounts(id,platform,name,secrets_encrypted,is_active,check_state) VALUES('{D}','douyin','fixture-direct-douyin','',true,'valid')")
            rust=h.launch(root,db,marker);port=rust[2]
            def setup(t,meta,batch=False):
                body=typed.make(t,"douyin",D,kind="s3",cover=True)
                body["meta"]=meta
                if batch:body["batch_id"]=bat.batch(t,[bat.target("douyin",D)])
                return body
            def request(body,engine):
                return typed.raw_request(port,"douyin",body) if engine=="r" else typed.driver(root,db,marker,"douyin",body)
            def pair(meta,expected,batch=False,alter=lambda x:x,opts=None):
                rt=h.task(**(opts or {}));ct=h.task(**(opts or {}))
                rb=alter(setup(rt,meta,batch));cb=alter(setup(ct,meta,batch))
                rs=h.state(rt);cs=h.state(ct)
                rr=request(rb,"r");cr=request(cb,"c")
                if expected is None:
                    assert rr==cr and rr[0]>=400 and h.state(rt)==rs and h.state(ct)==cs,(rr,cr)
                else:
                    assert rr[0]==cr[0]==200,(rr,cr)
                    sr,sc=h.state(rt),h.state(ct)
                    assert h.normalize(sr,rt)==h.normalize(sc,ct),(sr,sc)
                    assert sc["jobs"][0]["meta_json"]["meta"]==expected,sc["jobs"][0]["meta_json"]
                    assert request(cb,"r")==request(cb,"c")==cr and h.state(ct)==sc
                    if batch:assert cs["task"]==sc["task"] and cs["batches"]==sc["batches"]
                return cr
            tags=["#one","ONE","VideoRoll","#two","three","four","five"]
            expected={"title":"Test","desc":"原作者：Author","tags":["one","two","three","four"]}
            pair({"title":"　【熟肉】 【熟肉】Test - aUtHoR　","desc":"原作者：Author","tags":tags},expected)
            for sep in [" - "," — "," – ","-","—","–"]:
                pair({"title":"Test"+sep+"Author","desc":"原作者: Author","tags":tags},expected,batch=sep==" – ")
            pair({"title":"【熟肉】　【熟肉】","desc":"none"},{"title":"未命名","desc":"原作者：未提供","tags":[]})
            pair({"title":"Test—作者甲","desc":"\r\n作者：\t\r\n 博主: 作者甲\r\n原作者: Later","tags":"#Tag,TAG，videoroll,2,3,4,5"},{"title":"Test","desc":"原作者：作者甲","tags":["Tag","2","3","4"]})
            pair({"title":"作者甲","desc":"UP：作者甲"},{"title":"作者甲","desc":"原作者：作者甲","tags":[]})
            pair({"title":"标题汉字","desc":"作者: A"},{"title":"标题汉字","desc":"原作者：A","tags":[]})
            pair({"title":"没有匹配后缀","desc":"　作者：　作者甲　"},{"title":"没有匹配后缀","desc":"原作者：作者甲","tags":[]})
            pair({"title":"Test","desc":"","description":" UP: Alternate"},{"title":"Test","desc":"原作者：Alternate","tags":[]})
            pair({"title":"Test","desc":"  ","description":"原作者: ignored"},{"title":"Test","desc":"原作者：未提供","tags":[]})
            author="中"*997+"😀"
            pair({"title":"Test","desc":"原作者："+author},{"title":"Test","desc":"原作者："+"中"*996,"tags":[]})
            pair({"title":"Test","desc":"原作者："+"中"*995+"😀后"},{"title":"Test","desc":"原作者："+"中"*995+"😀","tags":[]})
            pair({"title":"Test","desc":"原作者："+"中"*995+"　尾"},{"title":"Test","desc":"原作者："+"中"*995,"tags":[]})
            pair({"title":12,"desc":0,"tags":[12,True,{},0,12]},{"title":"12","desc":"原作者：未提供","tags":["12","0"]})
            pair({"title":"-Author","desc":"原作者：Author"},{"title":"-Author","desc":"原作者：Author","tags":[]})
            pair({"title":"Test","desc":"UP: author","tags":["#VIDEOroll","a","b","c","d","e"]},{"title":"Test","desc":"原作者：author","tags":["a","b","c","d"]},opts={"status":"published"})
            for meta in ({"title":""},{"title":"　 "},[],{"title":True}):pair(meta,None)
            valid={"title":"Test","desc":"原作者：Author"}
            for alter in (lambda x:{**x,"force_retry":True},lambda x:{**x,"platform":"xiaohongshu"},lambda x:{**x,"video":{"key":"../secret"}},lambda x:{**x,"video":{"key":"not/owned.mp4"}},lambda x:{**x,"cover":{"key":"not/owned.png"}},lambda x:{**x,"batch_id":str(uuid4())},lambda x:{**x,"account_id":str(uuid4())}):
                # Random nonexistent account or batch IDs occur in error text
                # only through the stable original generic detail.
                pair(valid,None,alter=alter)
            for opts in ({"owner":"python"},{"license":"unknown"},{"status":"canceled"}):pair(valid,None,opts=opts)
            for meta in ({"title":"Test-é","desc":"原作者：É"},{"title":"Test","tags":["中文"]}):
                t=h.task();body=setup(t,meta);before=h.state(t)
                assert request(body,"c")[0]==501 and h.state(t)==before
            # Same actual typed account/platform with a historical receipt.
            def history(t,body,state,bound):
                old=bat.batch(t,[bat.target("douyin",D)]) if bound else None
                j=str(uuid4());bid=f.literal(old) if old else "NULL"
                f.sql(f"INSERT INTO publish_jobs(id,task_id,batch_id,platform,account_id,state,meta_json,response_json) VALUES('{j}','{t}',{bid},'douyin','{D}','{state}','{{}}','{{}}')")
                return j
            for state,bound in (("published",True),("unknown",False),("submitting",False)):
                rt=h.task();ct=h.task();rb=setup(rt,valid,True);cb=setup(ct,valid,True)
                history(rt,rb,state,bound);history(ct,cb,state,bound)
                assert request(rb,"r")[0]==request(cb,"c")[0]==200
                assert h.normalize(h.state(rt),rt)==h.normalize(h.state(ct),ct)
            t=h.task();body=setup(t,valid,True)
            with ThreadPoolExecutor(max_workers=6) as ex:results=list(ex.map(lambda x:request(body,x),"rcrcrc"))
            assert all(r==results[0] and r[0]==200 for r in results),results
            snap=h.state(t);assert len(snap["jobs"])==len(snap["events"])==len(snap["ops"])==1
            f.sql("CREATE FUNCTION fixture_douyin_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RAISE EXCEPTION 'fixture rollback'; END;$$")
            for table,deferred in (("outbox_events",False),("operation_inbox",True)):
                timing="CONSTRAINT TRIGGER fixture_douyin_fail AFTER INSERT" if deferred else "TRIGGER fixture_douyin_fail BEFORE INSERT"
                clause=" DEFERRABLE INITIALLY DEFERRED" if deferred else ""
                f.sql(f"CREATE {timing} ON {table}{clause} FOR EACH ROW EXECUTE FUNCTION fixture_douyin_fail()")
                try:
                    for engine in ("r","c"):
                        t=h.task();body=setup(t,valid);snap=h.state(t)
                        assert request(body,engine)==(500,{"detail":"internal server error"}) and h.state(t)==snap
                finally:f.sql(f"DROP TRIGGER fixture_douyin_fail ON {table}")
            f.sql("DROP FUNCTION fixture_douyin_fail()")
            print("PASS canonical Douyin typed native normalization, full rows, existing batch/history, unsupported Unicode holds, concurrency and rollback",flush=True)
        finally:
            if rust:h.stop(rust);h.trace(rust[3],root,h.RUST)
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
