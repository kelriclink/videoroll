#!/usr/bin/env python3
"""Actual Rust/C config-only POST model provider creation, disposable PG18.
Credentials are synthetic; not decrypted or echoed; no endpoint requests."""
import json,subprocess,tempfile,pathlib,time,socket,http.client,os,uuid
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as wire
P="/subtitle/translate/model-providers"
STAMP="2026-01-01T00:00:00Z"
KEY="synthetic-new-provider-test"
OLD={"id":"old-provider","name":"Old","base_url":"https://old.invalid/v1","api_type":"openai","api_key_enc":"gAAAAopaque-synthetic",
     "models":[{"id":"old-model"}],"opaque":{"keep":1}}
BASE={"providers":[OLD],"ignored-top":1}
VALID={"name":"　 new provider ","base_url":" example.invalid/// ","api_type":"cerebras","api_key":"　"+KEY+"　",
       "timeout_seconds":60,"max_retries":5,"models":[{"id":"　m ","context_window":32768,"max_output_tokens":1024,"temperature":None,
       "enable_thinking":True,"reasoning_effort":"high","reasoning_format":"raw","openai_reasoning_effort":"xhigh","fast_mode":True,"agent_stream":False}]}
wire.gate="false"
original_env=fixture.env_for
def env_for(root,db):
    return dict(original_env(root,db),VIDEOROLL_V2_ALLOW_V1_PROVIDER_WRITES=gate,VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES="false")
fixture.env_for=env_for

def seed(value=BASE,profile=None):
    fixture.sql("DELETE FROM app_settings WHERE key IN ('subtitle.model_providers','subtitle.auto_profile')")
    for k,v in (("subtitle.model_providers",value),("subtitle.auto_profile",profile)):
        if v is None:continue
        raw=json.dumps(v,ensure_ascii=False).replace("'","''")
        fixture.sql(f"INSERT INTO app_settings(key,value_json,version,updated_at) VALUES('{k}','{raw}'::jsonb,9,'{STAMP}')")
def snapshot():
    r=fixture.sql("SELECT jsonb_build_object('v',value_json,'version',version,'unchanged',updated_at='2026-01-01Z')::text FROM app_settings WHERE key='subtitle.model_providers'")
    return json.loads(r) if r else None
def call(port,prefix,headers,body,media="application/json"):
    return wire.call(port,prefix+P,"POST",body,headers,media)
def normalized(response,row,changed):
    if not changed:return response,row
    new=row["v"]["providers"][-1];uid=new["id"];assert uuid.UUID(uid).version==4
    if response[0]==200:assert response[1]["id"]==uid and response[1]["models"]==new["models"]
    new["id"]="<new>";result=response
    if response[0]==200:result=(200,dict(response[1],id="<new>"))
    assert new["name"] and new["base_url"]
    return result,row
def raw_fields(port,prefix,headers,fields):
    body=json.dumps({"name":"mime","base_url":"https://mime.invalid/v1"}).encode()
    h=f"POST {prefix+P} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: {len(body)}\r\n".encode()
    request=h+b"".join(f"{k}: {v}\r\n".encode() for k,v in headers.items())+b"".join(b"Content-Type: "+v+b"\r\n" for v in fields)+b"\r\n"+body
    with socket.create_connection(("127.0.0.1",port),timeout=10) as s:
        s.sendall(request)
        try:r=http.client.HTTPResponse(s);r.begin();r.read();return r.status
        except (OSError,http.client.HTTPException):return None
def hold_lock(port,prefix,headers):
    seed(None);before=snapshot()
    holder=subprocess.Popen(["docker","exec",fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
        "BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('app.settings:subtitle.auto_profile',0)); SELECT pg_sleep(3); ROLLBACK;"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        for _ in range(30):
            if fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%app.settings:subtitle.auto_profile%')")=="t":break
            time.sleep(.05)
        else:raise AssertionError("fixture lock missing")
        with ThreadPoolExecutor(max_workers=1) as pool:
            t=time.monotonic();future=pool.submit(call,port,prefix,headers,VALID)
            time.sleep(.05);h=time.monotonic();health=read.call(port,"/health",headers);latency=time.monotonic()-h
            r=future.result(timeout=4);elapsed=time.monotonic()-t
            assert r[0]==500 and health[0]==200 and latency<.18 and elapsed<1.5 and before==snapshot()
        print("PASS original profile advisory lock order, no seed row, health",round(elapsed,3),round(latency,3),flush=True)
    finally:holder.wait(timeout=6)
def main():
    global gate
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-provider-post-") as tmp:
            root=pathlib.Path(tmp)
            simple={"name":"fixture","base_url":"https://example.invalid/v1"}
            cases=[
              (None,None,VALID,200,True),(BASE,None,VALID,200,True),
              (BASE,{"translate_model_provider_id":"old-provider","translate_model_id":"old-model"},simple,200,True),
              (BASE,{"translate_model_provider_id":"missing","translate_model_id":"missing"},simple,409,False),
              (BASE,None,dict(simple,api_key=None),200,True),(BASE,None,dict(simple,api_key="　 "),200,True),
              (BASE,None,dict(simple,api_type=None,unknown="ignore"),200,True),
              (BASE,None,dict(simple,base_url="http://127.0.0.1:4321"),200,True),
              (BASE,None,dict(simple,base_url="http://example.invalid/path?x=y"),200,True),
              (BASE,None,dict(simple,base_url="https://user:secret@example.invalid"),422,False),
              (BASE,None,dict(simple,base_url="ftp://example.invalid"),422,False),
              (BASE,None,dict(simple,base_url=""),422,False),(BASE,None,dict(simple,base_url=None),422,False),
              (BASE,None,dict(simple,name="　 "),422,False),(BASE,None,dict(simple,name="字"*81),422,False),
              (BASE,None,dict(simple,api_type="unknown"),422,False),(BASE,None,dict(simple,timeout_seconds=2),422,False),
              (BASE,None,dict(simple,timeout_seconds=60.0),422,False),(BASE,None,dict(simple,max_retries=None),422,False),
              (BASE,None,dict(simple,models=None),422,False),(BASE,None,dict(simple,models=[{}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m"},{"id":" m　"}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","context_window":0}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","max_output_tokens":9007199254740992}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","context_window":1024,"max_output_tokens":1024}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","temperature":"0.1"}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","temperature":3}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","enable_thinking":None}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","reasoning_effort":"bad"}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","openai_reasoning_effort":"invalid"}]),422,False),
              (BASE,None,dict(simple,models=[{"id":"m","agent_stream":1}]),422,False),
              (BASE,None,dict(simple,api_key=0),422,False),(BASE,None,dict(simple,api_key="x"*8193),422,False),
              (BASE,None,dict(simple,models=[{"id":"字"*100}]),422,True),
              (BASE,None,[],422,False),(BASE,None,b'{"name":"fixture","base_url":"https://bad.invalid","base_url":"https://good.invalid"}',200,True),
              ({"providers":[OLD]*201},None,simple,422,False),
              ({"providers":[OLD]*200},None,simple,200,True),
              ({"providers":"legacy"},None,simple,200,True)]
            quick=os.environ.get("VIDEOROLL_PROVIDER_CREATE_FAST")=="1"
            for gate in (("true",) if quick else ("false","true")):
                for binary in (fixture.RUST,fixture.C):instances.extend([fixture.start(binary,root,db),read.service(binary,root,db)])
                chosen=[cases[i] for i in (1,3,10,33,36,37)] if quick else cases if gate=="true" else cases[:4]
                for idx,(base,profile,payload,status,changed) in enumerate(chosen):
                    if gate=="false":status,changed=409,False
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        seed(base,profile);before=snapshot()
                        a=call(instances[ri][2],prefix,headers,payload);arow=snapshot()
                        seed(base,profile)
                        b=call(instances[ci][2],prefix,headers,payload);brow=snapshot()
                        assert a[0]==b[0]==status,(gate,idx,a[0],b[0],a[1] if a[0]!=200 else "",b[1] if b[0]!=200 else "")
                        assert KEY not in repr(a) and KEY not in repr(b) and "api_key_enc" not in repr(a) and "api_key_enc" not in repr(b)
                        if changed:
                            assert arow["version"]==brow["version"]==(1 if base is None else 10)
                            assert not arow["unchanged"] and not brow["unchanged"]
                            if base and isinstance(base.get("providers"),list):assert arow["v"]["providers"][:-1]==base["providers"] and brow["v"]["providers"][:-1]==base["providers"]
                            if payload==VALID:assert arow["v"]["providers"][-1]["api_key_enc"]==brow["v"]["providers"][-1]["api_key_enc"]=="dbplain:v1:"+KEY
                        else:assert arow==brow==before
                        a,arow=normalized(a,arow,changed);b,brow=normalized(b,brow,changed)
                        assert a==b,(gate,idx,"DTO mismatch",a,b)
                        assert arow==brow,(gate,idx,"DB row mismatch")
                    print("PASS",gate,idx,status,changed,flush=True)
                if gate=="true":
                    for base in (None,BASE):
                        records=[]
                        for left,right in ((0,1),(2,3),(0,3),(2,1)):
                            seed(base,None)
                            with ThreadPoolExecutor(max_workers=2) as pool:
                                a=pool.submit(call,instances[left][2],"/api/v1",read.API,dict(simple,name="concurrent-a"))
                                b=pool.submit(call,instances[right][2],"",read.HEADER,dict(simple,name="concurrent-b"))
                                assert a.result()[0]==b.result()[0]==200
                            result=snapshot()
                            assert result["version"]==(2 if base is None else 11)
                            new=result["v"]["providers"][-2:]
                            assert {r["name"] for r in new}=={"concurrent-a","concurrent-b"} and new[0]["id"]!=new[1]["id"]
                            for r in new:r["id"]="<uuid>"
                            records.append(sorted(new,key=lambda r:r["name"]))
                        assert all(v==records[0] for v in records)
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        seed();before=snapshot()
                        for i in (ri,ci):
                            assert call(instances[i][2],prefix,headers,b"{")[0]==400
                            assert call(instances[i][2],prefix,headers,simple,None)[0]==415
                            assert call(instances[i][2],prefix,{},simple)[0]==401
                            if not prefix:assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},simple)[0]==403
                        for fields in ((b"application/json\0junk",),(b"application/json; x",),(b"application/json",b"text/plain\0junk")):
                            assert raw_fields(instances[ci][2],prefix,headers,fields)==415
                        assert before==snapshot()
                        hold_lock(instances[ci][2],prefix,headers)
                for i in reversed(instances):fixture.stop(i)
                instances.clear()
            print("PASS actual config-only provider POST exact dual-entry DTO/DB, secret retention, gate/auth/locks")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
