#!/usr/bin/env python3
"""Actual Rust/C ASR PUT differential: row version, atomic rollback, and masked secrets."""
import json
import pathlib
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write
P="/subtitle/asr/settings"
SECRET="synthetic-ASR-credential-not-real"
STAMP="2026-01-01T00:00:00Z"
BASE={"default_engine":"openvino","default_model":"fixture-old","default_language":"en",
      "preserved_unknown":{"value":1},"external_whisper":{"api_key_enc":"old-ciphertext","unknown":2,"model":"old"},
      "groq_whisper":{"model":"whisper-large-v3","api_key_enc":"old-groq"},
      "cloudflare_workers_ai":{"account_id":"old","api_key_enc":"old-cloud"}}
def seed(v=BASE):
    fixture.sql("DELETE FROM app_settings WHERE key='subtitle.asr'")
    if v is not None:
        data=json.dumps(v,ensure_ascii=False).replace("'","''")
        fixture.sql(f"""INSERT INTO app_settings(key,value_json,version,updated_at)
            VALUES('subtitle.asr','{data}'::jsonb,9,'{STAMP}')""")
def snapshot():
    data=fixture.sql("SELECT jsonb_build_object('v',value_json,'version',version,'unchanged',updated_at='2026-01-01Z')::text "
                     "FROM app_settings WHERE key='subtitle.asr'")
    return json.loads(data) if data else None
def call(port,prefix,headers,body,media="application/json"):
    return write.call(port,prefix+P,"PUT",body,headers,media)
def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-asr-put-diff-") as tmp:
            root=pathlib.Path(tmp)
            tests=[
              (BASE,{"default_engine":" cuda-whisper　","default_language":"　zh ","default_model":"test-asr","cuda_compute_type":"int8_float16",
                "cuda_device_index":0,"cuda_num_beams":5,"cuda_batch_size":8,"cuda_auto_batch":False,"cuda_vad_enabled":False,
                "cuda_vad_threshold":.8,"cuda_vad_min_silence_ms":500,"cuda_vad_speech_pad_ms":300,"cuda_vad_min_speech_ms":120,
                "cuda_language_detection_threshold":.65,"cuda_language_detection_segments":4,
                "cuda_hallucination_silence_threshold":1.7,"cuda_batch_checkpoint_enabled":False,"cuda_multilingual":True,
                "cuda_encoder_retry_enabled":True,"cuda_idle_unload_seconds":30,"cuda_repetition_penalty":1.1,"cuda_no_repeat_ngram_size":4,
                "cuda_hotwords":" 人物名,术语 ","cuda_initial_prompt":"本视频关于电子设备","cuda_retry_low_confidence":False,"cuda_retry_beam_size":5,
                "openvino_device":" CPU ","openvino_num_beams":3,"openvino_max_new_tokens":768,"openvino_vad_enabled":False,
                "openvino_vad_threshold":.65,"model_download_proxy":"proxy.example.invalid:7890",
                "external_whisper_base_url":" whisper.example.invalid/// ","external_whisper_model":" whisper-batch ",
                "external_whisper_api_key":"　"+SECRET+"　","external_whisper_batch_size":3,"external_whisper_max_concurrency":2,
                "external_whisper_vad_enabled":False,"external_whisper_vad_threshold":.8,"external_whisper_min_silence_ms":850,
                "external_whisper_speech_pad_ms":0,"external_whisper_condition_on_previous_text":False,
                "external_whisper_max_segment_seconds":9.5,"external_whisper_max_segment_chars":75,
                "groq_whisper_model":"whisper-large-v3-turbo","groq_whisper_api_key":SECRET,
                "cloudflare_workers_ai_account_id":" test-account ","cloudflare_workers_ai_model":" cf-model ",
                "cloudflare_workers_ai_api_key":SECRET},200),
              (None,{},200),(BASE,{},200),(BASE,{"default_engine":None,"external_whisper_api_key":None,"unknown":None},200),
              (BASE,{"default_engine":"","default_model":"　","default_language":"","openvino_device":" ","cuda_hotwords":"","cuda_initial_prompt":"",
                "external_whisper_model":" ","external_whisper_base_url":"","external_whisper_api_key":"　",
                "groq_whisper_api_key":"","groq_whisper_model":"","cloudflare_workers_ai_api_key":" ",
                "cloudflare_workers_ai_account_id":"","cloudflare_workers_ai_model":""},200),
              (["legacy"],{"default_engine":"mock"},200),
              ({"external_whisper":[],"groq_whisper":False,"cloudflare_workers_ai":"x"},
               {"external_whisper_speech_pad_ms":0,"groq_whisper_api_key":SECRET,"cloudflare_workers_ai_model":"x"},200),
              (BASE,b'{"default_engine":"invalid","default_engine":"mock","external_whisper_api_key":null,"external_whisper_api_key":"'+SECRET.encode()+b'"}',200),
              (BASE,b'{"unknown":true,"unknown":null,"default_engine":"mock"}',200),
              (BASE,[],400),(BASE,{"unknown":1},400),
              (BASE,{"default_engine":5},400),(BASE,{"default_engine":"faster-whisper"},400),
              (BASE,{"cuda_compute_type":" float16 "},400),(BASE,{"cuda_batch_size":3},400),
              (BASE,{"cuda_batch_size":4.0},400),(BASE,{"cuda_idle_unload_seconds":3},400),
              (BASE,{"cuda_idle_unload_seconds":30.5},400),(BASE,{"cuda_vad_enabled":"true"},400),
              (BASE,{"cuda_device_index":1},400),(BASE,{"cuda_vad_threshold":"0.5"},400),
              (BASE,{"cuda_vad_threshold":9},400),(BASE,{"cuda_hotwords":True},400),
              (BASE,{"cuda_hotwords":"字"*501},400),(BASE,{"cuda_initial_prompt":"字"*1001},400),
              (BASE,{"default_language":False},400),(BASE,{"model_download_proxy":"x"*2049},400),
              (BASE,{"openvino_vad_enabled":"false"},400),(BASE,{"openvino_num_beams":2.0},400),
              (BASE,{"openvino_max_new_tokens":4097},400),(BASE,{"external_whisper_model":{}},400),
              (BASE,{"external_whisper_base_url":7},400),(BASE,{"external_whisper_batch_size":33},400),
              (BASE,{"external_whisper_max_concurrency":2.1},400),(BASE,{"external_whisper_vad_enabled":0},400),
              (BASE,{"external_whisper_api_key":5},400),(BASE,{"external_whisper_api_key":"字"*4097},400),
              (BASE,{"groq_whisper_model":" whisper-large-v3"},400),(BASE,{"groq_whisper_model":" "},400),
              (BASE,{"groq_whisper_api_key":[]},400),(BASE,{"cloudflare_workers_ai_account_id":7},400),
              (BASE,{"cloudflare_workers_ai_api_key":False},400),
              (BASE,{"default_engine":"mock","external_whisper_api_key":SECRET,"unknown":"reject-all"},400),
              (BASE,{"unknown":1,"cuda_batch_size":3},400),
            ]
            for gate in ("false","true"):
                write.gate=gate
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db))
                    instances.append(read.service(binary,root,db))
                selected=tests if gate=="true" else tests[:4]+tests[9:11]
                for i,(base,payload,expected) in enumerate(selected):
                    if gate=="false":expected=409
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        seed(base);before=snapshot()
                        a=call(instances[ri][2],prefix,headers,payload);arow=snapshot()
                        seed(base);b=call(instances[ci][2],prefix,headers,payload);brow=snapshot()
                        assert a[0]==b[0]==expected,(gate,i,a,b)
                        assert a==b,(gate,i,a,b)
                        assert arow==brow,(gate,i,"DB mismatch")
                        assert SECRET not in repr(a) and SECRET not in repr(b)
                        assert "api_key_enc" not in repr(a) and "api_key_enc" not in repr(b)
                        if expected==200:
                            assert arow["version"]==2 and arow["unchanged"] is False
                            if i==0:
                                assert arow["v"]["external_whisper"]["api_key_enc"]=="dbplain:v1:"+SECRET
                                assert arow["v"]["external_whisper"]["unknown"]==2
                                assert arow["v"]["preserved_unknown"]=={"value":1}
                                assert arow["v"]["external_whisper"]["base_url"]=="https://whisper.example.invalid/v1"
                                assert a[1]["external_whisper_api_key_set"]
                            if i==4:
                                assert all("api_key_enc" not in arow["v"][k] for k in ("external_whisper","groq_whisper","cloudflare_workers_ai"))
                            follow=read.call(instances[ci][2],prefix+P,headers)
                            assert follow==b
                        else: assert before==arow
                    print("PASS",gate,i,expected,flush=True)
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    seed(BASE);before=snapshot()
                    for i in (ri,ci):
                        for payload,media,status in ((b'{',"application/json",400),({"default_engine":"mock"},None,415)):
                            assert call(instances[i][2],prefix,headers,payload,media)[0]==status
                        assert call(instances[i][2],prefix,{},{"default_engine":"mock"})[0]==401
                        if not prefix:
                            assert call(instances[i][2],prefix,{"x-videoroll-internal-token":"wrong"},{"default_engine":"mock"})[0]==403
                        assert before==snapshot()
                    if gate=="true":
                        rows=[]
                        for i in (ri,ci):
                            seed(BASE)
                            with ThreadPoolExecutor(max_workers=2) as pool:
                                responses=list(pool.map(lambda v: call(instances[i][2],prefix,headers,v),
                                 [{"cuda_num_beams":7},{"external_whisper_max_concurrency":6}]))
                            assert all(r[0]==200 for r in responses)
                            row=snapshot();assert row["v"]["cuda_num_beams"]==7 and row["v"]["external_whisper"]["max_concurrency"]==6
                            rows.append(row)
                        assert rows[0]==rows[1]
                for instance in reversed(instances):fixture.stop(instance)
                instances.clear()
            print("PASS",len(tests),"enabled cases, six disabled and repeated/concurrent auth checks on both entries; exact DTO and row/version")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
