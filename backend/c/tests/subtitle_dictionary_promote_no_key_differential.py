#!/usr/bin/env python3
"""Active bounded partial no-key promotion vs actual Rust fallback on PG18.

No real key/provider/network or production resources. Unsupported branch only
tested with C synthetic config; actual Rust calls have empty/absent credentials.
"""
import contextlib
import json
import pathlib
import socket
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import dictionary_promote_transaction_differential as t
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write

P="/subtitle/dictionaries/promote"
def calls(r,c,prefix,h):
    def rc(entry,status="approved",confidence=.85):
        return write.call(r,prefix+P,"POST",{"entry_id":entry,"status":status,"confidence":confidence},h)
    def cc(entry,status="approved",confidence=.85):
        return write.call(c,prefix+P,"POST",{"entry_id":entry,"status":status,"confidence":confidence},h)
    return rc,cc
def config(value):
    fixture.sql("UPDATE app_settings SET value_json="+fixture.literal(json.dumps(value,ensure_ascii=False))+"::jsonb WHERE key='subtitle.translate'")
def config_matrix(rc,cc):
    # Only original endpoint/credential combinations proved to resolve to no key.
    allowed=[
        {},
        {"unknown":{"nested":[1,2,3,0.5]}},
        {"rag_embedding_provider":"","rag_embedding_openai":None},
        {"rag_embedding_provider":"　OPENAI\t","rag_embedding_openai":{"api_key_enc":"　 \t","base_url":"  https://api.openai.com/v1/  "}},
        {"rag_embedding_provider":"openai","rag_embedding_openai":{"base_url":"　"}},
        {"rag_embedding_provider":"openai","rag_embedding_openai":{"api_key_enc":"","base_url":"https://api.openai.com/v1/embeddings"}},
        {"rag_embedding_provider":"openai","rag_embedding_openai":{"api_key_enc":"","base_url":"http://127.0.0.1:1/v1"}},
    ]
    for i,cfg in enumerate(allowed):
        t.seed();config(cfg);before=t.state()
        a=rc(t.E1)
        assert a[0]==200,(i,a)
        rust=t.state();t.readonly(before,rust)
        fixture.sql("DELETE FROM translation_knowledge_items")
        b=cc(t.E1)
        assert b[0]==200,(i,b)
        native=t.state();t.readonly(before,native)
        assert t.normalized(rust["knowledge"])==t.normalized(native["knowledge"]),(i,rust["knowledge"],native["knowledge"])
    blocked=[
      {"rag_embedding_provider":"local"},
      {"rag_embedding_provider":"unknown"},
      {"rag_embedding_provider":"　"},
      {"rag_embedding_provider":7},
      {"rag_embedding_openai":"wrong shape"},
      {"rag_embedding_openai":{"api_key_enc":123}},
      {"rag_embedding_openai":{"api_key_enc":"dbplain:v1:"}},
      {"rag_embedding_openai":{"api_key_enc":"not-a-real-key-fixture"}},
      {"rag_embedding_openai":{"api_key_enc":"","base_url":"https://example.test/v1"}},
      {"rag_embedding_openai":{"base_url":"https://api.openai.com/v1?x=fixture"}},
      {"rag_embedding_openai":{"base_url":"https://user:fixture@api.openai.com/v1"}},
      {"rag_embedding_openai":{"base_url":" / "}},
      {"rag_embedding_openai":{"base_url":10}},
      [],
    ]
    for cfg in blocked:
        t.seed();config(cfg);before=t.state()
        assert cc(t.E1)[0]==501 and t.state()==before,cfg
    # JSONB can represent shapes/numbers outside serde_json's practical
    # decoder. C must never silently write using such a partial projection.
    deep=0
    for _ in range(70):deep=[deep]
    for raw in ('{"unknown":1e1000}',json.dumps({"unknown":deep})):
        t.seed();fixture.sql("UPDATE app_settings SET value_json="+fixture.literal(raw)+"::jsonb WHERE key='subtitle.translate'")
        before=t.state();assert cc(t.E1)[0]==501 and t.state()==before
    t.seed();fixture.sql("UPDATE app_settings SET value_json=jsonb_build_object('unknown',repeat('x',2097152)) WHERE key='subtitle.translate'")
    before=t.state();assert cc(t.E1)[0]==501 and t.state()==before
    for raw in ('{"huge":1e1000}',json.dumps({"deep":deep})):
        t.seed();fixture.sql("UPDATE translation_dictionary_entries SET metadata="+fixture.literal(raw)+"::jsonb WHERE id="+fixture.literal(t.E1)+"::uuid")
        before=t.state();assert cc(t.E1)[0]==503 and t.state()==before
    t.seed();fixture.sql("DELETE FROM app_settings WHERE key='subtitle.translate'");before=t.state()
    assert cc(t.E1)[0]==501 and t.state()==before
    return len(allowed),len(blocked)+4

def wait(fn,seconds=2.5):
    end=time.monotonic()+seconds
    while time.monotonic()<end:
        val=fn()
        if val:return val
        time.sleep(.025)
    raise AssertionError("synthetic PostgreSQL lock not observed")
@contextlib.contextmanager
def holder(sql):
    label="vr-native-promote-"+uuid4().hex
    proc=subprocess.Popen(["docker","exec","-i","-e","PGAPPNAME="+label,fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1"],
                           stdin=subprocess.PIPE,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        proc.stdin.write(("BEGIN;"+sql+";\n").encode());proc.stdin.flush()
        wait(lambda:fixture.sql(f"SELECT pid FROM pg_stat_activity WHERE application_name='{label}' AND state='idle in transaction'"))
        yield proc
    finally:
        if proc.poll() is None:
            try:proc.stdin.write(b"ROLLBACK;\n\\q\n");proc.stdin.flush()
            except (BrokenPipeError,ValueError):pass
            try:proc.wait(timeout=5)
            except subprocess.TimeoutExpired:proc.kill();proc.wait()
        if proc.stdin:proc.stdin.close()
def commit(proc):
    proc.stdin.write(b"COMMIT;\n\\q\n");proc.stdin.flush();assert proc.wait(timeout=5)==0
def lock_waiting(prefix):
    return fixture.sql("SELECT EXISTS(SELECT 1 FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE "+fixture.literal(prefix+"%")+")")=="t"
def ownership(cc):
    t.seed()
    # A currently uncommitted credential change must be seen after row lock;
    # never silently write no-vector based on the previous no-key snapshot.
    with holder("""UPDATE app_settings SET value_json=jsonb_set(value_json,'{rag_embedding_openai,api_key_enc}','"synthetic-configured"') WHERE key='subtitle.translate'""") as p:
        with ThreadPoolExecutor(max_workers=1) as pool:
            future=pool.submit(cc,t.E1);wait(lambda:lock_waiting("SELECT COALESCE(jsonb_typeof(value_json)"))
            commit(p)
            assert future.result(timeout=7)[0]==501
    assert not t.state()["knowledge"]
    t.seed()
    with holder(f"UPDATE translation_dictionary_entries SET translations='[]' WHERE id='{t.E1}'") as p:
        with ThreadPoolExecutor(max_workers=1) as pool:
            future=pool.submit(cc,t.E1);wait(lambda:lock_waiting("SELECT EXISTS (SELECT 1 FROM jsonb_array_elements"))
            commit(p)
            status,data=future.result(timeout=7)
            assert status==400,(status,data)
    assert not t.state()["knowledge"]
def cancellation(port,prefix,h,cc):
    t.seed();first=cc(t.E1);assert first[0]==200,first
    key=first[1]["knowledge_item_id"];before=t.state()
    body=json.dumps({"entry_id":t.E2,"status":"cancelled-fixture","confidence":.95}).encode()
    with holder(f"SELECT id FROM translation_knowledge_items WHERE id='{key}' FOR UPDATE") as p:
        with socket.create_connection(("127.0.0.1",port),timeout=5) as s:
            head=f"POST {prefix+P} HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: {len(body)}\r\nConnection: close\r\n"
            for k,v in h.items():head+=f"{k}: {v}\r\n"
            s.sendall(head.encode()+b"\r\n"+body)
            wait(lambda:lock_waiting("SELECT id::text FROM translation_knowledge_items"))
        # Let the LWS close callback signal the worker before releasing SQL lock.
        time.sleep(.25);commit(p)
    wait(lambda:not lock_waiting("SELECT id::text FROM translation_knowledge_items"))
    time.sleep(.25);assert t.state()==before
    assert cc(t.E2,"recovered",.85)[0]==200
def env_hold(db,root):
    original=fixture.env_for
    try:
        for fake in ("","synthetic-key-not-real"):
            fixture.env_for=lambda p,db, value=fake:dict(original(p,db),SUBTITLE_RAG_EMBEDDING_API_KEY=value)
            instance=fixture.start(fixture.C,root,db)
            try:
                t.seed();before=t.state()
                assert write.call(instance[2],"/api/v1"+P,"POST",{"entry_id":t.E1},read.API)[0]==501 and t.state()==before
            finally:fixture.stop(instance)
    finally:fixture.env_for=original

def main():
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-native-promote-") as tmp:
            root=pathlib.Path(tmp);write.gate="true";instances=[]
            try:
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db));instances.append(read.service(binary,root,db))
                for ri,ci,prefix,h in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    rc,cc=calls(instances[ri][2],instances[ci][2],prefix,h)
                    a=t.sequence(rc);b=t.sequence(cc)
                    for i,(x,y) in enumerate(zip(a,b)):assert x==y,(i,x,y)
                    good,bad=config_matrix(rc,cc)
                    ownership(cc);cancellation(instances[ci][2],prefix,h,cc)
                    t.concurrent_existing(rc,cc)
                    print(f"PASS {prefix or 'standalone'} {len(a)} exact transaction pairs, {good} no-key configs + {bad} unsupported unchanged, config/entry ownership race, cancellation/recovery and existing-row concurrency",flush=True)
                env_hold(db,root)
                print("PASS env key presence (empty/nonempty) holds 501, no mutation",flush=True)
            finally:
                for instance in reversed(instances):fixture.stop(instance)
    finally:
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
