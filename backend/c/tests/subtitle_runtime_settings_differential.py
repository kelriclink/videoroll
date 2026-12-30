#!/usr/bin/env python3
"""Actual Rust/C legacy subtitle runtime settings without executing any inference."""
import json
import os
import pathlib
import subprocess
import tempfile
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
P="/subtitle/settings"
SECRET="synthetic-runtime-secret-not-real"
original_env=fixture.env_for
extra={}
def env_for(root,db):
    return dict(original_env(root,db),**extra)
fixture.env_for=env_for
def seed(v):
    fixture.sql("DELETE FROM app_settings WHERE key='subtitle.asr'")
    if v is not None:
        encoded=json.dumps(v,ensure_ascii=False).replace("'","''")
        fixture.sql(f"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.asr','{encoded}'::jsonb,5)")
def snapshot():
    return fixture.sql("SELECT to_jsonb(a)::text FROM app_settings a WHERE key='subtitle.asr'")
def main():
    global extra
    instances=[]
    affinity=os.sched_getaffinity(0)
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-subtitle-runtime-read-diff-") as tmp:
            root=pathlib.Path(tmp)
            fake_python=root/"fixture-python"
            fake_bridge=root/"fixture-bridge"
            # Non-executable contents. Only stat may be used: never run them.
            fake_python.write_text("not an inference executable")
            fake_bridge.write_text("not an inference bridge")
            linked=root/"fixture-link"
            linked.symlink_to(fake_bridge)
            absent=root/"missing"
            # The C backend checks its own bundled executable and runtime library.
            ov=root/"openvino"
            lib=ov/"runtime/lib/intel64/libopenvino_genai_c.so"
            lib.parent.mkdir(parents=True)
            lib.touch()
            cases=[None,{},[],{"default_engine":"faster-whisper","default_model":"old"},
               {"default_engine":"external-whisper","openvino_device":" GPU.0　","openvino_num_beams":6,
                "openvino_max_new_tokens":1234,"openvino_vad_enabled":False,"openvino_vad_threshold":.7,
                "external_whisper":{"base_url":"　test.invalid:8000/// ","model":"ext","api_key_enc":SECRET,
                 "batch_size":4,"vad_enabled":False,"vad_threshold":.8,"min_silence_ms":1234,"speech_pad_ms":0,
                 "condition_on_previous_text":False,"max_segment_seconds":8.5,"max_segment_chars":80},
                "groq_whisper":{"model":"whisper-large-v3","api_key_enc":SECRET},
                "cloudflare_workers_ai":{"account_id":"fixture","model":"fixture-whisper","api_key_enc":SECRET}},
               {"default_engine":"groq-whisper","openvino_num_beams":0,"openvino_vad_threshold":55,
                "external_whisper":{"base_url":"https://x.invalid/path///","api_key_enc":False},"groq_whisper":[]}]
            variants=[
                ({"VIDEOROLL_V2_CUDA_ASR_PYTHON":str(absent),"VIDEOROLL_V2_CUDA_ASR_BRIDGE":str(absent)},affinity,False,False),
                ({"VIDEOROLL_V2_CUDA_ASR_PYTHON":str(fake_python),"VIDEOROLL_V2_CUDA_ASR_BRIDGE":str(linked),
                  "VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE":"","SUBTITLE_WHISPER_CPU_THREADS":"0","SUBTITLE_WHISPER_NUM_WORKERS":"-2",
                  "SUBTITLE_WHISPER_MODEL":"fixture-model","SUBTITLE_WHISPER_MODEL_DIR":"/fixture/model-root",
                  "SUBTITLE_WHISPER_DEVICE":"fixture-cpu","SUBTITLE_WHISPER_COMPUTE_TYPE":"fixture-int8",
                  "SUBTITLE_OPENVINO_MODEL":"fixture-ov","SUBTITLE_OPENVINO_VAD_THRESHOLD":"0.9",
                  "SUBTITLE_EXTERNAL_WHISPER_API_KEY":SECRET},set(sorted(affinity)[:2]),True,True),
                ({"VIDEOROLL_V2_CUDA_ASR_PYTHON":str(root),"VIDEOROLL_V2_CUDA_ASR_BRIDGE":str(fake_bridge),
                  "VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE":str(absent),"SUBTITLE_WHISPER_CPU_THREADS":"7","SUBTITLE_WHISPER_NUM_WORKERS":"3"},
                  set(sorted(affinity)[:1]),True,False),
                ({"VIDEOROLL_V2_CUDA_ASR_PYTHON":str(fake_python),"VIDEOROLL_V2_CUDA_ASR_BRIDGE":str(absent),
                  "SUBTITLE_WHISPER_CPU_THREADS":" 2","SUBTITLE_WHISPER_NUM_WORKERS":"invalid"},affinity,False,False),
            ]
            total=0
            for vi,(extra,mask,openvino,cuda) in enumerate(variants):
                extra["VIDEOROLL_V2_OPENVINO_RUNTIME"]=str(ov if openvino else absent)
                os.sched_setaffinity(0,mask)
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db))
                    instances.append(read.service(binary,root,db))
                os.sched_setaffinity(0,affinity)
                for ci,value in enumerate(cases):
                    seed(value);before=snapshot()
                    for ri,ci2,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        a=read.call(instances[ri][2],prefix+P,headers)
                        b=read.call(instances[ci2][2],prefix+P,headers)
                        assert a[0]==b[0]==200,(vi,ci,a,b)
                        assert a==b,(vi,ci,{k:(a[1].get(k),b[1].get(k)) for k in a[1] if a[1].get(k)!=b[1].get(k)})
                        assert len(a[1])==34 and a[1]["faster_whisper_installed"] is False
                        assert a[1]["openvino_installed"] is openvino and a[1]["cuda_asr_installed"] is cuda
                        assert SECRET not in repr(a) and SECRET not in repr(b)
                        assert "default_model" not in a[1] and "external_whisper_max_concurrency" not in a[1]
                        if vi==2: assert a[1]["whisper_cpu_threads_effective"]==7 and a[1]["whisper_num_workers_effective"]==3
                        elif vi==1: assert 1<=a[1]["whisper_cpu_threads_effective"]<=len(mask)
                    assert before==snapshot()
                    total+=1;print("PASS",vi,ci,flush=True)
                for i in (0,2): assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
                for i in (1,3):
                    assert read.call(instances[i][2],P,{})[0]==401
                    assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
                for instance in reversed(instances):fixture.stop(instance)
                instances.clear()
            print("PASS",total,"actual dual-entry runtime settings env/affinity cases, exact JSON, auth, unused synthetic runtime files and DB unchanged")
    finally:
        os.sched_setaffinity(0,affinity)
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
