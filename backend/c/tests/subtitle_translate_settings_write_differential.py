#!/usr/bin/env python3
"""Actual Rust/C translation settings PUT on isolated disposable PG18.
Only synthetic credentials; never model/network calls, no live settings.
"""
import json,subprocess,tempfile,pathlib,time,socket,http.client
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write
P="/subtitle/translate/settings"
SECRET="synthetic-embedding-credential-only"
STAMP="2026-01-01T00:00:00Z"
BASE={"default_provider":"openai","preserve":{"x":1},"rag_embedding_openai":{"api_key_enc":"old-test-secret","base_url":"https://old.invalid/v1","unknown":5},
      "openai_api_key_enc":"retired-test","openai":{"api_key_enc":"retired-test"},"cerebras_reasoning_effort":"retired",
      "index_domain":"old","default_auto_shrink":True,"rag_top_k":12}
PROFILE={"translate_model_provider_id":"provider","translate_model_id":"model"}
PROVIDER={"id":"provider","api_type":"openai","base_url":"https://example.invalid/v1","api_key_enc":"dbplain:v1:synthetic-model",
          "models":[{"id":"model","temperature":.2,"enable_thinking":False,"context_window":32768,"max_output_tokens":1024}]}
def seed(v=BASE,profile=PROFILE,catalog=None):
    if catalog is None:catalog={"providers":[PROVIDER]}
    fixture.sql("DELETE FROM app_settings WHERE key IN ('subtitle.translate','subtitle.auto_profile','subtitle.model_providers')")
    for k,item in (("subtitle.translate",v),("subtitle.auto_profile",profile),("subtitle.model_providers",catalog)):
        if item is None:continue
        raw=json.dumps(item,ensure_ascii=False).replace("'","''")
        fixture.sql(f"INSERT INTO app_settings(key,value_json,version,updated_at) VALUES('{k}','{raw}'::jsonb,9,'{STAMP}')")
def snapshot():
    raw=fixture.sql("SELECT jsonb_build_object('v',value_json,'version',version,'unchanged',updated_at='2026-01-01Z')::text FROM app_settings WHERE key='subtitle.translate'")
    return json.loads(raw) if raw else None
def call(port,prefix,headers,payload,media="application/json"):
    return write.call(port,prefix+P,"PUT",payload,headers,media)
def lock_health(port,prefix,headers):
    seed();before=snapshot()
    holder=subprocess.Popen(["docker","exec",fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
        "BEGIN; SELECT value_json IS NOT NULL FROM app_settings WHERE key='subtitle.translate' FOR UPDATE; SELECT pg_sleep(3); ROLLBACK;"],
        stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        for _ in range(30):
            if fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%subtitle.translate%')")=="t":break
            time.sleep(.05)
        else:raise AssertionError("fixture lock not held")
        with ThreadPoolExecutor(max_workers=2) as pool:
            start=time.monotonic()
            response=pool.submit(call,port,prefix,headers,{"index_domain":"must not write while locked"})
            time.sleep(.05)
            health_start=time.monotonic()
            health=read.call(port,"/health",headers)
            health_elapsed=time.monotonic()-health_start
            result=response.result(timeout=4)
            elapsed=time.monotonic()-start
        assert result[0]==500 and health[0]==200,(result,health)
        assert elapsed<1.5 and health_elapsed<0.18,(elapsed,health_elapsed)
        assert before==snapshot()
        print("PASS bounded deliberate held DB row lock and simultaneous health",round(elapsed,3),round(health_elapsed,3),flush=True)
    finally:
        holder.wait(timeout=6)

def raw_fields(port,prefix,headers,fields):
    body=b'{"index_domain":"MIME fixture"}'
    head=f"PUT {prefix+P} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: {len(body)}\r\n".encode()
    request=head+b"".join(f"{k}: {v}\r\n".encode() for k,v in headers.items())+b"".join(b"Content-Type: "+v+b"\r\n" for v in fields)+b"\r\n"+body
    with socket.create_connection(("127.0.0.1",port),timeout=10) as sock:
        sock.sendall(request)
        try:
            resp=http.client.HTTPResponse(sock);resp.begin();resp.read();return resp.status
        except (OSError,http.client.HTTPException):return None

def mime_checks(ports,prefix,headers):
    invalid=[(b"application/json\0junk",),(b"application/json; charset=utf-8\0junk",),
             (b"application/json",b"text/plain\0junk"),(b"application/json\0junk",b"application/json"),
             (b"application/json; charset=;",),(b"application/json; charset =utf-8",),
             (b"text/plain",b"application/json"),(b"application/json; x",b"application/json")]
    for fields in invalid:
        seed();before=snapshot()
        a,b=[raw_fields(p,prefix,headers,fields) for p in ports]
        assert a in (400,415,None) and b==415 and before==snapshot(),(fields,a,b)
    for fields in [(b"application/json",b"text/plain"),(b"application/vnd.fixture+json; charset=utf-8",)]:
        results=[]
        for p in ports:
            seed();status=raw_fields(p,prefix,headers,fields);assert status==200
            results.append(snapshot())
        assert results[0]==results[1] and results[0]["v"]["index_domain"]=="MIME fixture"
    print("PASS raw NUL/invalid MIME/duplicate first-header checks; no rejected mutation",flush=True)

def lane_health(port,prefix,headers):
    seed();before=snapshot()
    holder=subprocess.Popen(["docker","exec",fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
        "BEGIN; LOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE; SELECT pg_sleep(3); ROLLBACK;"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        for _ in range(30):
            if fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%LOCK TABLE app_settings%')")=="t":break
            time.sleep(.05)
        else:raise AssertionError("fixture table lock not held")
        with ThreadPoolExecutor(max_workers=2) as pool:
            one=pool.submit(read.call,port,prefix+P,headers);time.sleep(.06)
            two=pool.submit(read.call,port,prefix+P,headers);time.sleep(.06)
            t=time.monotonic();health=read.call(port,"/health",headers);health_time=time.monotonic()-t
            t=time.monotonic();busy=read.call(port,prefix+P,headers);busy_time=time.monotonic()-t
            assert health[0]==200 and busy[0]==503 and health_time<.18 and busy_time<.18,(health,busy,health_time,busy_time)
            assert one.result(timeout=6)[0]==200 and two.result(timeout=6)[0]==200
        assert before==snapshot()
        print("PASS off-loop selected read held DB lock, 2-slot saturation, health",round(health_time,3),round(busy_time,3),flush=True)
    finally:holder.wait(timeout=6)

def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-translate-put-diff-") as tmp:
            root=pathlib.Path(tmp)
            cases=[
              (None,{},200),(BASE,{},200),(BASE,{"default_provider":"mock","default_target_lang":"ja","default_style":"高强度玩梗","default_batch_size":30,
                "default_parallelism":5,"default_max_retries":0,"default_enable_summary":False,"default_auto_shrink":False,"default_auto_recover":False,
                "default_merge_short_scenes":False,"default_share_memory":False,"default_resume_checkpoints":False,
                "index_temperature":1.2,"index_timeout_seconds":40.5,"index_max_tokens":8000,"index_batch_size":4,"index_context_chars":8000,
                "index_domain":"字"*100,"index_glossary":"字"*4010,"index_instruction":"字"*2005,
                "rag_enabled":True,"rag_min_score":0.0,"rag_dictionary_min_quality":0.0,"rag_top_k":0,"rag_dictionary_top_k":0,
                "rag_embedding_api_key":"　"+SECRET+"　","rag_embedding_base_url":" host.invalid/// ","rag_embedding_timeout_seconds":55.5,
                "rag_embedding_provider":" LOCAL ","rag_embedding_model":" embed　","rag_embedding_model_dir":" /models ","rag_embedding_device":" cpu ",
                "rag_embedding_dimensions":200,"rag_search_url":"  example ","rag_search_language":"　中文　","rag_search_time_range":" MONTH ",
                "rag_search_categories":" General, general, 工程　技术\n工程 技术","rag_search_engines":"ÄBC,äbc","rag_search_fallback_engines":"",
                "rag_search_safesearch":0,"rag_search_pageno":40,"rag_domain":"　domain ","rag_agent_parallelism":4,"rag_agent_timeout_seconds":90.0,
                "foo":"unknown ignored"},200),
              (BASE,{"rag_embedding_api_key":None,"rag_embedding_api_key_set":False,"unknown":1},200),
              (BASE,{"rag_embedding_api_key":"　","rag_embedding_base_url":"   "},200),
              (BASE,{"summary_model_provider_id":" provider ","summary_model_id":" model "},200),
              (BASE,{"summary_model_provider_id":"provider"},400),
              (BASE,{"summary_model_provider_id":"legacy","summary_model_id":"model"},400),
              (BASE,{"summary_model_provider_id":"index_translate","summary_model_id":"x"},400),
              (BASE,{"summary_model_provider_id":"missing","summary_model_id":"model"},404),
              (BASE,{"summary_model_provider_id":"provider","summary_model_id":"missing"},404),
              (BASE,{"summary_model_provider_id":"p\u0001","summary_model_id":"model"},400),
              (BASE,{"default_auto_shrink":1},400),(BASE,{"default_max_retries":1.0},400),
              (BASE,{"index_max_tokens":16385},400),(BASE,{"index_temperature":"0.1"},400),
              (BASE,{"index_temperature":3},400),(BASE,{"rag_embedding_api_key":False},400),
              (BASE,{"rag_embedding_base_url":4},400),(BASE,{"openai_base_url":"retired"},400),
              (BASE,{"cerebras_reasoning_effort":"raw"},400),(BASE,{"default_provider":"unknown"},400),
              (BASE,{"default_provider":False,"rag_enabled":"legacy raw","default_target_lang":[1,2]},200),
              (BASE,b'{"index_max_tokens":99999,"index_max_tokens":4096}',200),
              (BASE,b'{"index_max_tokens":4096,"index_max_tokens":99999}',400),
              (BASE,b'{"rag_embedding_api_key":false,"rag_embedding_api_key":"synthetic-last"}',200),
              (BASE,{"default_auto_shrink":1,"index_temperature":4},400),
              (BASE,{"openai":None,"cerebras_reasoning_format":None},200),
              (BASE,{"rag_embedding_openai":{"api_key_enc":"ignored"}},200),
              (BASE,[],400),(BASE,False,400),
              (BASE,{"rag_search_categories":"x\u0000y,x"},500),
              (dict(BASE,summary_model_provider_id="provider",summary_model_id="model"),{"summary_model_provider_id":"","summary_model_id":""},200)]
            # Optional fast resource-only recheck, same actual isolated entry.
            import os
            lock_only=os.environ.get("VIDEOROLL_TRANSLATE_LOCK_ONLY")=="1"
            for gate in (("true",) if lock_only else ("false","true")):
                write.gate=gate
                for binary in (fixture.RUST,fixture.C):
                    instances.extend([fixture.start(binary,root,db),read.service(binary,root,db)])
                selected=[cases[i] for i in (2,5,9,13,23,25,31,32)] if lock_only else cases if gate=="true" else cases[:5]
                for j,(base,payload,status) in enumerate(selected):
                    if gate=="false":status=409
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        seed(base);before=snapshot()
                        a=call(instances[ri][2],prefix,headers,payload);arow=snapshot()
                        seed(base)
                        b=call(instances[ci][2],prefix,headers,payload);brow=snapshot()
                        assert a[0]==b[0]==status,(gate,j,a[0],b[0],a[1] if a[0]!=200 else "",b[1] if b[0]!=200 else "")
                        if a!=b:
                            diff={k:(a[1].get(k),b[1].get(k)) for k in a[1] if a[1].get(k)!=b[1].get(k)} if status==200 else (a,b)
                            raise AssertionError((gate,j,"response",diff))
                        assert arow==brow,(gate,j,"DB mismatch",[(k,(arow or {}).get(k),(brow or {}).get(k)) for k in ("version","unchanged") if (arow or {}).get(k)!=(brow or {}).get(k)],[(k,(arow or {}).get("v",{}).get(k),(brow or {}).get("v",{}).get(k)) for k in set((arow or {}).get("v",{}))|set((brow or {}).get("v",{})) if k!="rag_embedding_openai" and (arow or {}).get("v",{}).get(k)!=(brow or {}).get("v",{}).get(k)])
                        for result in (a,b):
                            assert SECRET not in repr(result) and "api_key_enc" not in repr(result) and "old-test-secret" not in repr(result)
                        if status==200:
                            assert arow["version"]==(1 if base is None else 9)
                            assert arow["unchanged"] is False
                            if j==2 and not lock_only:
                                assert arow["v"]["rag_embedding_openai"]["api_key_enc"]=="dbplain:v1:"+SECRET
                                assert arow["v"]["preserve"]=={"x":1} and arow["v"]["rag_embedding_openai"]["unknown"]==5
                            assert read.call(instances[ci][2],prefix+P,headers)==b
                        else:assert before==arow
                    print("PASS",gate,j,status,flush=True)
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    seed();before=snapshot()
                    for i in (ri,ci):
                        assert call(instances[i][2],prefix,headers,b"{")[0]==400
                        assert call(instances[i][2],prefix,headers,{"default_provider":"mock"},None)[0]==415
                        assert call(instances[i][2],prefix,{},{"default_provider":"mock"})[0]==401
                        if not prefix:assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},{"default_provider":"mock"})[0]==403
                        assert before==snapshot()
                    if gate=="true":
                        records=[]
                        for i in (ri,ci):
                            seed()
                            with ThreadPoolExecutor(max_workers=2) as pool:
                                replies=list(pool.map(lambda p:call(instances[i][2],prefix,headers,p),[{"index_domain":"new topic"},{"rag_embedding_model":"embedding"}]))
                            assert all(x[0]==200 for x in replies)
                            row=snapshot();assert row["v"]["index_domain"]=="new topic" and row["v"]["rag_embedding_model"]=="embedding"
                            records.append(row)
                        assert records[0]==records[1]
                if gate=="true":
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        lock_health(instances[ci][2],prefix,headers)
                        mime_checks([instances[ri][2],instances[ci][2]],prefix,headers)
                        lane_health(instances[ci][2],prefix,headers)
                for i in reversed(instances):fixture.stop(i)
                instances.clear()
            if not lock_only:print("PASS",len(cases),"exact dual-entry PUT responses/database snapshots, gate/auth/concurrency")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
