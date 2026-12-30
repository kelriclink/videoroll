#!/usr/bin/env python3
"""Read-only durable mixed receipt and explicit SAU preflight; no worker."""
import argparse,json,hashlib,pathlib,tempfile,subprocess
from concurrent.futures import ThreadPoolExecutor
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from uuid import uuid4
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,js
from manual_publish_admission_differential import start_trace,stop_trace,assert_trace
from manual_publish_guard_differential import call as manual_req

def req(port,t,body,auth=True,mime="application/json",raw=False):
    h={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    if mime:h["Content-Type"]=mime
    try:r=urlopen(Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/actions/publish_all",method="POST",headers=h,data=body if raw else json.dumps(body).encode()),timeout=15)
    except HTTPError as e:r=e
    with r:
        data=r.read()
        try:v=json.loads(data)
        except ValueError:v=data.decode("utf8","replace")
        return r.status,v,r.headers.get("Content-Type")

def fp(body):
    all_={"account_id":None,"platforms":None,"account_ids":{},"video_key":None,"video_parts":None,"cover_key":None,"typeid_mode":None,"meta":None,"platform_meta":{},"platform_options":{},"skip_review":False,"force_retry":False,"fresh_batch":False}
    all_.update(body)
    return hashlib.sha256(json.dumps(all_,ensure_ascii=False,sort_keys=True,separators=(",",":")).encode()).hexdigest()

def task(owner="rust",license="own",status="rendered"):
    t=str(uuid4());f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','{license}','{status}','{owner}')")
    return t

def snapshot(t):
    return f.sql(f"""SELECT jsonb_build_object('task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
    'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM publish_jobs j WHERE task_id='{t}'),
    'batches',(SELECT jsonb_agg(to_jsonb(b) ORDER BY id) FROM publish_batches b WHERE task_id='{t}'),
    'ops',(SELECT jsonb_agg(to_jsonb(o) ORDER BY id) FROM operation_inbox o WHERE task_id='{t}'),
    'flows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM vr2_workflows w WHERE task_id='{t}'),
    'usage',(SELECT jsonb_agg(to_jsonb(u) ORDER BY id) FROM ai_usage_events u WHERE task_id='{t}'))""")

def main():
    pa=argparse.ArgumentParser();pa.add_argument("--fixture-netns",action="store_true",required=True);pa.add_argument("--baseline",action="store_true");a=pa.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    orig=f.env_for;mode=False;f.env_for=lambda root,db:dict(orig(root,db),VIDEOROLL_V2_ENABLE_SAU_PUBLISH="true",VIDEOROLL_V2_SOCIAL_PUBLISHER_URL="http://127.0.0.1:9",VIDEOROLL_V2_SAU_STORAGE_ROOT=str(root),INTERNAL_API_SECRET="synthetic-fixture-secret-only",VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=str(mode).lower(),VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH=str(mode).lower(),VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH=str(mode).lower())
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-publish-all-read-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root);rust=start_trace(root,db);c=f.start(f.C,root,db);count=0
            def pair(name,t,body,**kw):
                nonlocal count
                count+=1;before=snapshot(t) if len(t)==36 else None
                x=req(rust[2],t,body,**kw);y=req(c[2],t,body,**kw)
                if a.baseline:print("BASELINE",name,x,y[0],flush=True)
                elif name.startswith("typed") or name=="syntax":assert (x[0],x[2])==(y[0],y[2]),(name,x,y)
                else:assert x==y,(name,x,y)
                if before:assert before==snapshot(t),name
                return x
            t=task();account=str(uuid4())
            social={"platforms":["douyin","kuaishou"],"account_id":account,"meta":{"title":"fixture"}}
            for name,body in (("missing",{}),("empty",{"platforms":[]}),("too many",{"platforms":["douyin"]*4}),("unsupported",{"platforms":["bad"]}),
                ("duplicate",{"platforms":["douyin","douyin"]}),("unused map",{"platforms":["douyin"],"account_ids":{"bad":account}}),
                ("skip",{**social,"skip_review":True}),("force",{**social,"force_retry":True}),("fresh",{**social,"fresh_batch":True}),
                ("parts",{**social,"video_parts":[]}),("mode",{**social,"typeid_mode":"meta"}),("mixed disabled",{**social,"platforms":["bilibili","douyin"]}),
                ("typed extra",{"platforms":[],"extra":1}),("typed null bool",{"skip_review":None}),("typed invalid account map",{"account_ids":{"d":12}}),
                ("SAU all disabled",social),("SAU missing account",{"platforms":["douyin"],"meta":{"title":"fixture"}}),
                ("SAU bad uuid",{**social,"account_id":"bad"}),("SAU missing meta",{"platforms":["douyin"],"account_id":account}),
                ("SAU empty meta",{**social,"meta":{}}),("SAU bad options",{**social,"platform_options":{"douyin":[]}})):
                pair(name,t,body)
            pair("unknown license",task(license="unknown"),social)
            pair("canceled",task(status="canceled"),social)
            pair("missing task",str(uuid4()),social);pair("python owner",task(owner="python"),social)
            pair("bad path","bad",social);pair("unauth",t,social,auth=False);pair("mime",t,social,mime=None);pair("syntax",t,b"{",raw=True)
            if not a.baseline:
                f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('publish.platforms',"+js({"douyin":True})+",1)")
                before=snapshot(t);held=req(c[2],t,{"platforms":["douyin"],"account_id":account,"meta":{"title":"eligible synthetic"}})
                assert held[0]==501 and before==snapshot(t),held
                f.sql("DELETE FROM app_settings WHERE key='publish.platforms'")
            f.stop(c);c=None;stop_trace(rust);assert_trace(rust[3]);rust=None
            mode=True;rust=start_trace(root,db);c=f.start(f.C,root,db)
            # All synthetic mixed records are created directly in original ledger.
            def fixture(body=None,task_id=None):
                t=task_id or str(uuid4());b,p1,p2=[str(uuid4()) for _ in range(3)]
                body=body or {"platforms":["bilibili","douyin"],"account_ids":{"douyin":account},"platform_meta":{"bilibili":{"title":"中文 demo"},"douyin":{"title":"other"}}}
                targets=[{"platform":"bilibili","account_id":None,"key":"bilibili:default"},{"platform":"douyin","account_id":account,"key":"douyin:"+account}]
                f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','own','publishing','rust');
                INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json) VALUES('{b}','{t}','active',{js(targets)},{js({'runtime':'rust-mixed-v1','fingerprint':fp(body),'platforms':body['platforms']})});
                INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,account_id,response_json) VALUES('{p1}','{t}','{b}','bilibili','submitting',NULL,'{{"native_bilibili":true}}'),('{p2}','{t}','{b}','douyin','submitting','{account}','{{"synthetic":true}}');""")
                return t,b,p1,p2,body,targets
            # Existing one-target social intent: original task action maps
            # canonical account UUID + explicit metadata/options into the
            # same batch fingerprint and returns the actual job + batch ID.
            # No storage, network, account lookup, or model may be reached.
            mt,mb,mj=[str(uuid4()) for _ in range(3)]
            manual={"platform":"douyin","account_id":account.upper(),"meta":{"title":"fixture 中文"}}
            projected={"platforms":["douyin"],"account_ids":{"douyin":account},
                       "platform_meta":{"douyin":manual["meta"]},"platform_options":{"douyin":{}}}
            target=[{"platform":"douyin","account_id":account,"key":"douyin:"+account}]
            f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
                VALUES('{mt}','local','unknown','canceled','rust');
                INSERT INTO publish_batches(id,task_id,state,expected_targets,request_json)
                VALUES('{mb}','{mt}','active',{js(target)},{js({'runtime':'rust-mixed-v1','fingerprint':fp(projected)})});
                INSERT INTO publish_jobs(id,task_id,batch_id,platform,state,account_id,response_json)
                VALUES('{mj}','{mt}','{mb}','douyin','submitting','{account}','{{"synthetic":true}}');""")
            for state in ("submitting","unknown","published"):
                f.sql(f"UPDATE publish_jobs SET state='{state}',external_id="+("'fixture-receipt'" if state=="published" else "NULL")+f" WHERE id='{mj}'")
                before=snapshot(mt);x=manual_req(rust[2],mt,manual);y=manual_req(c[2],mt,manual)
                if not a.baseline:assert x==y and x[0]==200 and x[1]["job_id"]==mj and x[1]["batch_id"]==mb and x[1]["state"]==state,(x,y)
                assert before==snapshot(mt)
                count+=1
            # The same actual durable receipt can be recovered after media
            # retention and task cancellation, using equivalent account UUID
            # spellings, missing vs null options, and typed sequence defaults.
            pos=[manual["platform"],manual["meta"],account.replace("-",""),None,None,None,None,None,False,False]
            if not a.baseline:
                before=snapshot(mt)
                for index,body0 in enumerate(({**manual,"account_id":account.replace("-",""),"platform_options":None},
                                              *[pos[:n] for n in range(7,11)])):
                    rx=manual_req(rust[2],mt,body0);cy=manual_req(c[2],mt,body0)
                    assert rx==cy and cy[0]==200 and cy[1]["job_id"]==mj and cy[1]["account_id"]==account,(index,rx,cy)
                    count+=1
                for short in range(7):
                    rx=manual_req(rust[2],mt,pos[:short]);cy=manual_req(c[2],mt,pos[:short])
                    assert rx[0]==cy[0]==422,(short,rx,cy)
                    count+=1
                rx=manual_req(rust[2],mt,[*pos,0]);cy=manual_req(c[2],mt,[*pos,0])
                assert rx[0]==cy[0]==400,(rx,cy)
                assert snapshot(mt)==before
                with ThreadPoolExecutor(max_workers=4) as pool:
                    replies=list(pool.map(lambda i:manual_req(c[2] if i<2 else rust[2],mt,manual),range(4)))
                assert all(row==replies[0] and row[0]==200 for row in replies) and snapshot(mt)==before
            before=snapshot(mt)
            changed={**manual,"meta":{"title":"changed"}}
            x=manual_req(rust[2],mt,changed);y=manual_req(c[2],mt,changed)
            if not a.baseline:
                assert x==y and x[0]==409,(x,y)
                fresh=task();before_fresh=snapshot(fresh)
                held=manual_req(c[2],fresh,manual);assert held[0]==501 and before_fresh==snapshot(fresh),held
            assert before==snapshot(mt);count+=1
            if not a.baseline:
                # Corrupt a separately owned batch/target ledger consistently
                # but leave the fingerprint of a different account request.
                # Private C refuses to expose the mismatched account receipt.
                other_account=str(uuid4())
                changed_target=[{"platform":"douyin","account_id":other_account,"key":"douyin:"+other_account}]
                f.sql(f"UPDATE publish_batches SET expected_targets={js(changed_target)} WHERE id='{mb}';"
                      f"UPDATE publish_jobs SET account_id='{other_account}' WHERE id='{mj}'")
                before=snapshot(mt);held=manual_req(c[2],mt,manual)
                assert held[0]==409 and snapshot(mt)==before,held
                f.sql(f"UPDATE publish_batches SET expected_targets={js(target)} WHERE id='{mb}';"
                      f"UPDATE publish_jobs SET account_id='{account}' WHERE id='{mj}'")
                before=snapshot(mt)
                assert manual_req(c[2],mt,manual)[0]==200 and snapshot(mt)==before
                # A legacy task without the rust owner cannot replay.
                f.sql(f"UPDATE tasks SET runtime_owner='python' WHERE id='{mt}'")
                before=snapshot(mt);rx=manual_req(rust[2],mt,manual);cy=manual_req(c[2],mt,manual)
                assert rx==cy and rx[0]==404 and snapshot(mt)==before,(rx,cy)
                f.sql(f"UPDATE tasks SET runtime_owner='rust' WHERE id='{mt}'")
            # Actual already-durable mixed P1/P2 + social batch replay:
            # inputs (including parts and partition selection) belong to
            # the exact fingerprint even after all media has been retired.
            pt=str(uuid4())
            primary=f"v2/render/{pt}/p1.mp4";secondary=f"v2/dubbing/{pt}/p2.mp4"
            p2body={"platforms":["bilibili","douyin"],"account_ids":{"douyin":account},
                "video_key":primary,"typeid_mode":"meta",
                "video_parts":[{"video":{"type":"storage","key":primary},"title":"P1"},
                               {"video":{"type":"storage","key":secondary},"title":"P2"}],
                "platform_meta":{"bilibili":{"title":"fixture P1/P2","desc":"","typeid":180,"tags":["fixture"],"copyright":1},
                                 "douyin":{"title":"fixture social"}}}
            tt,bb,pp,sp,bd,_=fixture(p2body,task_id=pt)
            x=pair("mixed P1/P2 durable receipt",tt,bd)
            assert x[0]==200 and x[1]["results"]["bilibili"]["job_id"]==pp and x[1]["results"]["douyin"]["job_id"]==sp
            changed_parts=[dict(bd["video_parts"][0]),{"video":{"type":"storage","key":secondary+".changed"},"title":"P2"}]
            assert pair("mixed P2 changed fingerprint",tt,{**bd,"video_parts":changed_parts})[0]==409
            t,b,p1,p2,body,targets=fixture();pair("mixed queued replay",t,body)
            # Rust serde sequence requires 8 explicit positions; defaulted
            # platform_meta/options and booleans may be omitted at the tail.
            positional=[body.get("account_id"),body["platforms"],body["account_ids"],
                body.get("video_key"),body.get("video_parts"),body.get("cover_key"),
                body.get("typeid_mode"),body.get("meta"),body["platform_meta"],{},False,False,False]
            for n in range(9,14):
                x=pair("mixed positional "+str(n),t,positional[:n])
                assert x[0]==200
            x=pair("mixed positional changed fingerprint",t,[*positional[:5],"different",*positional[6:]])
            assert x[0]==409
            minimal={"platforms":["bilibili","douyin"],"account_ids":{"douyin":account}}
            tt,bb,_,_,bd,_=fixture(minimal)
            empty=[None,bd["platforms"],bd["account_ids"],None,None,None,None,None]
            x=pair("mixed positional all trailing defaults",tt,empty)
            assert x[0]==200
            for n in range(8):
                x=pair("typed positional short "+str(n),t,positional[:n])
                assert x[0]==422
            for index,bad in ((1,{}),(2,None),(4,True),(8,None),(9,[]),(10,None),(12,0)):
                invalid=positional.copy();invalid[index]=bad
                x=pair("typed positional invalid "+str(index),t,invalid)
                assert x[0]==422
            x=pair("typed positional extra",t,[*positional,0])
            assert x[0]==400
            # Whole request Value decode precedes even fingerprint mismatch.
            for name,opaque in (("invalid numeric","1e309"),("invalid deep","["*127+"0"+"]"*127)):
                tt,bb,_,_,bd,_=fixture()
                f.sql(f"UPDATE publish_batches SET request_json=jsonb_set(request_json,'{{opaque}}',{f.literal(opaque)}::jsonb) WHERE id='{bb}'")
                for request in (bd,{**bd,"cover_key":"different"}):
                    x=pair("mixed opaque request "+name,tt,request)
                    assert x[0]==500,x
            tt,bb,_,_,bd,_=fixture()
            f.sql(f"UPDATE publish_batches SET request_json=request_json||'{{\"opaque\":{{\"finite\":1.25,\"nested\":[null,true,18446744073709551615]}}}}'::jsonb WHERE id='{bb}'")
            x=pair("mixed valid opaque request",tt,bd)
            assert x[0]==200
            if not a.baseline:
                for sql_expr in ("'1.5e308'::jsonb","to_jsonb(repeat('x',2100000))"):
                    tt,bb,_,_,bd,_=fixture()
                    f.sql(f"UPDATE publish_batches SET request_json=jsonb_set(request_json,'{{opaque}}',{sql_expr}) WHERE id='{bb}'")
                    before=snapshot(tt)
                    original=req(rust[2],tt,bd);held=req(c[2],tt,bd)
                    assert original[0]==200 and held[0]==501 and before==snapshot(tt),(original,held)
            for state,external in (("published","rid"),("submitted",""),("failed",None),("unknown",None)):
                f.sql(f"UPDATE publish_jobs SET state='{state}',external_id="+(f.literal(external) if external is not None else "NULL")+f" WHERE id='{p1}'")
                pair("mixed "+state,t,body)
            f.sql(f"UPDATE publish_jobs SET state='published',external_url='https://fixture.invalid/receipt' WHERE id IN ('{p1}','{p2}')")
            pair("mixed both confirmed",t,body)
            pair("mixed changed fingerprint",t,{**body,"cover_key":"changed"})
            tt,bb,_,_,bd,_=fixture();f.sql(f"UPDATE publish_batches SET request_json=jsonb_set(request_json,'{{fingerprint}}','123'::jsonb) WHERE id='{bb}'")
            pair("mixed non-string fingerprint",tt,bd)
            pair("mixed one bili",t,{"platforms":["bilibili"]})
            pair("mixed duplicate",t,{"platforms":["bilibili","bilibili"]})
            pair("mixed wrong option",t,{**body,"account_ids":{"bad":account}})
            pair("mixed skip",t,{**body,"skip_review":True})
            pair("mixed absent list",t,{})
            for name,replacement in (("invalid platform",[{"platform":"bad"}]),("incorrect key",[{"platform":"bilibili","key":"bad"}]),
                ("duplicate targets",targets+targets),("empty targets",[]),("bad targets",{}),("missing target",targets+[{"platform":"kuaishou"}])):
                a0=fixture();tt,bb,_,_,bd,_=a0;f.sql(f"UPDATE publish_batches SET expected_targets={js(replacement)} WHERE id='{bb}'")
                pair(name,tt,bd)
            tt,bb,pp,_,bd,_=fixture();f.sql(f"UPDATE publish_jobs SET account_id='{account}' WHERE id='{pp}'");pair("identity mismatch",tt,bd)
            nested={**body,"platform_options":{"douyin":{"nested":{"中文":"值","integer":18446744073709551615,"array":[None,True,-9223372036854775808]}}}}
            tt,bb,_,_,bd,_=fixture(nested)
            pair("nested fingerprint",tt,bd)
            # serde Value map duplicate key accepts final value; request top-level typed duplicates still denied.
            raw=json.dumps(nested,ensure_ascii=False).replace('"integer": 18446744073709551615','"integer": 7, "integer": 18446744073709551615').encode()
            pair("nested duplicate last",tt,raw,raw=True)
            if not a.baseline:
                for token in ("0.0","-0","1e3","18446744073709551616"):
                    raw=json.dumps(nested,ensure_ascii=False).replace("18446744073709551615",token).encode()
                    assert pair("mixed numeric mismatch",tt,raw,raw=True)[0]==409
                for token,number in (("-0",-0.0),("1e3",1000.0),("0.125",0.125)):
                    numeric={**body,"platform_options":{"douyin":{"x":number}}}
                    numeric_task,*_=fixture(numeric)
                    raw=json.dumps(numeric).replace('"x": '+str(number),'"x": '+token).encode()
                    assert pair("mixed numeric replay",numeric_task,raw,raw=True)[0]==200
                # The stored response is decoded as a Rust Value on replay.
                for value in ("1.25","18446744073709551616","0.000001","-0.125"):
                    tt,bb,pj,_,bd,_=fixture()
                    f.sql(f"UPDATE publish_jobs SET response_json=jsonb_set(response_json,'{{numeric}}',{f.literal(value)}::jsonb) WHERE id='{pj}'")
                    result=pair("mixed numeric response",tt,bd)
                    assert result[0]==200 and result[1]["results"]["bilibili"]["response"]["numeric"]==float(value)
                # Oversized response never copied; preserve original receipt.
                tt,bb,pj,_,bd,_=fixture()
                f.sql(f"UPDATE publish_jobs SET response_json=jsonb_build_object('fixture',repeat('x',2100000)) WHERE id='{pj}'")
                prior=snapshot(tt);held=req(c[2],tt,bd)
                assert held[0]==501 and snapshot(tt)==prior,held
                before=snapshot(t)
                with ThreadPoolExecutor(max_workers=4) as pool:
                    rs=list(pool.map(lambda i:req(c[2] if i<2 else rust[2],t,body),range(4)))
                assert all(x==rs[0] and x[0]==200 for x in rs),rs
                assert before==snapshot(t)
                fresh=task();before=snapshot(fresh);x=req(c[2],fresh,body)
                assert x[0]==501 and before==snapshot(fresh),x
            print("PASS publish_all cases",count,flush=True)
        finally:
            if c:f.stop(c)
            if rust:stop_trace(rust);assert_trace(rust[3])
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
