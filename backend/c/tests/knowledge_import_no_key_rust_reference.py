#!/usr/bin/env python3
"""Actual original Rust no-key import contract, isolated PG18 only.

C preparation is separately extracted-oracle tested; this fixture is original
transaction evidence, not a C persistence parity claim. No real credentials,
model, network or production files.
"""
import json,pathlib,tempfile,subprocess,threading
from http.server import ThreadingHTTPServer
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_queue_async as async_test
from subtitle_knowledge_import_validate_differential import upload,MIME,P
from subtitle_knowledge_validate_differential import Trap,HITS,post
def rows():
    return json.loads(fixture.sql("SELECT COALESCE(jsonb_agg(to_jsonb(k) ORDER BY id),'[]') FROM translation_knowledge_items k"))
def main():
    instances=[];trap=ThreadingHTTPServer(("127.0.0.1",0),Trap)
    threading.Thread(target=trap.serve_forever,daemon=True).start()
    try:
        db=fixture.initialize()
        cfg={"rag_embedding_provider":"openai","rag_embedding_model":"synthetic-never-call","rag_embedding_openai":{"base_url":f"http://127.0.0.1:{trap.server_port}/v1"}}
        fixture.sql("INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',"+fixture.literal(json.dumps(cfg))+"::jsonb)")
        async_test.write.gate="false"
        original=fixture.env_for
        def env(root,db):
            v=dict(original(root,db),VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES="true")
            v.pop("SUBTITLE_RAG_EMBEDDING_API_KEY",None)
            return v
        fixture.env_for=env
        with tempfile.TemporaryDirectory(prefix="vr-knowledge-original-no-key-") as tmp:
            root=pathlib.Path(tmp)
            instances.append(fixture.start(fixture.RUST,root,db));instances.append(read.service(fixture.RUST,root,db))
            def call(index,raw,filename="fixture.json",lang="zh-CN",domain="PCB"):
                prefix,headers=("/api/v1",read.API) if index==0 else ("",read.HEADER)
                result=post(instances[index][2],prefix+P,headers,upload(raw,filename,("target_lang",lang.encode(),None),("domain",domain.encode(),None)),MIME)
                assert result[:2]==(200,"application/json"),result
                assert not HITS
                return result[2]
            first=call(0,b'[{"term":" GPU_Trace ","translation":"first","aliases":"x| y ; x"}]')
            assert first["imported"]==1 and first["failed"]==0 and first["skipped"]==0,first
            uid=first["ids"][0]
            fixture.sql("UPDATE translation_knowledge_items SET embedding='[1,2,3]'::vector,embedding_model='fixture:model',embedding_text_hash='abc',usage_count=9 WHERE id="+fixture.literal(uid))
            items=[
                {"term":"GPU TRACE","translation":"second","aliases":[" x ","","x"],"confidence":0.4},
                {"item_type":"document","title":"cannot embed"},
                {"term":"  "},
                17,
                {"term":"gpu-trace","translation":"third","aliases":"r | r ; q","sources":[{"synthetic":True}]},
                {"term":"other","translation":"ok","confidence":"0.8"},
                {"term":"other","translation":"ok","sources":[1]},
                {"item_type":"unknown"},
                {"term":"another","translation":"fresh"},
            ]
            mixed=call(1,json.dumps({"items":items},ensure_ascii=False).encode())
            assert mixed["parsed"]==8 and mixed["imported"]==3 and mixed["failed"]==4 and mixed["skipped"]==1,mixed
            assert mixed["ids"][:2]==[uid,uid] and mixed["ids"][2]!=uid,mixed
            assert mixed["errors"]==[
                {"row":"2","error":"stage is not available: OpenAI embedding API key is not set"},
                {"row":"5","error":"invalid input: knowledge import item schema invalid"},
                {"row":"6","error":"invalid input: sources must contain objects"},
                {"row":"7","error":"invalid input: item_type must be term or document"}],mixed
            state={r["id"]:r for r in rows()};row=state[uid]
            assert (row["normalized_term"],row["translation"],row["aliases"],row["sources"],row["created_by"],row["domain"],row["target_lang"])==("gpu trace","third",["r","r","q"],[{"synthetic":True}],"bulk:import","PCB","zh-CN"),row
            assert (row["embedding"],row["embedding_model"],row["embedding_text_hash"],row["usage_count"])==("[1,2,3]","fixture:model","abc",9),row
            csv=call(0,b'term,translation,aliases\nGPU TRACE,csv,"c|d"\nblank,,\n',"fixture.csv")
            assert csv["ids"]==[uid] and csv["parsed"]==2 and csv["skipped"]==1 and csv["failed"]==0,csv
            srt=call(1,b"1\n00:00:00 --> 00:00:01\ncue\n","fixture.srt")
            assert srt["parsed"]==1 and srt["failed"]==1 and srt["imported"]==0 and srt["errors"][0]["error"].endswith("API key is not set"),srt
            failures=call(0,json.dumps([{"item_type":"invalid"}]*52).encode())
            assert failures["failed"]==52 and len(failures["errors"])==50 and failures["errors"][-1]["row"]=="50",failures
            assert len(rows())==2 and not HITS
            print("PASS actual original Rust no-key import: API/HMAC mixed ordered partial receipt, duplicate IDs, vector/usage preserved, CSV/SRT term/document split, 50-error cap, zero external requests")
    finally:
        for instance in instances:fixture.stop(instance)
        trap.shutdown();trap.server_close()
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
