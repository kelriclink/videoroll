#!/usr/bin/env python3
"""Actual Rust/C model provider PUT, custom and builtin config only.
No model endpoint requests. Existing and new secrets synthetic/opaque."""
import json,subprocess,tempfile,pathlib,time,socket,http.client,os
from urllib.parse import quote
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as wire
import subtitle_provider_create_differential as create
P="/subtitle/translate/model-providers/"
STAMP=create.STAMP
OLD=create.OLD
BASE=create.BASE
PROFILE={"translate_model_provider_id":"old-provider","translate_model_id":"old-model"}
CUSTOM={"name":"Updated","base_url":"https://example.invalid/v1","api_type":"openai","api_key":None,
        "models":[{"id":"old-model","temperature":None,"context_window":4096,"max_output_tokens":256}]}
OTHER=dict(OLD,id="other",name="Other",api_key_enc="dbplain:v1:other-synthetic")
NEW_SECRET="synthetic-edited-key"
TRANSLATE={"preserve":{"x":1},"index_temperature":0.5,"index_timeout_seconds":75,
           "index_max_tokens":2048,"index_batch_size":8,"index_context_chars":5000,"index_domain":"old","index_glossary":"prior",
           "index_instruction":"instruction","default_max_retries":5,"rag_embedding_openai":{"api_key_enc":"fake-opaque"}}
INDEX={"name":"ignored","base_url":"https://ignored.invalid","api_type":"index_translate","timeout_seconds":120,
       "max_retries":7,"models":[{"id":"arbitrary-model","temperature":.7,"max_output_tokens":6000}],
       "options":{"batch_size":17,"context_chars":10000,"domain":"机械","glossary":"轴","instruction":"保留技术"}}
def seed(catalog=BASE,profile=None,translate=TRANSLATE):
    create.seed(catalog,profile)
    fixture.sql("DELETE FROM app_settings WHERE key='subtitle.translate'")
    if translate is not None:
        raw=json.dumps(translate,ensure_ascii=False).replace("'","''")
        fixture.sql(f"INSERT INTO app_settings(key,value_json,version,updated_at) VALUES('subtitle.translate','{raw}'::jsonb,6,'{STAMP}')")
def snapshot():
    data=fixture.sql("SELECT jsonb_object_agg(key,jsonb_build_object('v',value_json,'version',version,'unchanged',updated_at='2026-01-01Z'))::text FROM app_settings WHERE key IN ('subtitle.translate','subtitle.model_providers','subtitle.auto_profile')")
    return json.loads(data) if data else {}
def call(port,prefix,headers,pid,body,media="application/json"):
    return wire.call(port,prefix+P+quote(pid,safe=""),"PUT",body,headers,media)
def raw_put(port,prefix,headers,path_id,fields):
    body=json.dumps(CUSTOM).encode()
    head=f"PUT {prefix+P+path_id} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: {len(body)}\r\n".encode()
    request=head+b"".join(f"{k}: {v}\r\n".encode() for k,v in headers.items())+b"".join(b"Content-Type: "+v+b"\r\n" for v in fields)+b"\r\n"+body
    with socket.create_connection(("127.0.0.1",port),timeout=10) as s:
        s.sendall(request)
        try:r=http.client.HTTPResponse(s);r.begin();r.read();return r.status
        except (OSError,http.client.HTTPException):return None
def resource_checks(port,prefix,headers):
    seed();before=snapshot()
    for fields in ((b"application/json\0junk",),(b"application/json; x",),(b"application/json",b"text/plain\0junk")):
        assert raw_put(port,prefix,headers,"old-provider",fields)==415 and before==snapshot()
    assert raw_put(port,prefix,headers,"old-provider%00suffix",(b"application/json",)) in (None,400,404)
    assert before==snapshot()
    for pid,query,payload in (
      ("old-provider","SELECT pg_advisory_xact_lock(hashtextextended('app.settings:subtitle.auto_profile',0))",CUSTOM),
      ("index_translate","SELECT pg_advisory_xact_lock(hashtext('subtitle.translate'))",INDEX)):
        seed(None,None,None);before=snapshot()
        holder=subprocess.Popen(["docker","exec",fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
            f"BEGIN; {query}; SELECT pg_sleep(3); ROLLBACK;"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        try:
            for _ in range(30):
                if fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%pg_advisory_xact_lock%')")=="t":break
                time.sleep(.05)
            else:raise AssertionError("fixture lock missing")
            with ThreadPoolExecutor(max_workers=1) as pool:
                t=time.monotonic();future=pool.submit(call,port,prefix,headers,pid,payload);time.sleep(.05)
                h=time.monotonic();health=read.call(port,"/health",headers);latency=time.monotonic()-h
                result=future.result(timeout=4);elapsed=time.monotonic()-t
                assert result[0]==500 and health[0]==200 and latency<.18 and elapsed<1.5 and before==snapshot()
            print("PASS",pid,"first-write held advisory lock rollback / health",round(elapsed,3),round(latency,3),flush=True)
        finally:holder.wait(timeout=6)
def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-provider-update-") as tmp:
            root=pathlib.Path(tmp)
            cases=[
              (BASE,None,TRANSLATE,"old-provider",CUSTOM,200,True),
              (BASE,PROFILE,TRANSLATE,"old-provider",CUSTOM,200,True),
              (BASE,PROFILE,TRANSLATE,"old-provider",dict(CUSTOM,models=[{"id":"renamed"}]),409,False),
              (BASE,None,TRANSLATE,"old-provider",dict(CUSTOM,api_key="　"+NEW_SECRET+"　"),200,True),
              (BASE,None,TRANSLATE,"old-provider",dict(CUSTOM,api_key="　 "),200,True),
              (BASE,None,TRANSLATE,"old-provider",{k:v for k,v in CUSTOM.items() if k!="api_key"},200,True),
              (BASE,None,TRANSLATE,"missing",CUSTOM,200,True),
              (None,None,TRANSLATE,"new",CUSTOM,200,True),
              ({"providers":[OLD,OTHER,dict(OLD,api_key_enc="second-synthetic")]},None,TRANSLATE,"old-provider",CUSTOM,200,True),
              (BASE,None,TRANSLATE,"legacy",CUSTOM,422,False),
              (BASE,None,TRANSLATE,"x"*129,CUSTOM,422,False),
              (BASE,None,TRANSLATE,"模型-百分%3A",CUSTOM,200,True),
              (BASE,None,TRANSLATE,"other",dict(CUSTOM,base_url="https://user:pwd@example.invalid"),422,False),
              (BASE,None,TRANSLATE,"old-provider",dict(CUSTOM,models=[{"id":"m","context_window":20,"max_output_tokens":20}]),422,False),
              (BASE,None,TRANSLATE,"old-provider",dict(CUSTOM,api_key=1),422,False),
              (BASE,None,TRANSLATE,"old-provider",dict(CUSTOM,models=[{"id":"字"*100}]),422,True),
              (BASE,None,TRANSLATE,"index_translate",INDEX,200,True),
              (BASE,None,None,"index_translate",INDEX,200,True),
              (BASE,None,TRANSLATE,"index_translate",{"models":[{"id":"m","temperature":None}],"options":None},200,True),
              (BASE,None,TRANSLATE,"index_translate",{"models":[{"id":"m"}]},200,True),
              (BASE,None,TRANSLATE,"index_translate",{},422,False),
              (BASE,None,TRANSLATE,"index_translate",{"models":[]},422,False),
              (BASE,None,TRANSLATE,"index_translate",{"models":None},422,False),
              (BASE,None,TRANSLATE,"index_translate",{"models":[{"id":"a"},{"id":"b"}]},422,False),
              (BASE,None,TRANSLATE,"index_translate",dict(INDEX,timeout_seconds=5),422,False),
              (BASE,None,TRANSLATE,"index_translate",dict(INDEX,timeout_seconds="120"),422,False),
              (BASE,None,TRANSLATE,"index_translate",dict(INDEX,models=[{"id":"m","max_output_tokens":100}]),422,False),
              (BASE,None,TRANSLATE,"index_translate",dict(INDEX,options=[]),422,False),
              (BASE,None,TRANSLATE,"index_translate",dict(INDEX,options={"batch_size":31}),422,False),
              (BASE,None,TRANSLATE,"index_translate",dict(INDEX,options={"context_chars":3999}),422,False),
              (BASE,None,dict(TRANSLATE,index_temperature=None),"index_translate",{"models":[{"id":"m","temperature":None}]},422,False),
              (BASE,None,dict(TRANSLATE,index_temperature=9),"index_translate",{"models":[{"id":"m","temperature":None}]},422,False),
              (BASE,None,TRANSLATE,"index_translate",dict(INDEX,options={"domain":"字"*100,"glossary":"字"*4100,"instruction":"字"*2100}),200,True),
              ({"providers":[dict(OLD,models=[{"id":"x","context_window":2,"max_output_tokens":2}])]},None,TRANSLATE,"index_translate",INDEX,422,True),
              ({"providers":[OLD]*201},None,TRANSLATE,"index_translate",INDEX,422,True),
              (BASE,None,TRANSLATE,"index_translate",dict(INDEX,api_key=12,max_retries="ignored"),200,True)]
            for gate in ("false","true"):
                create.gate=gate
                for binary in (fixture.RUST,fixture.C):instances.extend([fixture.start(binary,root,db),read.service(binary,root,db)])
                start=int(os.environ.get("VIDEOROLL_PROVIDER_UPDATE_START","0"))
                chosen=cases[start:] if gate=="true" else ([] if start else [cases[0],cases[6],cases[9],cases[16]])
                for idx,(base,profile,translate,pid,payload,status,changed) in enumerate(chosen,start if gate=="true" else 0):
                    if gate=="false":status,changed=409,False
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        wanted,mutates=status,changed
                        if prefix and (len(pid.encode())>128 or not pid.isascii() or any(not(c.isalnum() or c in "_-") for c in pid)):
                            wanted,mutates=404,False
                        seed(base,profile,translate);before=snapshot()
                        a=call(instances[ri][2],prefix,headers,pid,payload);a_row=snapshot()
                        seed(base,profile,translate)
                        b=call(instances[ci][2],prefix,headers,pid,payload);b_row=snapshot()
                        assert a[0]==b[0]==wanted,(gate,idx,a,b)
                        assert a==b,(gate,idx,a,b)
                        assert a_row==b_row,(gate,idx,"DB mismatch")
                        for result in (a,b):
                            assert NEW_SECRET not in repr(result) and "api_key_enc" not in repr(result) and "gAAAAopaque" not in repr(result)
                        if mutates:
                            key="subtitle.translate" if pid=="index_translate" else "subtitle.model_providers"
                            old=before.get(key);expected_ver=1 if old is None else old["version"]+(pid!="index_translate")
                            assert a_row[key]["version"]==expected_ver and not a_row[key]["unchanged"]
                            if pid!="index_translate" and pid=="old-provider" and idx in (0,1,5,8):
                                assert a_row[key]["v"]["providers"][-1]["api_key_enc"]==OLD["api_key_enc"]
                            if pid!="index_translate" and idx==3:assert a_row[key]["v"]["providers"][-1]["api_key_enc"]=="dbplain:v1:"+NEW_SECRET
                            if pid!="index_translate" and idx==4:assert a_row[key]["v"]["providers"][-1]["api_key_enc"]==""
                        else:assert a_row==before
                    print("PASS",gate,idx,status,changed,flush=True)
                if gate=="true":
                    for pid in ("custom","index_translate"):
                        records=[]
                        for left,right in ((0,1),(2,3),(0,3),(2,1)):
                            seed(None,None,None)
                            with ThreadPoolExecutor(max_workers=2) as pool:
                                if pid=="custom":
                                    f=pool.submit(call,instances[left][2],"/api/v1",read.API,"a",CUSTOM)
                                    g=pool.submit(call,instances[right][2],"",read.HEADER,"b",CUSTOM)
                                else:
                                    f=pool.submit(call,instances[left][2],"/api/v1",read.API,pid,{"models":[{"id":"m"}],"options":{"domain":"a"}})
                                    g=pool.submit(call,instances[right][2],"",read.HEADER,pid,{"models":[{"id":"m"}],"options":{"glossary":"b"}})
                                assert f.result()[0]==g.result()[0]==200
                            row=snapshot()
                            if pid=="custom":
                                v=row["subtitle.model_providers"];assert v["version"]==2
                                value=sorted(v["v"]["providers"],key=lambda x:x["id"]);assert [r["id"] for r in value]==["a","b"]
                            else:
                                v=row["subtitle.translate"];assert v["version"]==1
                                value=v["v"];assert value["index_domain"]=="a" and value["index_glossary"]=="b"
                            records.append(value)
                        assert all(x==records[0] for x in records)
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        seed();before=snapshot()
                        for i in (ri,ci):
                            assert call(instances[i][2],prefix,headers,"old-provider",b"{")[0]==400
                            assert call(instances[i][2],prefix,headers,"old-provider",CUSTOM,None)[0]==415
                            assert call(instances[i][2],prefix,{},"old-provider",CUSTOM)[0]==401
                            if not prefix:assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},"old-provider",CUSTOM)[0]==403
                            assert before==snapshot()
                        resource_checks(instances[ci][2],prefix,headers)
                for i in reversed(instances):fixture.stop(i)
                instances.clear()
            print("PASS",len(cases),"custom/builtin actual PUT parity, masked secret/default protection; both entries and cross-language concurrent first writes")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
