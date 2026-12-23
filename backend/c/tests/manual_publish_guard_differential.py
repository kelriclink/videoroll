#!/usr/bin/env python3
"""Manual publish pre-credential admission; disposable PG, no worker/platform/model."""
import argparse
import json
import pathlib
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request,urlopen
from uuid import uuid4
from concurrent.futures import ThreadPoolExecutor
import time
import source_recovery_differential as f

META={"title":"Fixture licensed video","typeid":171,"tags":["fixture"],"desc":"Synthetic metadata"}
def call(port,task,body,auth=True,mime="application/json",raw=False):
    headers={}
    if auth:headers["x-videoroll-v2-internal-token"]=f.TOKEN
    if mime:headers["Content-Type"]=mime
    data=body if raw else json.dumps(body).encode()
    try:r=urlopen(Request(f"http://127.0.0.1:{port}/api/v1/tasks/{task}/actions/publish",data=data,headers=headers,method="POST"),timeout=10)
    except HTTPError as e:r=e
    with r:
        content=r.read()
        try:value=json.loads(content)
        except ValueError:value=content.decode("utf-8","replace")
        return r.status,value,r.headers.get("Content-Type")
def snapshot():
    return f.sql("SELECT jsonb_build_object('tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),'flows',(SELECT jsonb_agg(to_jsonb(w) ORDER BY id) FROM vr2_workflows w),'jobs',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM operation_inbox j),'publish',(SELECT jsonb_agg(to_jsonb(p) ORDER BY id) FROM publish_jobs p),'batches',(SELECT jsonb_agg(to_jsonb(b) ORDER BY id) FROM publish_batches b),'review',(SELECT jsonb_agg(to_jsonb(r) ORDER BY task_id) FROM vr2_publish_reviews r),'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a),'accounts',(SELECT jsonb_agg(jsonb_build_object('id',id,'platform',platform,'is_active',is_active,'credential_bytes',octet_length(secrets_encrypted)) ORDER BY id) FROM accounts),'settings',(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s))")
def main():
    parser=argparse.ArgumentParser();parser.add_argument("--baseline",action="store_true");args=parser.parse_args()
    instances=[];orig=f.env_for;gate="false"
    f.env_for=lambda root,db:dict(orig(root,db),VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=gate,VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH="false",VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="false")
    try:
        db=f.initialize()
        task,legacy,unknown,canceled,adopted,missing,saved=[str(uuid4()) for _ in range(7)]
        for t,owner,license,status in ((task,"rust","authorized","rendered"),(legacy,"python","own","created"),(unknown,"rust","unknown","rendered"),(canceled,"rust","own","canceled"),(adopted,"python","own","created"),(saved,"rust","own","rendered")):
            f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','{license}','{status}','{owner}')")
        f.sql(f"INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES('{uuid4()}','{adopted}',1,'failed','publish')")
        accounts=[str(uuid4()) for _ in range(4)]
        for aid,platform,active,encoded in zip(accounts,("bilibili","douyin","bilibili","bilibili"),(False,True,True,True),("","","","x"*16385)):
            f.sql(f"INSERT INTO accounts(id,platform,name,is_active,secrets_encrypted) VALUES('{aid}','{platform}','fixture-{aid}',{str(active).lower()},{f.literal(encoded)})")
        f.sql("UPDATE tasks SET publish_meta_json="+f.literal(json.dumps({"title":"Original draft"}))+"::jsonb WHERE id="+f.literal(saved))
        with tempfile.TemporaryDirectory(prefix="vr-manual-publish-") as tmp:
            root=pathlib.Path(tmp)
            for gate in ("false","true"):
                for binary in (f.RUST,f.C):
                    home=root/(gate+"-"+binary.name);home.mkdir()
                    instances.append(f.start(binary,home,db))
            before=snapshot()
            cases=[("missing",missing,{}),("legacy",legacy,{}),("adopted",adopted,{}),("default",task,{}),
                  ("bypass",task,{"skip_review":True}),("force",task,{"force_retry":True}),
                  ("bad options",task,{"platform_options":[]}),("wrong scoped",task,{"platform_options":{"douyin":{}}}),
                  ("nested bad",task,{"platform_options":{"bilibili":None}}),("unknown option",task,{"platform_options":{"bilibili":{"extra":1}}}),
                  ("bad mode type",task,{"platform_options":{"bilibili":{"typeid_mode":4}}}),
                  ("mode value deferred",task,{"typeid_mode":"unknown"}),("scope mode deferred",task,{"platform_options":{"bilibili":{"typeid_mode":"unknown"}}}),
                  ("unknown fields ignored",task,{"unknown":True}),("SAU null account",task,{"platform":"douyin"}),
                  ("SAU unsupported",task,{"platform":"unknown","account_id":"bad"}),("SAU invalid UUID",task,{"platform":"douyin","account_id":"bad"}),
                  ("SAU bypass",task,{"platform":"douyin","account_id":accounts[0],"video_parts":[]}),
                  ("SAU metadata missing",task,{"platform":"douyin","account_id":accounts[0]}),
                  ("SAU bad meta",task,{"platform":"douyin","account_id":accounts[0],"meta":{}}),
                  ("SAU bad options",task,{"platform":"douyin","account_id":accounts[0],"meta":{"title":"fixture"},"platform_options":[]}),
                  ("SAU disabled",task,{"platform":"douyin","account_id":accounts[0],"meta":{"title":"fixture"}}),
                  ("SAU license",unknown,{"platform":"douyin","account_id":accounts[0],"meta":{"title":"fixture"}}),
                  ("SAU canceled",canceled,{"platform":"douyin","account_id":accounts[0],"meta":{"title":"fixture"}})]
            def pair(name,t,b,enabled=False,**kw):
                a,c=[call(instances[i][2],t,b,**kw) for i in ((2,3) if enabled else (0,1))]
                if args.baseline:
                    print("BASELINE",name,a,c[0],flush=True)
                    if a[0] in (400,409,502) and name not in ("bad path",):assert c[0]==501,(name,c)
                elif name.startswith("typed"):
                    assert a[0]==c[0] and a[2]==c[2],(name,a,c)
                else:assert a==c,(name,a,c)
                return a
            for name,t,b in cases:pair(name,t,b)
            for body in (b'{"platform_options":{"bilibili":null,"bilibili":{"typeid_mode":"meta"}}}',
                         b'{"platform_options":{"bilibili":{"typeid_mode":null,"typeid_mode":"meta"}}}',
                         b'{"platform_options":{"bilibili":{"typeid_mode":"meta","typeid_mode":null}}}'):
                pair("nested Value duplicate last",task,body,raw=True)
            for form in (task.upper(),task.replace("-",""),"%7B"+task+"%7D","urn:uuid:"+task):
                pair("UUID form",form,{})
            for name,b in (("typed null platform",{"platform":None}),("typed null bool",{"skip_review":None}),
                           ("typed bad account",{"account_id":1}),("typed bad parts",{"video_parts":{}}),
                           ("typed array",[]),("typed full array",["bilibili",None,None,None,None,None,None,None,False,False])):
                pair(name,task,b)
            pair("typed duplicate",task,b'{"platform":"bilibili","platform":"douyin"}',raw=True)
            pair("bad path","bad",{})
            pair("missing MIME",task,{},mime=None)
            pair("missing auth",task,{},auth=False)
            f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('publish.platforms','{\"bilibili\":false}',1)")
            pair("platform disabled",task,{})
            f.sql("UPDATE app_settings SET value_json='{\"bilibili\":true}' WHERE key='publish.platforms'")
            native_cases=[("meta missing",task,{}),("meta invalid",task,{"meta":{}}),
                          ("draft differs",saved,{"meta":META}),("no final asset",task,{"meta":META}),
                          ("bad account UUID",task,{"meta":META,"video_key":"v2/fixture.mp4","account_id":"bad"}),
                          ("bad mode",task,{"meta":META,"video_key":"v2/fixture.mp4","typeid_mode":"unknown"}),
                          ("bad primary path",task,{"meta":META,"video_key":"../bad"}),
                          ("bad parts",task,{"meta":META,"video_key":"v2/fixture.mp4","video_parts":[{}]}),
                          ("one part",task,{"meta":META,"video_key":"v2/fixture.mp4","video_parts":[{"video":{"key":"v2/fixture.mp4"},"title":"P1"}]}),
                          ("wrong P1",task,{"meta":META,"video_key":"v2/fixture.mp4","video_parts":[{"video":{"key":"v2/other.mp4"},"title":"P1"},{"video":{"key":"v2/p2.mp4"},"title":"P2"}]}),
                          ("missing explicit account",task,{"meta":META,"video_key":"v2/fixture.mp4","account_id":missing})]
            for index,account in enumerate(accounts):
                native_cases.append(("account fence "+str(index),task,{"meta":META,"video_key":"v2/fixture.mp4","account_id":account}))
            for name,t,b in native_cases:pair(name,t,b,True)
            f.sql("DELETE FROM app_settings WHERE key='publish.platforms'")
            assert before==snapshot()
            if not args.baseline:
                # Only isolated synthetic file path; no actual media, model,
                # credential decode or publication call.
                for binary in (f.RUST,f.C):
                    path=root/("true-"+binary.name)/"meta"/task/"publish_meta.json"
                    path.parent.mkdir(parents=True,exist_ok=True);path.write_text("{")
                try:pair("corrupt draft precedes provided",task,{"meta":META},True)
                finally:
                    for binary in (f.RUST,f.C):(root/("true-"+binary.name)/"meta"/task/"publish_meta.json").unlink()
                old,new=[str(uuid4()) for _ in range(2)]
                f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key,created_at) VALUES('{old}','{task}','video_final','v2/old.mp4','2026-01-01Z'),('{new}','{task}','video_final','v2/new.mp4','2026-01-02Z')")
                try:
                    p={"meta":META,"account_id":missing,"video_parts":[{"video":{"key":"v2/new.mp4"},"title":"P1"},{"video":{"key":"v2/p2.mp4"},"title":"P2"}]}
                    pair("latest asset",task,p,True)
                    p["video_parts"][0]["video"]["key"]="v2/old.mp4";pair("older asset rejected",task,p,True)
                finally:f.sql(f"DELETE FROM assets WHERE id IN ('{old}','{new}')")
                # Eligible-looking account reaches explicit held boundary
                # with synthetic invalid nonempty material; never invoke Rust
                # credential decoder or actual publication on this case.
                eligible=str(uuid4())
                f.sql(f"INSERT INTO accounts(id,platform,name,is_active,secrets_encrypted) VALUES('{eligible}','bilibili','fixture-boundary',true,'synthetic-not-a-credential')")
                try:
                    for selected in (None,eligible):
                        p={"meta":META,"video_key":"v2/fixture.mp4","account_id":selected}
                        assert call(instances[3][2],task,p)==(501,{"detail":"native publication admission is not migrated"},"application/json")
                finally:f.sql(f"DELETE FROM accounts WHERE id='{eligible}'")
                lock=subprocess.Popen(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1",
                    "-c","BEGIN; LOCK TABLE tasks IN ACCESS EXCLUSIVE MODE; SELECT pg_sleep(5); COMMIT;"],stdout=subprocess.PIPE,stderr=subprocess.PIPE)
                try:
                    for _ in range(50):
                        attempt=subprocess.run(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
                            "BEGIN; LOCK TABLE tasks IN ACCESS SHARE MODE NOWAIT; ROLLBACK;"],capture_output=True)
                        if attempt.returncode:break
                        time.sleep(.03)
                    else:raise AssertionError("fixture lock not acquired")
                    start=time.monotonic()
                    with ThreadPoolExecutor(1) as executor:
                        pending=executor.submit(call,instances[1][2],task,{})
                        time.sleep(.15)
                        with urlopen(f"http://127.0.0.1:{instances[1][2]}/health",timeout=2) as health:assert health.status==200
                        assert pending.result(timeout=6)==(500,{"detail":"internal server error"},"application/json")
                    assert time.monotonic()-start<5
                finally:lock.communicate(timeout=8)
                pair("after lock",task,{})
                assert before==snapshot()
                print("PASS isolated partial boundary/metadata and asset precedence, lock timeout+health+recovery")
            print("PASS manual publish deterministic pre-credential guards, no durable state changes")
    finally:
        for x in reversed(instances):f.stop(x)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
