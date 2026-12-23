#!/usr/bin/env python3
"""Actual Rust/C DELETE custom provider: isolated PG18, synthetic credentials.
No provider endpoint or production state accessed."""
import json,subprocess,tempfile,pathlib,time,socket,http.client
from urllib.parse import quote
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as wire
import subtitle_provider_create_differential as create
P="/subtitle/translate/model-providers/"
OLD=create.OLD
OTHER=dict(OLD,id="other",name="Other",api_key_enc="dbplain:v1:synthetic-other")
BASE={"providers":[OLD,OTHER],"opaque-top":"drop on mutation"}
PROFILE={"translate_model_provider_id":"old-provider","translate_model_id":"old-model"}
def snapshot():
    data=fixture.sql("SELECT jsonb_object_agg(key,jsonb_build_object('v',value_json,'version',version,'unchanged',updated_at='2026-01-01Z'))::text FROM app_settings WHERE key IN ('subtitle.model_providers','subtitle.auto_profile')")
    return json.loads(data) if data else {}
def call(port,prefix,headers,pid,body=None,media=None):
    return wire.call(port,prefix+P+quote(pid,safe=""),"DELETE",body,headers,media)
def hold_lock(port,prefix,headers):
    create.seed(BASE,None);before=snapshot()
    holder=subprocess.Popen(["docker","exec",fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
        "BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('app.settings:subtitle.auto_profile',0)); SELECT pg_sleep(3); ROLLBACK;"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        for _ in range(30):
            if fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%app.settings:subtitle.auto_profile%')")=="t":break
            time.sleep(.05)
        else:raise AssertionError("fixture lock missing")
        with ThreadPoolExecutor(max_workers=1) as pool:
            t=time.monotonic();future=pool.submit(call,port,prefix,headers,"old-provider")
            time.sleep(.05);h=time.monotonic();health=read.call(port,"/health",headers);latency=time.monotonic()-h
            r=future.result(timeout=4);elapsed=time.monotonic()-t
            assert r[0]==500 and health[0]==200 and latency<.18 and elapsed<1.5 and before==snapshot()
        print("PASS held profile advisory, unchanged catalog and health",round(elapsed,3),round(latency,3),flush=True)
    finally:holder.wait(timeout=6)
def raw_path(port,prefix,headers,pid):
    head=f"DELETE {prefix+P+pid} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n".encode()
    request=head+b"".join(f"{k}: {v}\r\n".encode() for k,v in headers.items())+b"\r\n"
    with socket.create_connection(("127.0.0.1",port),timeout=10) as s:
        s.sendall(request)
        try:r=http.client.HTTPResponse(s);r.begin();r.read();return r.status
        except (OSError,http.client.HTTPException):return None
def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-provider-delete-") as tmp:
            root=pathlib.Path(tmp)
            longid="x"*129
            weirdid="模型%3A"
            cases=[
              (BASE,None,"old-provider",200,True),(BASE,PROFILE,"old-provider",409,False),
              (BASE,PROFILE,"other",200,True),
              (BASE,{"translate_model_provider_id":"removed","translate_model_id":"x"},"other",409,False),
              (BASE,{"translate_model_provider_id":"index_translate","translate_model_id":"anything"},"old-provider",200,True),
              (BASE,{"translate_model_provider_id":"　 old-provider　","translate_model_id":" old-model "},"old-provider",409,False),
              (BASE,None,"missing",422,False),(None,None,"old-provider",422,False),
              (BASE,None,"legacy",422,False),(BASE,None,"index_translate",422,False),
              ({"providers":[OLD,OTHER,dict(OLD,api_key_enc="second-opaque")]},None,"old-provider",200,True),
              ({"providers":[OLD,None,{"legacy":"opaque"},OTHER]},None,"old-provider",200,True),
              ({"providers":{}} ,None,"old-provider",422,False),
              ({"providers":[OLD]*201},None,"old-provider",422,False),
              ({"providers":[OLD]*200},None,"old-provider",200,True),
              ({"providers":[dict(OLD,id=longid),OTHER]},None,longid,200,True),
              ({"providers":[dict(OLD,id=weirdid),OTHER]},None,weirdid,200,True),
              ({"providers":[dict(OLD,id="a.b"),OTHER]},None,"a.b",200,True),
              ({"providers":[dict(OLD,id="XXXXXXXX-1234-ABCD-BEEF-123456789012"),OTHER]},None,"xxxxxxxx-1234-abcd-beef-123456789012",422,False),
              ({"providers":[dict(OLD,id="XXXXXXXX-1234-ABCD-BEEF-123456789012"),OTHER]},None,"XXXXXXXX-1234-ABCD-BEEF-123456789012",200,True)]
            for gate in ("false","true"):
                create.gate=gate
                for binary in (fixture.RUST,fixture.C):instances.extend([fixture.start(binary,root,db),read.service(binary,root,db)])
                chosen=cases if gate=="true" else cases[:4]
                for idx,(base,profile,pid,status,changed) in enumerate(chosen):
                    if gate=="false":status,changed=409,False
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        want,mutate=status,changed
                        if prefix and (len(pid.encode())>128 or not pid.isascii() or any(not(ch.isalnum() or ch in "_-") for ch in pid)):
                            want,mutate=404,False
                        create.seed(base,profile);before=snapshot()
                        a=call(instances[ri][2],prefix,headers,pid);a_row=snapshot()
                        create.seed(base,profile)
                        b=call(instances[ci][2],prefix,headers,pid);b_row=snapshot()
                        assert a==b and a[0]==want,(gate,idx,prefix,a,b)
                        assert a_row==b_row,(gate,idx,"DB mismatch")
                        assert "api_key_enc" not in repr(a) and "gAAAAopaque" not in repr(a) and "synthetic-other" not in repr(a)
                        if mutate:
                            assert a== (200,{"status":"deleted"})
                            expected=[r for r in base["providers"] if not isinstance(r,dict) or r.get("id")!=pid]
                            actual=a_row["subtitle.model_providers"]
                            assert actual["version"]==10 and not actual["unchanged"] and actual["v"]=={"providers":expected}
                            assert a_row.get("subtitle.auto_profile")==before.get("subtitle.auto_profile")
                        else:assert a_row==before
                    print("PASS",gate,idx,status,changed,flush=True)
                if gate=="true":
                    for same in (False,True):
                        for left,right in ((0,1),(2,3),(0,3),(2,1)):
                            create.seed(BASE,None)
                            with ThreadPoolExecutor(max_workers=2) as pool:
                                f=pool.submit(call,instances[left][2],"/api/v1",read.API,"old-provider")
                                g=pool.submit(call,instances[right][2],"",read.HEADER,"old-provider" if same else "other")
                                replies=[f.result(),g.result()]
                            assert sorted(r[0] for r in replies)==([200,422] if same else [200,200]),(same,left,right,replies)
                            row=snapshot()["subtitle.model_providers"]
                            assert row["version"]==(10 if same else 11)
                            assert row["v"]["providers"]==([OTHER] if same else [])
                    # Profile selection races deletion across the original
                    # shared advisory lock; never leave a dangling default.
                    usable=dict(OLD,api_key_enc="dbplain:v1:synthetic-usable")
                    for left,right in ((0,3),(2,1),(2,3)):
                        create.seed({"providers":[usable,OTHER]},None)
                        with ThreadPoolExecutor(max_workers=2) as pool:
                            d=pool.submit(call,instances[left][2],"/api/v1",read.API,"old-provider")
                            p=pool.submit(wire.call,instances[right][2],"/subtitle/auto/profile","PUT",
                                {"translate_model_provider_id":"old-provider","translate_model_id":"old-model","translate_enabled":True,"translate_provider":"openai"},read.HEADER)
                            deletion,selection=d.result(),p.result()
                        assert (deletion[0],selection[0]) in ((409,200),(200,404)),(deletion,selection)
                        state=snapshot();rows=state["subtitle.model_providers"]["v"]["providers"]
                        if selection[0]==200:assert any(r["id"]=="old-provider" for r in rows)
                        else:assert "subtitle.auto_profile" not in state and all(r["id"]!="old-provider" for r in rows)
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        for i in (ri,ci):
                            create.seed(BASE,None);before=snapshot()
                            assert call(instances[i][2],prefix,{},"old-provider")[0]==401
                            if not prefix:assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},"old-provider")[0]==403
                            assert before==snapshot()
                            # No JSON extractor for original DELETE.
                            assert call(instances[i][2],prefix,headers,"old-provider",b"{not json","text/plain")[0]==200
                        create.seed(BASE,None);before=snapshot()
                        status=raw_path(instances[ci][2],prefix,headers,"old-provider%00suffix")
                        assert status in (None,400,404) and before==snapshot(),status
                        hold_lock(instances[ci][2],prefix,headers)
                for i in reversed(instances):fixture.stop(i)
                instances.clear()
            print("PASS",len(cases),"exact dual-entry DELETE cases, retained opaque rows, auth, ignored raw body, mixed concurrent delete/default selection")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
