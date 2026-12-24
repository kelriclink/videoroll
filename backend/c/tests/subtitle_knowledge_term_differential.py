#!/usr/bin/env python3
"""Dormant shared knowledge term module vs actual Rust no-key handler.

Test-only C adapter requires strict loopback disposable PG marker; actual Rust
has explicit no key and safe loopback endpoint, no inference/network.
"""
import json, pathlib, secrets, socket, subprocess, tempfile
from concurrent.futures import ThreadPoolExecutor
import dictionary_promote_transaction_differential as base
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write
import subtitle_dictionary_promote_no_key_differential as locks

BIN=fixture.ROOT/"backend/c/.deps/cmake-debug/vr_knowledge_term_fixture"
MARKER=secrets.token_hex(24)
PATH="/api/v1/subtitle/knowledge/items"
def rust(port,payload):
    return write.call(port,PATH,"POST",payload,read.API)
def native(db,root,payload,policy="generic",gate="true",env_extra=None):
    env=dict(fixture.env_for(root,db),VR_KNOWLEDGE_TERM_TEST_ONLY="1",VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate)
    if env_extra:env.update(env_extra)
    raw=payload if isinstance(payload,bytes) else json.dumps(payload,ensure_ascii=False).encode()
    out=subprocess.check_output([str(BIN),db,MARKER,policy],env=env,input=raw,timeout=12).decode()
    code,value=out.split(":",1);return int(code),json.loads(value)
def sequence(call):
    base.seed();out=[];first=None;empty_ids=[]
    initial={"term":" PCB/Width_TEST ","translation":" 走线 ","target_lang":" zh ","domain":" pcb ",
             "aliases":["one"," one ","　","ONE"],"title":" title ","content":" content ","description":" desc ",
             "sources":[{"source":"fixture","extension":{"x":1}},{"source":"other","id":"arbitrary"}],
             "confidence":.85,"status":"　","created_by":" "}
    operations=[
      (initial,200),
      ({"term":"PCB/Width-test","translation":"updated","target_lang":"zh","domain":"pcb","aliases":[" B ","B"],
        "title":"new title","content":"new content","description":"new desc","sources":[{"id":7,"url":" raw "}],
        "confidence":.35,"status":"rejected","created_by":"bulk:import"},200),
      ({"term":"pcb/width_test","translation":"other domain","domain":"other"},200),
      ({"term":"pcb/width_test","translation":"other language","target_lang":"en","domain":"pcb"},200),
      ({"term":" --__ ","translation":"empty normalized"},200),
      ({"term":" --__ ","translation":"empty normalized"},200),
      ({"term":" İ ΟΣ / : | ","translation":"Unicode","aliases":["  alias ","alias"],"domain":"　"},200),
      (b'{"term":"nested","translation":"x","sources":[{"id":"old","id":"new","nested":{"x":1,"x":2},"list":[1,null,{"v":true}]}]}',200),
      (["term","zh","array term","x"],200),
      ({"item_type":"document","title":"doc without key"},502),
      ({"item_type":"document","title":" ","content":""},400),
      ({"term":" ","translation":"x"},400),
      ({"term":"x","translation":"　"},400),
      ({"item_type":"TERM","term":"x","translation":"y"},400),
      ({"term":"x","translation":"y","sources":[1]},400),
      ({"term":"x","translation":"y","aliases":[1]},422),
      ({"term":"x","translation":"y","confidence":1.1},400),
      ({"term":"x","translation":"y","confidence":"0.8"},422),
      ({"term":"x","translation":"y","sources":{}},422),
      (b'{"term":"x","term":"y","translation":"z"}',422),
      (b'{"term":',400),
      ({"term":"PCB/Width-test","translation":"bad status","domain":"pcb","status":"x"*33},500),
    ]
    for i,(payload,expected) in enumerate(operations):
        before=base.state();code,data=call(payload);after=base.state()
        assert code==expected,(i,payload,code,data,expected)
        base.readonly(before,after)
        if code==200:
            id=data["id"];row=base.record(after,id)
            assert row["last_verified_at"] and row["id"]==id
            if i==0:
                first=id
                assert row["normalized_term"]=="pcb/width test" and row["aliases"]==["one","one","ONE"]
                assert row["translation"]=="走线" and row["title"]=="title" and row["content"]=="content" and row["description"]=="desc"
                assert row["confidence"]==.85 and row["status"]=="approved" and row["created_by"]=="manual"
                assert row["embedding"] is None and not row["embedding_model"] and not row["embedding_text_hash"]
                fixture.sql(f"UPDATE translation_knowledge_items SET embedding='[1,2,3]'::vector,embedding_model='fixture:model',embedding_text_hash='abc',usage_count=5 WHERE id='{first}'")
                after=base.state()
            if i==1:
                assert id==first and row["embedding"]=="[1,2,3]" and row["embedding_model"]=="fixture:model" and row["embedding_text_hash"]=="abc" and row["usage_count"]==5
                assert row["created_at"]==base.record(before,first)["created_at"] and row["created_by"]=="bulk:import"
                assert row["title"]=="new title" and row["content"]=="new content" and row["confidence"]==.35 and row["aliases"]==["B","B"]
            if i in (2,3):assert id!=first and row["confidence"]==1.
            if i in (4,5):
                empty_ids.append(id);assert row["normalized_term"]=="" and row["domain"]==""
                if i==5:assert empty_ids[0]!=empty_ids[1]
            if i==6:assert row["domain"]=="" and row["aliases"]==["alias","alias"]
            if i==7:assert row["sources"]==[{"id":"new","nested":{"x":2},"list":[1,None,{"v":True}]}]
            if i==8:assert row["target_lang"]=="zh" and row["created_by"]=="manual"
        else:
            assert before==after,(i,"mutation on error")
        # HTTP framework JSON errors have different position detail. DB
        # failures generic; exact business errors and missing key document.
        body=data if code not in (200,422) and not(i==20) else None
        out.append((code,body,base.normalized(after["knowledge"])))
    for deferred in (False,True):
        fixture.sql("""CREATE FUNCTION vr_shared_fail() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN IF NEW.term='explode' OR NEW.status='explode-update' THEN RAISE EXCEPTION 'synthetic rollback'; END IF; RETURN NEW; END $$;
            """+("CREATE CONSTRAINT TRIGGER vr_shared_fail AFTER INSERT OR UPDATE ON translation_knowledge_items DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION vr_shared_fail();"
                 if deferred else "CREATE TRIGGER vr_shared_fail BEFORE INSERT OR UPDATE ON translation_knowledge_items FOR EACH ROW EXECUTE FUNCTION vr_shared_fail();"))
        try:
            for payload in ({"term":"explode","translation":"x"},{"term":"pcb/Width-test","translation":"x","domain":"pcb","status":"explode-update"}):
                before=base.state();code,data=call(payload)
                assert code==500 and base.state()==before,(deferred,code,data)
                out.append((code,data,base.normalized(before["knowledge"])))
        finally:fixture.sql("DROP TRIGGER vr_shared_fail ON translation_knowledge_items; DROP FUNCTION vr_shared_fail();")
    return out
def concurrent_new(rc,cc):
    base.seed();a={"term":"First_Race","translation":"rust","domain":"race"};b={"term":"first-race","translation":"C","domain":"race"}
    with locks.holder("SELECT pg_advisory_xact_lock(hashtextextended('zh:race:first race',0))") as p:
        with ThreadPoolExecutor(max_workers=2) as pool:
            f1=pool.submit(rc,a);f2=pool.submit(cc,b)
            locks.wait(lambda:int(fixture.sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT pg_advisory_xact_lock(hashtextextended%'"))>=2)
            locks.commit(p)
            r,c=f1.result(timeout=10),f2.result(timeout=10)
    assert r[0]==c[0]==200 and r[1]["id"]==c[1]["id"],(r,c)
    rows=base.state()["knowledge"];assert len(rows)==1 and rows[0]["normalized_term"]=="first race" and rows[0]["translation"] in ("rust","C")
def dictionary_empty_policy(port,cc):
    base.seed();a=base.rcall(port,base.E6);b=base.rcall(port,base.E6)
    assert a[0]==b[0]==200 and a[1]["knowledge_item_id"]==b[1]["knowledge_item_id"]
    rust_state=base.normalized(base.state()["knowledge"])
    base.seed()
    body={"term":" --__ ","translation":"blank normalized accepted","domain":"default rag","target_lang":"zh","confidence":.85,
          "status":"approved","created_by":"dictionary_import","sources":[{"source":"Fixture glossary","url":"https://example.test/license",
          "license":"MIT","attribution":"by fixture","dictionary_entry_id":base.E6}]}
    c=cc(body,policy="dictionary");d=cc(body,policy="dictionary")
    assert c[0]==d[0]==200 and c[1]["id"]==d[1]["id"]
    assert rust_state==base.normalized(base.state()["knowledge"])
def source_serialization_guard(rc,cc):
    # Known recursive sources consume serde recursion levels; unknown
    # fields are skipped by typed DTO deserialization.
    for depth,expected in ((123,200),(124,200),(125,400),(150,400)):
        raw=(b'{"term":"depth","translation":"x","sources":[{"v":'+
             b'['*depth+b'1'+b']'*depth+b'}]}')
        base.seed();a=rc(raw);base.seed();before=base.state();b=cc(raw)
        assert a[0]==b[0]==expected,(depth,a,b)
        if expected==400:assert before==base.state()
    raw=b'{"term":"ignored","translation":"x","ignored":'+b'['*150+b'1'+b']'*150+b'}'
    base.seed();a=rc(raw);base.seed();b=cc(raw);assert a[0]==b[0]==200,(a,b)
    # Exact integer extrema and duplicates persist the same JSONB as Rust;
    # confidence remains an ordinary typed f64, not a source token.
    raw=(b'{"term":"int","translation":"x","confidence":0.85,"sources":'
         b'[{"max":18446744073709551615,"min":-9223372036854775808,'
         b'"x":"-0 2.3","x":1,"nested":[0,{"x":1,"x":2}]}]}')
    base.seed();a=rc(raw);assert a[0]==200,a
    want=base.normalized(base.state()["knowledge"])
    base.seed();b=cc(raw);assert b[0]==200,b
    assert want==base.normalized(base.state()["knowledge"])
    for literal in (b'1.0',b'-0',b'1e-5',b'18446744073709551616',
                    b'-9223372036854775809',b'"\\u0000"'):
        raw=b'{"term":"held","translation":"x","sources":[{"nested":[{"x":'+literal+b'}]}]}'
        base.seed();before=base.state();held=cc(raw)
        assert held[0]==501 and before==base.state(),(literal,held)
    # An unsafe overwritten value is deliberately held even though
    # serde last-wins could theoretically make the final value exact.
    overwritten=b'{"term":"x","translation":"y","sources":[{"x":-0,"x":1}]}'
    base.seed();before=base.state()
    assert cc(overwritten)[0]==501 and before==base.state()
    assert cc(overwritten,gate="false")[0]==409 and before==base.state()
    invalid=b'{"term":" ","translation":"y","sources":[{"x":-0}]}'
    assert cc(invalid)[0]==400 and before==base.state()
    raw=b'{"term":"x","translation":"y","sources":[{"v":'+b'['*125+b'1'+b']'*125+b'}]}'
    assert cc(raw,gate="false")[0]==400 and before==base.state()
    print("PASS known source-depth boundary, ignored unknown depth, exact integer/duplicate JSONB and six unsafe literal no-write holds")

def guard_negative(db,root):
    env=dict(fixture.env_for(root,db),VR_KNOWLEDGE_TERM_TEST_ONLY="1")
    with socket.socket() as sentinel:
        sentinel.bind(("127.0.0.1",0));sentinel.listen();sentinel.settimeout(.1)
        target=f"postgresql://postgres:{'a'*32}@127.0.0.1:{sentinel.getsockname()[1]}/postgres"
        good=[str(BIN),target,MARKER,"generic"]
        for index,value,extra in [(1,target+"?hostaddr=127.0.0.1",{}),(1,target,{"PGHOSTADDR":"127.0.0.1"}),
                                  (2,"invalid",{}),(3,"unknown",{}),(1,target.replace("postgres:","other:"),{})]:
            argv=good[:];argv[index]=value
            result=subprocess.run(argv,input=b"{}",env=dict(env,**extra),capture_output=True,timeout=3)
            assert result.returncode==2,(index,result.returncode)
            try:conn,_=sentinel.accept()
            except TimeoutError:continue
            conn.close();raise AssertionError("invalid fixture reached TCP")
    assert subprocess.run([str(BIN),db,"0"*48,"generic"],env=env,input=b"{}",capture_output=True,timeout=6).returncode==2
def main():
    instance=None
    try:
        db=fixture.initialize()
        fixture.sql("CREATE TABLE vr_knowledge_term_test_marker(token TEXT PRIMARY KEY); INSERT INTO vr_knowledge_term_test_marker VALUES("+fixture.literal(MARKER)+");")
        with tempfile.TemporaryDirectory(prefix="vr-shared-knowledge-term-") as tmp:
            root=pathlib.Path(tmp);write.gate="true";base.seed();guard_negative(db,root)
            instance=fixture.start(fixture.RUST,root,db);port=instance[2]
            rc=lambda payload:rust(port,payload)
            cc=lambda payload,**kw:native(db,root,payload,**kw)
            a=sequence(rc);b=sequence(cc)
            for i,(x,y) in enumerate(zip(a,b)):assert x==y,(i,x,y)
            concurrent_new(rc,cc);dictionary_empty_policy(port,cc)
            source_serialization_guard(rc,cc)
            base.seed();before=base.state()
            assert cc({"term":"x","translation":"y"},gate="false")[0]==409
            assert cc({"term":4},gate="false")[0]==422
            assert cc({"term":"x","translation":"y"},env_extra={"SUBTITLE_RAG_EMBEDDING_API_KEY":"fixture-key"})[0]==501
            assert base.state()==before
            fixture.sql("""UPDATE app_settings SET value_json=jsonb_set(value_json,'{rag_embedding_openai,api_key_enc}','"fixture-key"') WHERE key='subtitle.translate'""")
            before=base.state();assert cc({"term":"x","translation":"y"})[0]==501 and base.state()==before
            print(f"PASS {len(a)} actual Rust generic Upsert/C dormant shared no-vector transaction pairs; typed validation/defaults, exact row fields/source nested last-wins, vector/usage/stable IDs, rollback, concurrent first-write advisory dedupe, distinct dictionary empty-normalized dedupe policy, guarded config/DB")
    finally:
        if instance:fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
