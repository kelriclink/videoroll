#!/usr/bin/env python3
"""Actual Rust/C local pgvector runtime diagnostics, isolated PG18 only."""
import json
import pathlib
import subprocess
import tempfile
from uuid import uuid4
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_queue_async as async_test
P="/subtitle/embedding/runtime"
SECRET="synthetic-key-must-not-appear"
def seed_settings(value):
    data=json.dumps(value,ensure_ascii=False).replace("'","''")
    fixture.sql(f"""INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.translate','{data}',7)
        ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7""")
def seed_vectors():
    rows=[("target","[1,2,3]"),("target","[2,3,4]"),("provider:target","[1,0,0]"),
          ("older","[0,1,0]"),("target","[1,2]"),("target-extra","[1,2,3]"),("", "[1,2,3]"),("target",None)]
    values=[]
    for model,vector in rows:
        value="NULL" if vector is None else "'"+vector+"'::vector"
        values.append(f"('{uuid4()}','{model}',{value})")
    fixture.sql("INSERT INTO translation_knowledge_items(id,embedding_model,embedding) VALUES"+",".join(values))
def snapshot():
    return fixture.sql("""SELECT jsonb_build_object('settings',(SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a),
         'knowledge',(SELECT jsonb_agg(to_jsonb(k) ORDER BY id) FROM translation_knowledge_items k))::text""")
def main():
    instances=[]
    try:
        db=fixture.initialize()
        async_test.write.gate="false"
        with tempfile.TemporaryDirectory(prefix="vr-embedding-runtime-diff-") as tmp:
            root=pathlib.Path(tmp)
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            def paired(label,expected=None,detail_may_differ=False,check_state=True):
                before=snapshot() if check_state else None
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=read.call(instances[ri][2],prefix+P,headers)
                    b=read.call(instances[ci][2],prefix+P,headers)
                    assert a[0]==b[0]==200,(label,a,b)
                    if detail_may_differ:
                        ad=a[1].pop("detail");bd=b[1].pop("detail")
                        assert ad and bd and "unavailable" in bd
                    assert a==b,(label,a,b)
                    assert SECRET not in repr(a) and SECRET not in repr(b)
                    if expected:
                        for k,v in expected.items():assert a[1][k]==v,(label,k,a[1][k],v)
                if check_state: assert snapshot()==before
                print("PASS",label,flush=True)
            seed_settings({"rag_embedding_provider":"openai","rag_embedding_model":"target","rag_embedding_device":"cpu","rag_embedding_dimensions":3,
                           "rag_embedding_openai":{"api_key_enc":SECRET}})
            paired("empty original catalog",{"supported":True,"column_type":"vector","total_embeddings":0,"active_embeddings":0,"buckets":[],"search_mode":"exact_scan"})
            seed_vectors()
            paired("variable vector exact suffix match",{"total_embeddings":7,"active_embeddings":3,"hnsw_index_present":False,"configured_dimensions":3,"provider":"openai","model":"target","device":"cpu"})
            seed_settings({"rag_embedding_provider":"　local ","rag_embedding_model":"　target ","rag_embedding_device":" CPU　","rag_embedding_dimensions":2})
            paired("trim exact dimension",{"configured_dimensions":2,"active_embeddings":1,"provider":"local","model":"target","device":"CPU"})
            seed_settings({"rag_embedding_model":"　","rag_embedding_dimensions":3})
            paired("empty trimmed model matches any",{"active_embeddings":6,"model":""})
            seed_settings({"rag_embedding_provider":False,"rag_embedding_model":[],"rag_embedding_device":17,"rag_embedding_dimensions":-2})
            paired("malformed config projected like Rust",{"provider":"","model":"","device":"","configured_dimensions":1,"active_embeddings":0})
            seed_settings({"rag_embedding_model":"target","rag_embedding_dimensions":0})
            paired("zero uses original default",{"configured_dimensions":1536,"active_embeddings":0})
            # Unselected provider catalog is irrelevant to base embedding config.
            fixture.sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.model_providers',jsonb_build_object('providers',(SELECT jsonb_agg('{}'::jsonb) FROM generate_series(1,201))),1)")
            seed_settings({"rag_embedding_model":"target","rag_embedding_dimensions":3})
            paired("oversized unrelated catalog has no effect",{"active_embeddings":3})
            fixture.sql("CREATE INDEX fixture_embed_expression ON translation_knowledge_items USING hnsw ((embedding::vector(3)) vector_cosine_ops) WHERE vector_dims(embedding)=3")
            paired("expression HNSW on variable column not usable",{"hnsw_index_present":True,"hnsw_usable_for_current_query":False,"search_mode":"exact_scan"})
            fixture.sql("DROP INDEX fixture_embed_expression;DELETE FROM translation_knowledge_items WHERE vector_dims(embedding)=2;"
                        "ALTER TABLE translation_knowledge_items ALTER COLUMN embedding TYPE vector(3) USING embedding::vector(3);"
                        "CREATE INDEX fixture_embed_fixed ON translation_knowledge_items USING hnsw (embedding vector_cosine_ops)")
            paired("fixed dimension HNSW usable",{"column_type":"vector(3)","active_embeddings":3,"total_embeddings":6,"hnsw_index_present":True,"hnsw_usable_for_current_query":True,"search_mode":"hnsw","detail":""})
            seed_settings({"rag_embedding_model":"target","rag_embedding_dimensions":4})
            paired("fixed dimension mismatch",{"hnsw_index_present":True,"hnsw_usable_for_current_query":False,"search_mode":"exact_scan","active_embeddings":0})
            fixture.sql("DROP INDEX fixture_embed_fixed")
            paired("fixed vector no HNSW",{"hnsw_index_present":False,"search_mode":"exact_scan","hnsw_usable_for_current_query":False})
            fixture.sql("ALTER TABLE translation_knowledge_items ALTER COLUMN embedding TYPE text USING embedding::text")
            paired("unexpected database type sanitized detail",{"supported":False,"search_mode":"unavailable"},detail_may_differ=True)
            fixture.sql("ALTER TABLE translation_knowledge_items ALTER COLUMN embedding TYPE vector(3) USING embedding::vector(3)")
            # Schema failures, only disposable test DB, with exact known static messages.
            fixture.sql("ALTER TABLE translation_knowledge_items RENAME COLUMN embedding TO fixture_embed")
            paired("missing column",{"supported":False,"search_mode":"unavailable"})
            fixture.sql("ALTER TABLE translation_knowledge_items RENAME COLUMN fixture_embed TO embedding;ALTER TABLE translation_knowledge_items RENAME TO fixture_missing_knowledge")
            paired("missing table",{"supported":False,"search_mode":"unavailable"},check_state=False)
            fixture.sql("ALTER TABLE fixture_missing_knowledge RENAME TO translation_knowledge_items")
            # Hold actual table lock; C diagnostic must not stall health and
            # returns sanitized unavailable DTO under its scoped timeout.
            for i,prefix,headers in ((2,"/api/v1",read.API),(3,"",read.HEADER)):
                port=instances[i][2]
                with ThreadPoolExecutor(max_workers=1) as pool:
                    with async_test.locked("translation_knowledge_items"):
                        future=pool.submit(read.call,port,prefix+P,headers)
                        async_test.wait_for(lambda:async_test.waiting("WITH buckets AS"))
                        async_test.health(port)
                        status,value=future.result(timeout=6)
                        assert status==200 and value["supported"] is False and value["search_mode"]=="unavailable"
                    assert read.call(port,prefix+P,headers)[1]["supported"] is True
            print("PASS scoped aggregate lock timeout/off-loop health and recovery",flush=True)
            # Missing extension path; no live extension installation or model.
            fixture.sql("DROP EXTENSION vector CASCADE")
            paired("no vector extension",{"supported":False,"pgvector_version":"","column_type":"","detail":"pgvector extension is not installed","search_mode":"unavailable"})
            before=snapshot()
            for i in (0,2):assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
            for i in (1,3):
                assert read.call(instances[i][2],P,{})[0]==401
                assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
            assert before==snapshot()
            print("PASS actual dual-entry runtime diagnostics, pgvector schema/config/index/count parity, auth and read-only state")
    finally:
        for i in reversed(instances):fixture.stop(i)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
