#!/usr/bin/env python3
"""Deterministic blocked/disabled/config-missing review only; private PG, no model/network."""
import argparse,json,pathlib,tempfile,subprocess,time
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from uuid import uuid4
from datetime import datetime,timezone
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,js
from manual_publish_admission_differential import start_trace,stop_trace,assert_trace

def call(port,t,payload,auth=True,mime="application/json",raw=False,method="POST"):
    h={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    if mime:h["Content-Type"]=mime
    path=f"/api/v1/tasks/{t}/"+("actions/publish_review" if method=="POST" else "publish_review")
    try:r=urlopen(Request(f"http://127.0.0.1:{port}"+path,headers=h,data=(payload if raw else json.dumps(payload).encode()) if method=="POST" else None,method=method),timeout=12)
    except HTTPError as e:r=e
    with r:
        content=r.read()
        try:v=json.loads(content)
        except ValueError:v=content.decode("utf8","replace")
        return r.status,v,r.headers.get("Content-Type")
def snapshot(t):
    return json.loads(f.sql(f"""SELECT jsonb_build_object('task',(SELECT to_jsonb(t) FROM tasks t WHERE id='{t}'),
     'pub',(SELECT count(*) FROM publish_jobs WHERE task_id='{t}'),'ops',(SELECT count(*) FROM operation_inbox WHERE task_id='{t}'),
     'usage',(SELECT count(*) FROM ai_usage_events WHERE task_id='{t}'))"""))
def normalized(x):
    if x[0]!=200:return x
    v=dict(x[1])
    if v.get("checked_at") is not None:
        dt=datetime.fromisoformat(v["checked_at"]);assert dt.tzinfo is not None and abs((datetime.now(timezone.utc)-dt).total_seconds())<120
        v["checked_at"]="time"
    return x[0],v,x[2]

def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.add_argument("--baseline",action="store_true");a=parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-review-run-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root);rust=start_trace(root,db);c=f.start(f.C,root,db)
            def task(owner="rust",subtitle=None):
                t=str(uuid4())
                f.sql(f"INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES('{t}','local','own','ready_for_review','{owner}')")
                if subtitle is not None:
                    k=f"v2/sub/{t}/fixture.srt";p=root/k;p.parent.mkdir(parents=True,exist_ok=True);p.write_bytes(subtitle)
                    f.sql(f"INSERT INTO assets(id,task_id,kind,storage_key) VALUES('{uuid4()}','{t}','subtitle_srt','{k}')")
                return t
            def rules(enabled=True,words=()):
                f.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES('publish.review.settings',{js({'enabled':enabled,'blocked_words':list(words),'ai_rules':''})},1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1")
            meta={"title":"Example BAD","desc":"fixture","typeid":180,"tags":["fixture"],"copyright":1}
            n=0
            def pair(name,t,body,**kw):
                nonlocal n
                n+=1;b=snapshot(t) if len(t)==36 else None
                x=call(rust[2],t,body,**kw);mid=snapshot(t) if b else None
                y=call(c[2],t,body,**kw);z=snapshot(t) if b else None
                if a.baseline:print("BASELINE",name,x,y[0],flush=True)
                else:
                    assert (x[0],x[2])==(y[0],y[2]) if name=="bad syntax" else normalized(x)==normalized(y),(name,x,y)
                    if x[0]==200 and x[1]["checked"]:
                        assert mid["task"]["publish_review_approved"] is False and z["task"]["publish_review_approved"] is False
                        assert mid["task"]["publish_review_fingerprint"]==z["task"]["publish_review_fingerprint"]
                        assert z["task"]["publish_review_result"]==y[1]
                        assert b["pub"]==z["pub"] and b["ops"]==z["ops"] and b["usage"]==mid["usage"]==z["usage"]
                    elif b:assert b==z,(name,b,z)
                return x,y
            rules(words=["Bad","危险","ÉCOLE"])
            t=task();pair("blocked title",t,{"meta":meta});pair("recheck",t,{"meta":meta})
            t=task(subtitle="\ufeff1\n00:00:00,000 --> 00:00:01,000\n<b>危</b>{\\an8}险\\Nnext\n".encode())
            pair("blocked subtitle",t,{"meta":{**meta,"title":"Safe"}})
            t=task();pair("blocked unicode",t,{"meta":{**meta,"title":"école"}})
            t=task();pair("blocked desc",t,{"meta":{**meta,"title":"Safe","desc":"bad BAD"}})
            t=task();pair("invalid metadata",t,{"meta":{}});pair("missing metadata",t,{})
            pair("missing task",str(uuid4()),{"meta":meta})
            pair("bad path","bad",{"meta":meta});pair("unauth",t,{"meta":meta},auth=False)
            pair("bad syntax",t,b"{",raw=True);pair("wrong mime",t,{"meta":meta},mime=None)
            pair("owner",task(owner="python"),{"meta":meta})
            rules(False,["BAD"]);t=task(subtitle=b"1\n00:00:00,000 --> 00:00:01,000\nSome words")
            pair("disabled",t,{"meta":meta})
            if not a.baseline:
                rules(words=["Bad","危险","ÉCOLE"])
                t=task();body={"meta":meta};before=snapshot(t)
                y=call(c[2],t,body);assert y[0]==200,y
                after=snapshot(t);assert after["task"]["publish_review_approved"] is False and after["task"]["publish_review_result"]==y[1]
                x=call(rust[2],t,body);assert normalized(x)==normalized(y)
                oracle=snapshot(t);assert after["task"]["publish_review_fingerprint"]==oracle["task"]["publish_review_fingerprint"]
                for k in before["task"]:
                    if not k.startswith("publish_review_"):assert before["task"][k]==oracle["task"][k],k
                assert before["pub"]==oracle["pub"] and before["ops"]==oracle["ops"]
                # Force-review does not reuse a cached result; same fingerprint.
                with ThreadPoolExecutor(max_workers=2) as pool:
                    rows=list(pool.map(lambda port:call(port,t,body),(c[2],rust[2])))
                assert all(normalized(v)==normalized(y) for v in rows),rows
                assert snapshot(t)["task"]["publish_review_fingerprint"]==after["task"]["publish_review_fingerprint"]
                # Every paired local configuration error must fail before
                # provider transport, persisting the original safe denial
                # with exact fingerprint and no usage/publish/workflow effect.
                safe_body={"meta":{**meta,"title":"safe title"}}
                selected={"translate_model_provider_id":"fixture","translate_model_id":"fixture-model"}
                fixture_provider={"id":"fixture","base_url":"https://fixture.invalid/v1",
                                  "models":[{"id":"fixture-model"}]}
                def config(profile,providers):
                    f.sql("DELETE FROM app_settings WHERE key IN ('subtitle.auto_profile','subtitle.model_providers')")
                    if profile is not None:
                        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile',"+js(profile)+",1)")
                    if providers is not None:
                        f.sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.model_providers',"+js({"providers":providers})+",1)")
                def denial(name,profile,providers):
                    config(profile,providers)
                    prior_usage=f.sql("SELECT count(*) FROM ai_usage_events")
                    x,y=pair(name,t,safe_body)
                    assert x[0]==y[0]==200 and y[1]["review_mode"]=="config_missing" and y[1]["ok"] is False
                    assert y[1]["risk_tags"]==["review_unavailable"] and snapshot(t)["task"]["publish_review_result"]==y[1]
                    assert f.sql("SELECT count(*) FROM ai_usage_events")==prior_usage
                denial("missing model selection",None,None)
                denial("legacy global selection",{"translate_model_provider_id":"legacy","translate_model_id":"fixture-model"},None)
                denial("Index-Translate adapter",{"translate_model_provider_id":"index_translate","translate_model_id":"Index-Translate-35B-A3B"},None)
                denial("missing provider",selected,[{"id":"other"}])
                denial("missing model",selected,[{**fixture_provider,"models":[{"id":"other"}]}])
                denial("first duplicate provider missing model",selected,[{**fixture_provider,"models":[]},fixture_provider])
                denial("catalog provider cap",selected,[{"id":"other"}]*201)
                denial("missing provider base",selected,[{"id":"fixture","models":[{"id":"fixture-model"}]}])
                denial("nonstring provider base",selected,[{**fixture_provider,"base_url":1}])
                denial("unsupported exact API type",selected,[{**fixture_provider,"api_type":"OpenAI"}])
                denial("output equals context",selected,[{**fixture_provider,"models":[{"id":"fixture-model","context_window":8192,"max_output_tokens":"8192"}]}])
                denial("proven insufficient review context",selected,[{**fixture_provider,"models":[{"id":"fixture-model","context_window":4096}]}])
                denial("first duplicate model insufficient context",selected,[{**fixture_provider,"models":[{"id":"fixture-model","context_window":"2048"},{"id":"fixture-model","context_window":32768}]}])
                # A locally present usable selection or unqualified token
                # spelling remains held. Never invoke Rust provider for these.
                for candidate in (fixture_provider,
                     {**fixture_provider,"models":[{"id":"fixture-model","context_window":"0008192","max_output_tokens":"8192"}]}):
                    config(selected,[candidate])
                    before=snapshot(t);prior_usage=f.sql("SELECT count(*) FROM ai_usage_events")
                    held=call(c[2],t,safe_body)
                    assert held[0]==501 and snapshot(t)==before,held
                    assert f.sql("SELECT count(*) FROM ai_usage_events")==prior_usage
                config(None,None)
                # Fixed saved metadata is eagerly read, even explicit meta supplied.
                t=task();key=root/"meta"/t/"publish_meta.json";key.parent.mkdir(parents=True);key.write_text("{")
                pair("corrupt saved eager",t,{"meta":meta})
                key.write_text(json.dumps(meta))
                url=f"http://127.0.0.1:{rust[2]}/api/v1/tasks/{t}/publish_meta"
                with urlopen(Request(url,headers={"x-videoroll-v2-internal-token":f.TOKEN,"Content-Type":"application/json"},method="PUT",data=json.dumps(meta).encode()),timeout=12) as r:assert r.status==200
                pair("saved fallback",t,{})
                # Detached synthetic denied result is discoverable through GET.
                read=call(c[2],t,None,method="GET");assert read[0]==200 and read[1]["ok"] is False,read
                # Float / lexical -0 / out-of-range integer all held before
                # normalization or fingerprint persistence. No existing receipt
                # can be replaced or forged by a serialization alias.
                t=task();assert call(c[2],t,body)[0]==200
                prior=snapshot(t)
                for token in ("1.0","-0","1e-5","18446744073709551616","-9223372036854775809"):
                    raw=json.dumps({"meta":{**meta,"desc_v2":{"value":"TOKEN"}}}).replace('"TOKEN"',token).encode()
                    held=call(c[2],t,raw,raw=True);assert held[0]==501 and snapshot(t)==prior,(token,held)
                key=root/"meta"/t/"publish_meta.json";key.parent.mkdir(parents=True)
                for token in ("1.0","-0","1e-5","18446744073709551616","-9223372036854775809"):
                    key.write_text(json.dumps({**meta,"desc_v2":{"value":"TOKEN"}}).replace('"TOKEN"',token))
                    held=call(c[2],t,{});assert held[0]==501 and snapshot(t)==prior,(token,held)
                    held=call(c[2],t,body);assert held[0]==501 and snapshot(t)==prior,(token,held)
                key.unlink()
                # Exact integer extrema and strings resembling numeric tokens
                # remain usable and hash exactly like the original.
                pair("nested integer extrema",t,{"meta":{**meta,"desc_v2":{"a":18446744073709551615,"b":-9223372036854775808,"text":"-0 1.0 1e-5"}}})
                # A deterministic review write must roll back on immediate/deferred failures.
                for defer in (False,True):
                    t=task();before=snapshot(t)
                    f.sql("""CREATE FUNCTION review_fixture_fault() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN
                    IF NEW.publish_review_fingerprint IS DISTINCT FROM OLD.publish_review_fingerprint THEN
                    RAISE EXCEPTION 'fixture review rollback'; END IF; RETURN NEW; END$$""")
                    clause="CONSTRAINT TRIGGER review_fixture_fault AFTER UPDATE ON tasks DEFERRABLE INITIALLY DEFERRED" if defer else "TRIGGER review_fixture_fault BEFORE UPDATE ON tasks"
                    f.sql("CREATE "+clause+" FOR EACH ROW EXECUTE FUNCTION review_fixture_fault()")
                    try:
                        x,y=pair("injected rollback",t,body);assert x[0]==500 and snapshot(t)==before
                    finally:f.sql("DROP TRIGGER review_fixture_fault ON tasks;DROP FUNCTION review_fixture_fault()")
                    assert call(c[2],t,body)[0]==200
                # Rule edit holds the original advisory fence; a waiting C
                # force-review must use new rules and never resurrect old denial.
                t=task();assert call(c[2],t,body)[0]==200
                command=f"""SET application_name='review_fixture_rule_change';BEGIN;
                SELECT pg_advisory_xact_lock(hashtextextended('vr2.publish.review.settings',0));
                UPDATE app_settings SET value_json={js({"enabled":True,"blocked_words":["Other"],"ai_rules":""})},version=version+1 WHERE key='publish.review.settings';
                UPDATE tasks SET publish_review_fingerprint=NULL,publish_review_approved=NULL,publish_review_result=NULL,publish_review_checked_at=NULL WHERE publish_review_fingerprint IS NOT NULL;
                SELECT pg_sleep(2);COMMIT;"""
                proc=subprocess.Popen(["docker","exec",f.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",command],stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                try:
                    for _ in range(40):
                        if f.sql("SELECT count(*) FROM pg_stat_activity WHERE application_name='review_fixture_rule_change' AND wait_event='PgSleep'")=="1":break
                        time.sleep(.05)
                    else:raise AssertionError("rule lock unavailable")
                    with ThreadPoolExecutor(max_workers=1) as pool:
                        fut=pool.submit(call,c[2],t,body)
                        time.sleep(.15);start=time.monotonic()
                        with urlopen(f"http://127.0.0.1:{c[2]}/health",timeout=1.5) as r:assert r.status==200
                        assert time.monotonic()-start<1.5
                        held=fut.result();assert held[0]==200 and held[1]["review_mode"]=="config_missing" and held[1]["ok"] is False,held
                    assert snapshot(t)["task"]["publish_review_result"]["review_mode"]=="config_missing"
                finally:
                    assert proc.wait(timeout=10)==0
                rules(words=["Bad","危险","ÉCOLE"])
                # Held subtitle budget cannot mutate or approve.
                t=task(subtitle=b"a"*(2*1024*1024+2));before=snapshot(t)
                held=call(c[2],t,body);assert held[0]==501 and snapshot(t)==before,held
            print("PASS deterministic review cases",n,flush=True)
        finally:
            if c:f.stop(c)
            if rust:stop_trace(rust);assert_trace(rust[3])
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
