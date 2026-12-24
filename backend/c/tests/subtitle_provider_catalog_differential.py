#!/usr/bin/env python3
"""Actual isolated Rust/C provider public catalog, safe redaction and validation."""
import json
import pathlib
import subprocess
import tempfile
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read

P="/subtitle/translate/model-providers"
SECRET="synthetic-secret-not-a-real-credential-should-not-appear"
base={"id":"test","name":"测试服务","base_url":"https://example.invalid/v1",
      "api_key_enc":SECRET,"api_key":SECRET,"unknown":SECRET,
      "models":[{"id":"　model-large  ","context_window":131072,
                  "max_output_tokens":8192,"temperature":.75,"enable_thinking":True,
                  "reasoning_effort":"high","reasoning_format":"raw","openai_reasoning_effort":"low",
                  "fast_mode":True,"agent_stream":False,"secret":SECRET}],
      "timeout_seconds":120,"max_retries":2}
def changed(**patch):
    return dict(base,**patch)
def model(**patch):
    return changed(models=[dict(base["models"][0],**patch)])
def seed(translate,provider):
    fixture.sql("DELETE FROM app_settings WHERE key IN ('subtitle.translate','subtitle.model_providers')")
    for name,value in (("subtitle.translate",translate),("subtitle.model_providers",provider)):
        if value is not None:
            fixture.sql(f"INSERT INTO app_settings(key,value_json) VALUES({fixture.literal(name)},"
                        f"{fixture.literal(json.dumps(value,ensure_ascii=False))}::jsonb)")
def snapshot():
    return fixture.sql("SELECT COALESCE(jsonb_agg(to_jsonb(s) ORDER BY key),'[]')::text FROM app_settings s "
                       "WHERE key IN ('subtitle.translate','subtitle.model_providers')")
def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="v2-provider-catalog-diff-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            cases=[
              (None,None,200),
              (["legacy"],{"providers":None},200),
              ({"index_temperature":0.0,"index_max_tokens":0,"index_batch_size":"5","index_context_chars":-1,
                "index_timeout_seconds":0.0,"default_max_retries":0,"index_domain":"","index_glossary":"车轴",
                "index_instruction":"保留技术术语"},None,200),
              ({"index_temperature":1.2,"index_max_tokens":2048,"index_batch_size":5,"index_context_chars":7777,
                "index_timeout_seconds":45.5,"default_max_retries":6,"index_domain":"PCB","index_glossary":"PCB=电路板",
                "index_instruction":"保留术语"}, {"providers":[base]},200),
              (None,{"providers":[changed(id="empty-key",api_key_enc="",models=[]),
                                  changed(id="no-key",api_key_enc=17,api_type="",timeout_seconds=0,max_retries=0,
                                          models=[{"id":"x","temperature":None}])]},200),
              (None,{"providers":[{k:v for k,v in base.items() if k!="models"}]},200),
              (None,{"providers":[model(temperature="legacy-string",context_window=None,max_output_tokens=None,
                                        enable_thinking=1,reasoning_effort="",reasoning_format=None,
                                        openai_reasoning_effort="",fast_mode=0,agent_stream=None)]},200),
              (None,{"providers":[model(context_window=9007199254740991,max_output_tokens=9007199254740990)]},200),
              (None,{"providers":[changed(id=" ",name=" ",base_url=" ",timeout_seconds=-1,max_retries=-1)]},200),
              # Built-in real fields have a typed f64 projection; the custom
              # timeout and opaque temperature Value remain integer/object.
              ({"index_temperature":1,"index_timeout_seconds":180},
               {"providers":[model(temperature=1),model(temperature={"legacy":[0,1.0]})]},200),
              ({"index_temperature":0,"index_timeout_seconds":0},None,200),
              ({"index_temperature":"1","index_timeout_seconds":False},None,200),
              ({"index_temperature":-1.0,"index_timeout_seconds":-180},None,200),
              ({"index_temperature":1.0,"index_timeout_seconds":180.0},None,200),
              ({"index_temperature":9007199254740993,"index_timeout_seconds":-9007199254740993},None,200),
              (None,{"providers":[dict(base,id="") ]},400),
              (None,{"providers":[dict(base,name=None)]},400),
              (None,{"providers":[dict(base,base_url="")]},400),
              (None,{"providers":[changed(models=None)]},400),
              (None,{"providers":[changed(models=[{"id":"model"}]*201)]},400),
              (None,{"providers":[model(id="　 ")]},400),
              (None,{"providers":[model(id="字"*86)]},400),
              (None,{"providers":[model(context_window=0)]},400),
              (None,{"providers":[model(context_window="100")]},400),
              (None,{"providers":[model(context_window=9007199254740992)]},400),
              (None,{"providers":[model(context_window=100,max_output_tokens=100)]},400),
              (None,{"providers":[model(context_window=100,max_output_tokens=101)]},400),
              (None,{"providers":[model(temperature=2.1)]},400),
              (None,{"providers":[model(temperature=-.1)]},400),
              (None,{"providers":[model(reasoning_effort="HIGH")]},400),
              (None,{"providers":[model(reasoning_format="bad")]},400),
              (None,{"providers":[changed(id=str(i),models=[]) for i in range(201)]},400),
            ]
            for i,(translate,provider,expected) in enumerate(cases):
                seed(translate,provider)
                before=snapshot()
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=read.call(instances[ri][2],prefix+P,headers)
                    b=read.call(instances[ci][2],prefix+P,headers)
                    assert a[0]==b[0]==expected,(i,a,b)
                    assert read.wire_equal(a[1],b[1]),(i,a,b)
                    assert SECRET not in repr(a) and SECRET not in repr(b)
                    assert "api_key_enc" not in repr(a) and "api_key_enc" not in repr(b)
                assert before==snapshot(),(i,"catalog changed stored settings")
                print("PASS",i,expected,flush=True)
            for translate in ({"index_temperature":1.7e308},{"index_timeout_seconds":1e-309}):
                seed(translate,{"providers":[base]})
                before=snapshot()
                for ci,prefix,headers in ((2,"/api/v1",read.API),(3,"",read.HEADER)):
                    reply=read.call(instances[ci][2],prefix+P,headers)
                    assert reply[0]==500 and SECRET not in repr(reply),reply
                assert before==snapshot()
            print("PASS two C-only unqualified extreme real holds, GET only",flush=True)
            seed(None,{"providers":[base]})
            before=snapshot()
            for i in (0,2):assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
            for i in (1,3):
                assert read.call(instances[i][2],P,{})[0]==401
                assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
            assert before==snapshot()
            print("PASS",len(cases),"catalog cases on API and standalone; exact JSON, auth, secrets never serialized, DB unchanged")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
