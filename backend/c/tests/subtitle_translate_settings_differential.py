#!/usr/bin/env python3
"""Actual Rust/C 65-field translate settings GET, no decrypted secrets."""
import json
import pathlib
import subprocess
import tempfile
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read

P="/subtitle/translate/settings"
SECRET="synthetic-test-key-never-serialize"
DEFAULTS=json.loads((pathlib.Path(__file__).resolve().parents[3]/"rust/src/translate_defaults_v1.json").read_text())
PROFILE={"translate_model_provider_id":"  local　","translate_model_id":" model "}
MODEL={"id":"model","temperature":0.6,"enable_thinking":True,"reasoning_effort":"high","reasoning_format":"raw"}
PROVIDER={"id":"local","api_key_enc":SECRET,"base_url":"http://example.invalid/v1","timeout_seconds":7,"max_retries":5,"api_type":"openai","models":[MODEL]}
def seed(raw,profile,catalog):
    data={"subtitle.translate":raw,"subtitle.auto_profile":profile,"subtitle.model_providers":catalog}
    for key,value in data.items():
        if value is None:
            fixture.sql(f"DELETE FROM app_settings WHERE key='{key}'")
        else:
            encoded=json.dumps(value,ensure_ascii=False).replace("'","''")
            fixture.sql(f"""INSERT INTO app_settings(key,value_json,version)
                VALUES('{key}','{encoded}'::jsonb,5)
                ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=EXCLUDED.version""")
def snapshot():
    return fixture.sql("SELECT jsonb_agg(to_jsonb(a) ORDER BY key)::text FROM app_settings a "
                       "WHERE key IN ('subtitle.translate','subtitle.auto_profile','subtitle.model_providers')")
def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-translate-read-diff-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            cases=[
              (None,None,None),
              ([],[],[]),
              ({"default_provider":"index_translate","default_target_lang":"fr","default_style":"technical",
                "summary_model_provider_id":"other","summary_model_id":"summary","index_domain":"电路",
                "index_glossary":"pcb=印制板","index_instruction":"保留术语","default_batch_size":35,
                "default_parallelism":6,"default_max_retries":3,"index_max_tokens":7200,"index_batch_size":9,
                "index_context_chars":12000,"rag_top_k":4,"rag_embedding_dimensions":3,"rag_dictionary_top_k":12,
                "rag_agent_parallelism":2,"rag_enabled":True,"rag_auto_discover_terms":True,"rag_auto_learn_terms":True,
                "rag_dictionary_enabled":False,"rag_dictionary_auto_promote":True,"rag_wiki_enabled":True,
                "rag_search_enabled":True,"rag_agent_skills_enabled":True,"rag_agent_user_skills_enabled":False,
                "rag_agent_builtin_skills_enabled":False,"default_enable_summary":False,
                "default_auto_shrink":False,"default_auto_recover":False,"default_merge_short_scenes":False,
                "default_resume_checkpoints":False,"default_share_memory":False,"rag_min_score":.8,
                "rag_dictionary_min_quality":.5,"rag_agent_timeout_seconds":5.5,"index_timeout_seconds":45.5,
                "index_temperature":.35,"rag_embedding_provider":"local","rag_embedding_model":"embed",
                "rag_embedding_model_dir":"/tmp/models","rag_embedding_device":"cpu","rag_search_url":"local",
                "rag_domain":"engineering"},None,None),
              ({"default_provider":False,"default_target_lang":42,"default_style":["legacy"],"index_domain":{},
                "index_glossary":"","summary_model_id":0,"rag_search_language":[],
                "default_batch_size":0,"default_parallelism":"5","default_max_retries":0,
                "rag_top_k":0,"rag_dictionary_top_k":0,"rag_agent_parallelism":-1,
                "rag_enabled":"true","default_enable_summary":None,"rag_min_score":0,"index_timeout_seconds":0,
                "index_temperature":{"legacy":"opaque"}},None,None),
              ({"rag_search_categories":"  General, general ,Code\n  工程　技术 ,  工程 技术 ",
                "rag_search_engines":"ÄBC,äbc, İ, i̇, Σ,σ",
                "rag_search_fallback_engines":"   ","rag_search_language":"　 zh-CN　",
                "rag_search_time_range":"  MONTH　","rag_search_safesearch":9,"rag_search_pageno":999},None,None),
              ({"rag_search_categories":",".join("x"+str(i) for i in range(25)),
                "rag_search_engines":"字"*90+"a,"+"字"*90+"b",
                "rag_search_fallback_engines":17,"rag_search_language":"文"*40,
                "rag_search_time_range":"week","rag_search_pageno":-1,"rag_search_safesearch":-1},None,None),
              ({"rag_search_categories":"","rag_search_engines":"","rag_search_fallback_engines":"",
                "rag_search_language":"","rag_search_safesearch":"2","rag_search_pageno":"9"},None,None),
              ({"rag_embedding_openai":{"api_key_enc":SECRET,"base_url":"　localhost:8000///　","timeout_seconds":6.5},
                "rag_embedding_timeout_seconds":9,"openai_api_key":SECRET,"openai":{"api_key_enc":SECRET},
                "openai_model":"retired","openai_base_url":"retired","openai_api_key_set":True},None,None),
              ({"rag_embedding_openai":{"api_key_enc":"","base_url":"https://host/path///","timeout_seconds":0},
                "rag_embedding_timeout_seconds":9},None,None),
              ({"rag_embedding_openai":{"api_key_enc":True,"base_url":44,"timeout_seconds":"bad"},
                "rag_embedding_timeout_seconds":9},None,None),
              ({"rag_embedding_openai":{"base_url":"   ","timeout_seconds":None},
                "rag_embedding_timeout_seconds":8},None,None),
              ({},PROFILE,{"providers":[PROVIDER]}),
              ({"index_temperature":0},PROFILE,{"providers":[{"id":"local","models":[{"id":"model"}]}]}),
              ({},PROFILE,{"providers":[{"id":"local","models":[]},PROVIDER]}),
              ({},PROFILE,{"providers":[dict(PROVIDER,models=[{"id":"other"}])]}),
              ({},{"translate_model_provider_id":"legacy","translate_model_id":"model"},{"providers":[PROVIDER]}),
              ({},{"translate_model_provider_id":"index_translate","translate_model_id":"Index-Translate-35B-A3B"},{"providers":[PROVIDER]}),
              ({},PROFILE,{"providers":"bad"}),
              # Typed real values in ordinary GET, with opaque exceptions.
              ({"rag_min_score":1,"rag_dictionary_min_quality":1,"rag_agent_timeout_seconds":120,
                "index_timeout_seconds":90,"rag_embedding_timeout_seconds":8,"index_temperature":1},None,None),
              ({"rag_min_score":0,"rag_dictionary_min_quality":0,"rag_agent_timeout_seconds":0,
                "index_timeout_seconds":0,"rag_embedding_timeout_seconds":0,"index_temperature":None},None,None),
              ({"rag_min_score":"bad","rag_dictionary_min_quality":True,"rag_agent_timeout_seconds":None,
                "index_timeout_seconds":False,"rag_embedding_openai":{"timeout_seconds":False},
                "rag_embedding_timeout_seconds":9.0,"index_temperature":0.0},None,None),
              ({"rag_embedding_openai":{"timeout_seconds":9},"rag_embedding_timeout_seconds":7},
               PROFILE,{"providers":[dict(PROVIDER,models=[dict(MODEL,temperature=1)])]}),
              ({"rag_embedding_openai":{"timeout_seconds":0},"rag_embedding_timeout_seconds":7},
               PROFILE,{"providers":[dict(PROVIDER,timeout_seconds=7.0,models=[dict(MODEL,temperature={"opaque":[1,1.0]})])]}),
              ({"rag_agent_timeout_seconds":9007199254740993,"index_timeout_seconds":-9007199254740993},None,None),
              ({},None,{"providers":[{}]*201}),
            ]
            for i,(raw,profile,catalog) in enumerate(cases):
                seed(raw,profile,catalog)
                before=snapshot(); expected=400 if i==len(cases)-1 else 200
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=read.call(instances[ri][2],prefix+P,headers)
                    b=read.call(instances[ci][2],prefix+P,headers)
                    assert a[0]==b[0]==expected,(i,a,b)
                    assert read.wire_equal(a[1],b[1]),(i,{k:(a[1].get(k),b[1].get(k)) for k in a[1] if not read.wire_equal(a[1].get(k),b[1].get(k))})
                    assert SECRET not in repr(a) and SECRET not in repr(b)
                    if expected==200: assert len(a[1])==65
                    if i==0: assert read.wire_equal(a[1],DEFAULTS)
                    if i==11: assert a[1]["openai_api_key_set"] and a[1]["openai_model"]=="model"
                    if i==12: assert a[1]["openai_base_url"] is None and a[1]["openai_temperature"] is None
                assert before==snapshot()
                print("PASS",i,expected,flush=True)
            # Each original SELECT deserializes a full Value before ignored
            # fields and provider selection are considered. Seed PostgreSQL
            # numeric/deep Values directly rather than via Python floats.
            entries=((0,2,"/api/v1",read.API),(1,3,"",read.HEADER))
            keys=("subtitle.translate","subtitle.auto_profile","subtitle.model_providers")
            error=(500,{"detail":"internal server error"})
            seed(None,None,None)
            baseline=read.call(instances[0][2],"/api/v1"+P,read.API)
            assert baseline[0]==200 and read.wire_equal(baseline[1],DEFAULTS)
            def put(key,expression):
                fixture.sql("INSERT INTO app_settings(key,value_json,version) VALUES('"+key+"',"+
                            expression+",7) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7")
            def paired(want,c_want=None):
                before=snapshot()
                for ri,ci,prefix,headers in entries:
                    a=read.call(instances[ri][2],prefix+P,headers)
                    b=read.call(instances[ci][2],prefix+P,headers)
                    expected=want if c_want is None else c_want
                    assert a[0]==want[0] and read.wire_equal(a[1],want[1]) and b[0]==expected[0] and read.wire_equal(b[1],expected[1]),(a,b,want,c_want)
                    assert SECRET not in repr(a) and SECRET not in repr(b)
                    assert before==snapshot()
            for key in keys:
                for expression in ("'null'::jsonb","'true'::jsonb","'42'::jsonb",
                                   "'\"text\"'::jsonb","'[]'::jsonb"):
                    put(key,expression);paired(baseline)
                for depth in (125,126,127,150):
                    put(key,"jsonb_build_object('ignored',(repeat('[',"+str(depth)+")||'0'||repeat(']',"+str(depth)+"))::jsonb)")
                    paired(error if depth>=127 else baseline)
                for number in ("1e309","-1e309"):
                    put(key,"jsonb_build_object('ignored',"+number+"::numeric)")
                    paired(error)
                for expression in ("jsonb_build_object('ignored',1.1e308::numeric)",
                                   "jsonb_build_object('ignored',-1.1e308::numeric)",
                                   "jsonb_build_object('ignored',repeat('x',4194304))"):
                    put(key,expression);paired(baseline,error)
                seed(None,None,None)
            # C-only selected subnormal hold; ignored number/default behavior
            # and the prior full Value bounds are independent of this guard.
            seed({"index_timeout_seconds":1e-309},None,None)
            before=snapshot()
            for _,ci,prefix,headers in entries:
                assert read.call(instances[ci][2],prefix+P,headers)==error
            assert before==snapshot()
            # Provider count is a business error only after all three
            # Values qualify (including the catalog's own ignored fields).
            seed({},PROFILE,{"providers":[{}]*201})
            too_many=read.call(instances[0][2],"/api/v1"+P,read.API)
            assert too_many==(400,{"detail":"invalid input: provider catalog exceeds configured limit"})
            paired(too_many)
            for key in keys:
                seed({},PROFILE,{"providers":[{}]*201})
                if key==keys[2]:
                    put(key,"jsonb_build_object('providers',(SELECT jsonb_agg('{}'::jsonb) FROM generate_series(1,201)),'ignored',1e309::numeric)")
                else:
                    put(key,"jsonb_build_object('ignored',1e309::numeric)")
                paired(error)
            print("PASS three complete GET Values, roots/depth/overflow/bounds and catalog precedence",flush=True)
            seed({},PROFILE,{"providers":[PROVIDER]});before=snapshot()
            for i in (0,2): assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
            for i in (1,3):
                assert read.call(instances[i][2],P,{})[0]==401
                assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
            assert before==snapshot()
            print("PASS",len(cases),"actual dual-entry translation settings cases, 65 defaults + selection, secrets redacted, DB unchanged")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
