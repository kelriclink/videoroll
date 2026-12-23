#!/usr/bin/env python3
"""Actual Rust/C original auto profile PUT, disposable PG18 only; no tasks,
ASR, publishing, model calls or live profile changes."""
import json,subprocess,tempfile,pathlib,time,socket,http.client,os
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write
P="/subtitle/auto/profile"
STAMP="2026-01-01T00:00:00Z"
BASE={"unknown":{"retained":1},"translate_provider":"index_translate","translate_enabled":True,
      "video_codec":"av1","video_preset":"4","video_crf":34,"asr_model":"old","prefer_youtube_subtitles":True,
      "auto_publish_platforms":["douyin"],"auto_publish":False,"auto_dub_p2_prefix":"熟肉&中配"}
CAT={"providers":[{"id":"provider","base_url":"https://example.invalid/v1","api_type":"openai","api_key_enc":"dbplain:v1:synthetic-model",
     "models":[{"id":"model","temperature":.2,"context_window":8192,"max_output_tokens":1024}]}]}
def seed(profile=BASE,catalog=CAT):
    fixture.sql("DELETE FROM app_settings WHERE key IN ('subtitle.auto_profile','subtitle.model_providers')")
    for k,value in (("subtitle.auto_profile",profile),("subtitle.model_providers",catalog)):
        if value is None:continue
        raw=json.dumps(value,ensure_ascii=False).replace("'","''")
        fixture.sql(f"INSERT INTO app_settings(key,value_json,version,updated_at) VALUES('{k}','{raw}'::jsonb,7,'{STAMP}')")
def snapshot():
    data=fixture.sql("SELECT jsonb_build_object('v',value_json,'version',version,'unchanged',updated_at='2026-01-01Z')::text FROM app_settings WHERE key='subtitle.auto_profile'")
    return json.loads(data) if data else None
def call(port,prefix,headers,body,media="application/json"):
    return write.call(port,prefix+P,"PUT",body,headers,media)
def raw_fields(port,prefix,headers,fields):
    body=b'{"asr_model":"mimefixture"}'
    head=f"PUT {prefix+P} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: {len(body)}\r\n".encode()
    request=head+b"".join(f"{k}: {v}\r\n".encode() for k,v in headers.items())+b"".join(b"Content-Type: "+v+b"\r\n" for v in fields)+b"\r\n"+body
    with socket.create_connection(("127.0.0.1",port),timeout=10) as sock:
        sock.sendall(request)
        try:
            resp=http.client.HTTPResponse(sock);resp.begin();resp.read();return resp.status
        except (OSError,http.client.HTTPException):return None
def resource_checks(port,prefix,headers):
    seed(None);before=snapshot()
    for fields in ((b"application/json\0junk",),(b"application/json; x=y\0junk",),(b"application/json",b"text/plain\0junk"),(b"application/json; x",)):
        assert raw_fields(port,prefix,headers,fields)==415 and before==snapshot()
    holder=subprocess.Popen(["docker","exec",fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
        "BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('app.settings:subtitle.auto_profile',0)); SELECT pg_sleep(3); ROLLBACK;"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        for _ in range(30):
            if fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event='PgSleep' AND query LIKE '%app.settings:subtitle.auto_profile%')")=="t":break
            time.sleep(.05)
        else:raise AssertionError("fixture advisory lock not held")
        with ThreadPoolExecutor(max_workers=1) as pool:
            t=time.monotonic();out=pool.submit(call,port,prefix,headers,{"asr_model":"must not write while locked"})
            time.sleep(.05);h=time.monotonic();health=read.call(port,"/health",headers);health_time=time.monotonic()-h
            result=out.result(timeout=4);elapsed=time.monotonic()-t
            assert result[0]==500 and health[0]==200 and elapsed<1.5 and health_time<.18,(result,health,elapsed,health_time)
        assert before==snapshot()
        print("PASS scoped raw MIME, first-row advisory lock rollback and off-loop health",round(elapsed,3),round(health_time,3),flush=True)
    finally:holder.wait(timeout=6)
def main():
    # No V1 translate settings gate for this Rust route; deliberately false.
    write.gate="false"
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-auto-profile-put-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):instances.extend([fixture.start(binary,root,db),read.service(binary,root,db)])
            cases=[
              (None,{},200),(BASE,{},200),(BASE,{"formats":["ass","srt"],"burn_in":False,"soft_sub":True,"video_codec":"h264",
                "video_preset":" FAST ","video_crf":0,"use_intel_gpu":True,"primary_font_scale_percent":25,"secondary_font_scale_percent":300,
                "asr_engine":"cuda-whisper","asr_language":"zh","asr_model":"  fixture-asr　","youtube_subtitle_mode":"auto_source","prefer_youtube_subtitles":False,
                "translate_provider":"index_translate","translate_enabled":True,"translate_enable_summary":False,"target_lang":"fr","translate_style":"高强度玩梗",
                "bilingual":True,"auto_publish":True,"auto_publish_platforms":["douyin","bilibili","douyin","kuaishou"],
                "auto_dub_p2":True,"auto_dub_p2_prefix":"　科学实验　","publish_typeid_mode":"meta","publish_title_prefix":"【测试】",
                "publish_translate_title":False,"publish_use_youtube_cover":False,"publish_enable_reprint":False},200),
              (BASE,{"video_codec":"h264"},200),(BASE,{"video_crf":None,"video_preset":None,"asr_model":None},200),
              (BASE,{"asr_model":"　 "},200),(BASE,{"prefer_youtube_subtitles":False},200),
              (dict(BASE,youtube_subtitle_mode="auto_source"),{"prefer_youtube_subtitles":True},200),
              (BASE,{"youtube_subtitle_mode":"off","prefer_youtube_subtitles":True},200),
              (BASE,{"auto_dub_p2_prefix":"【中配】"},200),(BASE,{"auto_dub_p2_prefix":"坏\\路径"},200),
              (BASE,{"auto_dub_p2_prefix":"字"*29},200),(BASE,{"auto_dub_p2_prefix":"字"*41},400),
              (BASE,{"formats":["srt","srt"]},200),(BASE,{"formats":["bad"]},400),
              (BASE,{"auto_publish_platforms":"bilibili"},400),(BASE,{"auto_publish_platforms":["BILIBILI"]},400),
              (BASE,{"auto_publish_platforms":["bilibili"]*5},400),(BASE,{"auto_publish_platforms":[1]},400),
              (BASE,{"video_preset":"14"},400),(BASE,{"video_preset":"-1"},400),(BASE,{"video_preset":"+0002"},200),
              (BASE,{"video_crf":64},400),(BASE,{"video_crf":2.0},400),(BASE,{"video_codec":"rawvideo"},400),
              (BASE,{"primary_font_scale_percent":24},400),(BASE,{"secondary_font_scale_percent":301},400),
              (BASE,{"asr_engine":"CUDA"},400),(BASE,{"asr_model":"x\u0001"},400),(BASE,{"target_lang":"　"},400),
              (BASE,{"publish_typeid_mode":"bad"},400),(BASE,{"auto_publish":"false"},400),
              (BASE,{"ass_style":"new"},409),(BASE,{"unknown":None},409),(BASE,{"unknown":1,"auto_publish":"bad"},400),
              (BASE,{"translate_provider":"openai","translate_enabled":True},400),
              (BASE,{"translate_provider":"openai","translate_enabled":True,"translate_model_provider_id":"provider","translate_model_id":"model"},200),
              (BASE,{"translate_enabled":False,"translate_model_provider_id":"","translate_model_id":""},200),
              (BASE,{"translate_provider":"index_translate","translate_model_provider_id":"index_translate","translate_model_id":"Index-Translate-35B-A3B"},200),
              (BASE,{"translate_model_provider_id":"index_translate","translate_model_id":"wrong"},400),
              (BASE,{"translate_model_provider_id":"provider","translate_model_id":"missing"},404),
              (BASE,{"translate_model_provider_id":"removed","translate_model_id":"model"},404),
              (BASE,{"translate_provider":"openai","translate_enabled":True,"translate_model_provider_id":"index_translate","translate_model_id":"Index-Translate-35B-A3B"},400),
              (BASE,{"translate_model_provider_id":"","translate_model_id":""},200),
              (BASE,{"translate_model_provider_id":None,"translate_model_id":None},200),
              (BASE,b'{"video_codec":"bad","video_codec":"av1"}',200),(BASE,b'{"video_codec":"av1","video_codec":"bad"}',400),
              (BASE,[],400),(BASE,False,400)]
            fast=os.environ.get("VIDEOROLL_AUTO_PROFILE_RESOURCE_ONLY")=="1"
            for idx,(base,payload,status) in enumerate([] if fast else cases):
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    seed(base);before=snapshot()
                    a=call(instances[ri][2],prefix,headers,payload);arow=snapshot()
                    seed(base)
                    b=call(instances[ci][2],prefix,headers,payload);brow=snapshot()
                    assert a[0]==b[0]==status,(idx,a,b)
                    assert a==b,(idx,{k:(a[1].get(k),b[1].get(k)) for k in a[1] if a[1].get(k)!=b[1].get(k)} if status==200 else (a,b))
                    assert arow==brow,(idx,"db",arow,brow)
                    if status==200:
                        assert arow["version"]==(1 if base is None else 8) and not arow["unchanged"]
                        if base is not None:assert arow["v"]["unknown"]=={"retained":1}
                        assert "synthetic-model" not in repr(a) and "synthetic-model" not in repr(b)
                        assert read.call(instances[ci][2],prefix+P,headers)==b
                    else:assert before==arow
                print("PASS",idx,status,flush=True)
            # First-row and existing-row concurrency cross the two HTTP roles
            # and then cross Rust/C to prove exactly the original advisory key.
            for base in (() if fast else (None,BASE)):
                records=[]
                for left,right in ((0,1),(2,3),(0,3),(2,1)):
                    seed(base)
                    with ThreadPoolExecutor(max_workers=2) as pool:
                        a=pool.submit(call,instances[left][2],"/api/v1",read.API,{"asr_model":"first"})
                        b=pool.submit(call,instances[right][2],"",read.HEADER,{"auto_publish":True})
                        assert a.result()[0]==b.result()[0]==200
                    row=snapshot()
                    assert row["version"]==(2 if base is None else 9) and row["v"]["asr_model"]=="first" and row["v"]["auto_publish"] is True
                    records.append(row)
                assert all(x==records[0] for x in records)
            # Existing role auth and strict scoped MIME; no config mutation.
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                seed();before=snapshot()
                for i in (ri,ci):
                    assert call(instances[i][2],prefix,headers,b"{")[0]==400
                    assert call(instances[i][2],prefix,headers,{"auto_publish":True},None)[0]==415
                    assert call(instances[i][2],prefix,{},{"auto_publish":True})[0]==401
                    if not prefix:assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},{"auto_publish":True})[0]==403
                    assert before==snapshot()
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                for cat,status in (
                    ({"providers":[dict(CAT["providers"][0],base_url="http://example.invalid/v1")]},400),
                    ({"providers":[dict(CAT["providers"][0],api_key_enc="gAAAAinvalid")]},502),
                    ({"providers":[{}]*201},400)):
                    results=[]
                    for i in (ri,ci):
                        seed(None,cat);before=snapshot()
                        result=call(instances[i][2],prefix,headers,{"translate_provider":"openai","translate_enabled":True,"translate_model_provider_id":"provider","translate_model_id":"model"})
                        assert result[0]==status and before==snapshot(),result
                        results.append(result)
                    assert results[0]==results[1],results
                resource_checks(instances[ci][2],prefix,headers)
            if not fast:print("PASS",len(cases),"actual profile PUT cases both entries + first-row/existing-row cross-language advisory lock, version/auth")
            print("PASS invalid provider URL/legacy secret/catalog cap rollback, resource checks")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
