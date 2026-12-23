#!/usr/bin/env python3
"""Actual Rust/C ASR settings GET, per-engine defaults and environment fallback."""
import json
import pathlib
import subprocess
import tempfile
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
P="/subtitle/asr/settings"
SECRET="synthetic-ASR-key-never-serialize"
original_env=fixture.env_for
extra={}
def env_for(root,db):
    return dict(original_env(root,db),**extra)
fixture.env_for=env_for
def seed(v):
    if v is None:
        fixture.sql("DELETE FROM app_settings WHERE key='subtitle.asr'")
    else:
        encoded=json.dumps(v,ensure_ascii=False).replace("'","''")
        fixture.sql(f"""INSERT INTO app_settings(key,value_json,version)
        VALUES('subtitle.asr','{encoded}'::jsonb,9)
        ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=EXCLUDED.version""")
def snapshot():
    return fixture.sql("SELECT to_jsonb(a)::text FROM app_settings a WHERE key='subtitle.asr'")
def main():
    global extra
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-asr-settings-read-diff-") as tmp:
            root=pathlib.Path(tmp)
            filled={
              "default_engine":"openvino","default_language":"　zh　","default_model":"local",
              "cuda_device_index":2,"cuda_compute_type":"int8_float16","cuda_num_beams":3,"cuda_batch_size":8,
              "cuda_auto_batch":False,"cuda_vad_enabled":False,"cuda_vad_threshold":.8,
              "cuda_vad_min_silence_ms":500,"cuda_vad_speech_pad_ms":300,"cuda_vad_min_speech_ms":120,
              "cuda_language_detection_threshold":.65,"cuda_language_detection_segments":4,
              "cuda_hallucination_silence_threshold":1.7,"cuda_batch_checkpoint_enabled":False,
              "cuda_multilingual":True,"cuda_encoder_retry_enabled":True,"cuda_idle_unload_seconds":30,
              "cuda_repetition_penalty":1.1,"cuda_no_repeat_ngram_size":4,"cuda_hotwords":" 人物名,术语 ",
              "cuda_initial_prompt":"本视频关于电子设备","cuda_retry_low_confidence":False,"cuda_retry_beam_size":5,
              "openvino_device":"GPU.0","openvino_num_beams":3,"openvino_max_new_tokens":768,
              "openvino_vad_enabled":False,"openvino_vad_threshold":.65,"model_download_proxy":"proxy.example.invalid:7890",
              "external_whisper":{"base_url":"https://whisper.example.invalid","model":"whisper-batch","api_key_enc":SECRET,
                "batch_size":3,"max_concurrency":2,"vad_enabled":False,"vad_threshold":.8,"min_silence_ms":850,
                "speech_pad_ms":120,"condition_on_previous_text":False,"max_segment_seconds":9.5,"max_segment_chars":75},
              "groq_whisper":{"model":"whisper-large-v3","api_key_enc":SECRET},
              "cloudflare_workers_ai":{"account_id":"test-account","model":"@cf/openai/whisper-large-v3-turbo","api_key_enc":SECRET},
              "external_whisper_api_key":SECRET,"unknown":SECRET}
            cases=[
              None,[],{},filled,
              {"default_engine":"faster-whisper","default_model":"retired"},
              {"default_engine":"unknown","default_model":"retained"},
              *[{"default_engine":x} for x in ("mock","openvino","cuda-whisper","auto-local","external-whisper","groq-whisper","cloudflare-workers-ai")],
              {"default_engine":"groq-whisper","default_model":"invalid"},
              {"default_engine":"groq-whisper","default_model":"whisper-large-v3"},
              {"default_language":[], "default_model":False,"cuda_compute_type":7,"cuda_auto_batch":"false",
               "cuda_batch_size":3,"cuda_idle_unload_seconds":14,"cuda_vad_speech_pad_ms":0,
               "cuda_vad_min_silence_ms":-1,"cuda_num_beams":99,"cuda_vad_threshold":9,"cuda_language_detection_threshold":.01,
               "cuda_language_detection_segments":0,"cuda_hallucination_silence_threshold":0,
               "cuda_repetition_penalty":.1,"cuda_retry_beam_size":2,"openvino_vad_threshold":1.5,
               "openvino_num_beams":999,"openvino_max_new_tokens":9999,"openvino_vad_enabled":None,
               "external_whisper":{"speech_pad_ms":0,"batch_size":99,"max_concurrency":-1,"vad_threshold":0,
                "max_segment_seconds":99,"max_segment_chars":5,"api_key_enc":7},"groq_whisper":[],"cloudflare_workers_ai":17},
              {"default_engine":"auto-local","cuda_batch_size":7,"cuda_idle_unload_seconds":999,"cuda_hotwords":"字"*501,
               "cuda_initial_prompt":"文"*1001,"model_download_proxy":"k"*2049,
               "external_whisper":{"base_url":"  host.invalid:9000///  ","model":"m"*257},
               "groq_whisper":{"model":"g"*257},"cloudflare_workers_ai":{"account_id":"a"*129,"model":"c"*257}},
              {"default_engine":"openvino","openvino_vad_threshold":0,"external_whisper":{"base_url":"https://api.invalid/path///"}},
              {"external_whisper":{"base_url":"　","api_key_enc":""},"groq_whisper":{"api_key_enc":" "}},
            ]
            env_cases=[{},{"SUBTITLE_ASR_ENGINE":"faster-whisper",
                "SUBTITLE_CUDA_WHISPER_MODEL":"env-cuda","SUBTITLE_WHISPER_MODEL":"env-mock",
                "SUBTITLE_OPENVINO_MODEL":"env-ov","SUBTITLE_OPENVINO_DEVICE":"CPU",
                "SUBTITLE_OPENVINO_NUM_BEAMS":"7","SUBTITLE_OPENVINO_MAX_NEW_TOKENS":"invalid",
                "SUBTITLE_OPENVINO_VAD_ENABLED":"OFF","SUBTITLE_OPENVINO_VAD_THRESHOLD":"1.25",
                "SUBTITLE_EXTERNAL_WHISPER_BASE_URL":"env.invalid:9999","SUBTITLE_EXTERNAL_WHISPER_MODEL":"env-ext",
                "SUBTITLE_EXTERNAL_WHISPER_API_KEY":SECRET,"SUBTITLE_EXTERNAL_WHISPER_BATCH_SIZE":"8",
                "SUBTITLE_EXTERNAL_WHISPER_MAX_CONCURRENCY":"3","SUBTITLE_EXTERNAL_WHISPER_VAD_ENABLED":"yes",
                "SUBTITLE_EXTERNAL_WHISPER_VAD_THRESHOLD":"0.72","SUBTITLE_EXTERNAL_WHISPER_MIN_SILENCE_MS":"99",
                "SUBTITLE_EXTERNAL_WHISPER_SPEECH_PAD_MS":"0","SUBTITLE_EXTERNAL_WHISPER_CONDITION_ON_PREVIOUS_TEXT":"false",
                "SUBTITLE_EXTERNAL_WHISPER_MAX_SEGMENT_SECONDS":"19.5","SUBTITLE_EXTERNAL_WHISPER_MAX_SEGMENT_CHARS":"99",
                "SUBTITLE_GROQ_WHISPER_MODEL":"whisper-large-v3","SUBTITLE_GROQ_WHISPER_API_KEY":SECRET,
                "SUBTITLE_CLOUDFLARE_MODEL":"env-cf","SUBTITLE_CLOUDFLARE_ACCOUNT_ID":"env-account",
                "SUBTITLE_CLOUDFLARE_API_KEY":SECRET}]
            total=0
            for ei,extra in enumerate(env_cases):
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db))
                    instances.append(read.service(binary,root,db))
                for i,v in enumerate(cases):
                    seed(v);before=snapshot()
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        a=read.call(instances[ri][2],prefix+P,headers)
                        b=read.call(instances[ci][2],prefix+P,headers)
                        assert a[0]==b[0]==200,(ei,i,a,b)
                        assert a==b,(ei,i,{k:(a[1].get(k),b[1].get(k)) for k in a[1] if a[1].get(k)!=b[1].get(k)})
                        assert SECRET not in repr(a) and SECRET not in repr(b)
                        assert "api_key_enc" not in repr(a)
                        if i==3:assert a[1]["external_whisper_api_key_set"] and a[1]["groq_whisper_api_key_set"] and a[1]["cloudflare_workers_ai_api_key_set"]
                        if i==4:assert a[1]["default_model"]==("env-cuda" if ei else "large-v3")
                    assert before==snapshot()
                    total+=1
                    print("PASS",ei,i,flush=True)
                for i in (0,2): assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
                for i in (1,3):
                    assert read.call(instances[i][2],P,{})[0]==401
                    assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
                for instance in reversed(instances):fixture.stop(instance)
                instances.clear()
            print("PASS",total,"actual dual-entry ASR settings case-env pairs; exact JSON, secret flags, unchanged DB")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
