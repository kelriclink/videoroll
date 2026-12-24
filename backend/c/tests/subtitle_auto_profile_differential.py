#!/usr/bin/env python3
"""Actual Rust/C isolated auto profile GET parity, no provider or workflow effects."""
import json
import pathlib
import subprocess
import tempfile
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
P="/subtitle/auto/profile"
def seed(value):
    if value is None:
        fixture.sql("DELETE FROM app_settings WHERE key='subtitle.auto_profile'")
    else:
        encoded=json.dumps(value,ensure_ascii=False).replace("'","''")
        fixture.sql(f"""INSERT INTO app_settings(key,value_json,version)
         VALUES('subtitle.auto_profile','{encoded}'::jsonb,7)
         ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=EXCLUDED.version""")
def snapshot():
    return fixture.sql("SELECT md5(to_jsonb(a)::text) FROM app_settings a WHERE key='subtitle.auto_profile'")
def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-auto-profile-read-diff-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            cases=[None,[],{},{"formats":["ass","srt","srt","bad",None,1]},
             {"formats":[]},{"formats":"srt"},{"formats":[None,4]},
             {"video_codec":"h264","video_preset":"　 FAST  ","video_crf":99},
             {"video_codec":"H264","video_preset":"9","video_crf":-1},
             {"video_codec":"av1","video_preset":"-1","video_crf":"legacy"},
             {"video_codec":"av1","video_preset":"+00015"},
             {"video_codec":"av1","video_preset":"0"*70+"2"},
             {"video_codec":"av1","video_preset":"2147483648"},
             {"video_codec":"av1","video_preset":"-2147483648"},
             {"video_codec":"h264","video_preset":"14"},{"video_preset":7},
             {"asr_engine":"cuda-whisper","translate_provider":"index_translate"},
             {"asr_engine":"CUDA","translate_provider":None},
             {"asr_engine":"cloudflare-workers-ai","translate_provider":"mock"},
             {"prefer_youtube_subtitles":False},{"prefer_youtube_subtitles":"false"},
             {"prefer_youtube_subtitles":False,"youtube_subtitle_mode":"auto_source"},
             {"prefer_youtube_subtitles":False,"youtube_subtitle_mode":"unknown"},
             {"youtube_subtitle_mode":"off"},{"youtube_subtitle_mode":None,"prefer_youtube_subtitles":False},
             {"primary_font_scale_percent":0,"secondary_font_scale_percent":999},
             {"primary_font_scale_percent":"25","secondary_font_scale_percent":2.5},
             {"auto_publish_platforms":[" Douyin ","douyin","　BILIBILI　","kuaishou","XIAOHONGSHU",None,4,"unknown"]},
             {"auto_publish_platforms":"bilibili"},
             {"auto_dub_p2_prefix":"【中配】"},{"auto_dub_p2_prefix":"熟肉&中配"},
             {"auto_dub_p2_prefix":"　【  机械科学　】　"},{"auto_dub_p2_prefix":"自制"},
             {"auto_dub_p2_prefix":"【【bad】】"},{"auto_dub_p2_prefix":"bad\\path"},
             {"auto_dub_p2_prefix":"bad\ncontrol"},{"auto_dub_p2_prefix":"字"*29},
             {"auto_dub_p2_prefix":"字"*28},{"auto_dub_p2_prefix":6},
             {"burn_in":None,"soft_sub":"true","use_intel_gpu":True,"translate_enabled":False,
              "translate_enable_summary":0,"bilingual":True,"auto_publish":False,"auto_dub_p2":True,
              "publish_translate_title":False,"publish_use_youtube_cover":False,"publish_enable_reprint":False},
             {"ass_style":None,"asr_language":"en","asr_model":{"legacy":"model"},
              "translate_style":"技术","translate_model_provider_id":"local","translate_model_id":"m",
              "target_lang":"fr","publish_typeid_mode":"meta","publish_title_prefix":"【示例】",
              "api_key_enc":"synthetic-secret-not-in-DTO","unknown":"not-in-DTO"}]
            for i,value in enumerate(cases):
                seed(value);before=snapshot()
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=read.call(instances[ri][2],prefix+P,headers)
                    b=read.call(instances[ci][2],prefix+P,headers)
                    assert a[0]==b[0]==200,(i,a,b)
                    assert a==b,(i,{k:(a[1].get(k),b[1].get(k)) for k in a[1] if a[1].get(k)!=b[1].get(k)})
                    assert "synthetic-secret-not-in-DTO" not in repr(a)
                    if i==0:
                        assert a[1]["formats"]==["srt","ass"] and a[1]["auto_dub_p2"] is False
                        assert a[1]["auto_dub_p2_prefix"]=="【熟肉/中配】"
                    if i==3: assert a[1]["formats"]==["ass","srt","srt"]
                    if i==27: assert a[1]["auto_publish_platforms"]==["douyin","bilibili","kuaishou","xiaohongshu"]
                assert before==snapshot()
                print("PASS",i,flush=True)
            # The original profile_get deserializes the complete Value
            # before dropping unknown keys. Exercise both entrypoints with
            # raw JSONB fixtures (seed(None) means an absent row, not null).
            def put(expression):
                fixture.sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile',"+
                            expression+",7) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7")
            entries=((0,2,"/api/v1",read.API),(1,3,"",read.HEADER))
            error=(500,{"detail":"internal server error"})
            seed(None)
            baseline=read.call(instances[0][2],"/api/v1"+P,read.API)
            assert baseline[0]==200
            def pair(want=None):
                before=snapshot()
                for ri,ci,prefix,headers in entries:
                    a=read.call(instances[ri][2],prefix+P,headers);b=read.call(instances[ci][2],prefix+P,headers)
                    assert a==b and (want is None or a==want),(a,b,want)
                    assert before==snapshot()
            for expression in ("'null'::jsonb","'true'::jsonb","'42'::jsonb","'\"text\"'::jsonb","'[]'::jsonb"):
                put(expression);pair(baseline)
            put("""'{"video_codec":"h264","video_codec":"av1","asr_model":null,"ignored":{"data":[null,18446744073709551615]}}'::jsonb""")
            pair(baseline)
            for key in ("ignored","asr_model"):
                for depth in (125,126,127,150):
                    put("jsonb_build_object('"+key+"',(repeat('[',"+str(depth)+")||'0'||repeat(']',"+str(depth)+"))::jsonb)")
                    if depth>=127:pair(error)
                    elif key=="ignored":pair(baseline)
                    else:pair()
            for number in ("1e309","-1e309"):
                put("jsonb_build_object('ignored',"+number+"::numeric)")
                pair(error)
            # Unknown values never become response fields. The finite
            # ambiguous magnitude and >4MiB row are C-only conservative
            # holds, not claims that Rust rejects those inputs.
            for expression in ("jsonb_build_object('ignored',1.1e308::numeric)",
                               "jsonb_build_object('ignored',repeat('x',4194304))"):
                put(expression);before=snapshot()
                for ri,ci,prefix,headers in entries:
                    assert read.call(instances[ri][2],prefix+P,headers)==baseline
                    assert read.call(instances[ci][2],prefix+P,headers)==error
                    assert before==snapshot()
            print("PASS whole profile JSONB preflight dual entry, roots/depth/overflow/opaque and conservative holds",flush=True)
            for i in (0,2):assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
            for i in (1,3):
                assert read.call(instances[i][2],P,{})[0]==401
                assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
            print("PASS",len(cases),"actual dual-entry profile reads, exact JSON and DB/auth")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
