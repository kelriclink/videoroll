#!/usr/bin/env python3
"""Strict private GET DTO type parity for both ASR settings projections."""
import json
import pathlib
import subprocess
import tempfile

import source_recovery_differential as fixture
import subtitle_dictionary_differential as read

PATHS = ("/subtitle/asr/settings", "/subtitle/settings")
ORIGINAL_ENV = fixture.env_for
EXTRA = {}


def env_for(root, db):
    # No real environment credentials, model paths or inference processes.
    return dict(ORIGINAL_ENV(root,db), **{
        "VIDEOROLL_V2_CUDA_ASR_PYTHON":str(root/"absent-python"),
        "VIDEOROLL_V2_CUDA_ASR_BRIDGE":str(root/"absent-bridge"),
        "SUBTITLE_WHISPER_CPU_THREADS":"2",
        **EXTRA,
    })


def seed(v):
    fixture.sql(f"""INSERT INTO app_settings(key,value_json,version)
        VALUES('subtitle.asr',{fixture.literal(json.dumps(v))}::jsonb,5)
        ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=EXCLUDED.version""")


def snapshot():
    return fixture.sql("SELECT to_jsonb(a)::text FROM app_settings a WHERE key='subtitle.asr'")


def main():
    global EXTRA
    instances = []
    fixture.env_for = env_for
    try:
        db = fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-asr-get-real-wire-") as tmp:
            root = pathlib.Path(tmp)
            rows = (
                ({}, {"cuda_hallucination_silence_threshold":2.0,
                       "cuda_repetition_penalty":1.0, "external_whisper_max_segment_seconds":12.0}),
                ({"cuda_hallucination_silence_threshold":8,"cuda_repetition_penalty":0.5,
                  "external_whisper":{"max_segment_seconds":0.5,"vad_threshold":0.625}},
                 {"cuda_hallucination_silence_threshold":5.0,"cuda_repetition_penalty":1.0,
                  "external_whisper_max_segment_seconds":1.0,"external_whisper_vad_threshold":0.625}),
                ({"cuda_hallucination_silence_threshold":1.25,"cuda_repetition_penalty":1.5,
                  "openvino_vad_threshold":0.625,"external_whisper":{"max_segment_seconds":9.5},
                  "cuda_num_beams":3},
                 {"cuda_hallucination_silence_threshold":1.25,"cuda_repetition_penalty":1.5,
                  "openvino_vad_threshold":0.625,"external_whisper_max_segment_seconds":9.5,
                  "cuda_num_beams":3}),
                # The historical OpenVINO correction bypasses clamp for
                # explicit out-of-range values and returns the env fallback.
                ({"openvino_vad_threshold":2},
                 {"external_whisper_max_segment_seconds":12.0}),
            )
            variants = (
                ({}, 0.5, 0.5, 12.0),
                ({"SUBTITLE_OPENVINO_VAD_THRESHOLD":"-0"}, -0.0, 0.5, 12.0),
                ({"SUBTITLE_OPENVINO_VAD_THRESHOLD":"NaN",
                  "SUBTITLE_EXTERNAL_WHISPER_VAD_THRESHOLD":"NaN",
                  "SUBTITLE_EXTERNAL_WHISPER_MAX_SEGMENT_SECONDS":"-inf"}, None,None,1.0),
                ({"SUBTITLE_OPENVINO_VAD_THRESHOLD":"inf",
                  "SUBTITLE_EXTERNAL_WHISPER_VAD_THRESHOLD":"inf",
                  "SUBTITLE_EXTERNAL_WHISPER_MAX_SEGMENT_SECONDS":"inf"}, None,0.95,30.0),
            )
            count=0
            for extra, threshold, ext_vad, ext_segment in variants:
                EXTRA = extra
                for binary in (fixture.RUST, fixture.C):
                    instances.append(fixture.start(binary,root,db))
                    instances.append(read.service(binary,root,db))
                for index,(data,expected) in enumerate(rows):
                    seed(data)
                    before=snapshot()
                    want=dict(expected)
                    if index==3:
                        want["openvino_vad_threshold"]=threshold
                    if "external_whisper" not in data:
                        want["external_whisper_vad_threshold"]=ext_vad
                        want["external_whisper_max_segment_seconds"]=ext_segment
                    for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                        for path in PATHS:
                            a,b=[read.call(instances[i][2],prefix+path,headers) for i in (ri,ci)]
                            assert a[0]==b[0]==200,(extra,index,path,a,b)
                            assert read.wire_equal(a[1],b[1]), (
                                extra,index,path,{k:(a[1].get(k),b[1].get(k)) for k in a[1]
                                    if not read.wire_equal(a[1].get(k),b[1].get(k))})
                            for key,value in want.items():
                                if key in a[1]:assert read.wire_equal(a[1][key],value),(extra,index,key,a[1][key],value)
                            assert type(a[1]["external_whisper_batch_size"]) is int
                            assert type(a[1]["external_whisper_vad_enabled"]) is bool
                            count+=1
                    assert snapshot()==before
                for ri,ci,prefix in ((0,2,"/api/v1"),(1,3,"")):
                    for path in PATHS:
                        for i in (ri,ci):
                            assert read.call(instances[i][2],prefix+path,{})[0]==401
                for inst in reversed(instances):
                    fixture.stop(inst)
                instances.clear()
            print(f"PASS {count} actual Rust/C ASR GET strict type comparisons: ordinary integral f64, signed zero, null, finite fraction; unchanged rows")
    finally:
        fixture.env_for = ORIGINAL_ENV
        for inst in reversed(instances):
            fixture.stop(inst)
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)


if __name__=="__main__":
    main()
