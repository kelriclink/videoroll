#!/usr/bin/env python3
"""Actual Rust no-key promotion fallback vs test-only C transaction.

No real key/model/network. Exact guarded local disposable PG marker, minimal
fixture environment. C is not linked to the HTTP server.
"""
import json, pathlib, secrets, socket, subprocess, tempfile, time
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_write_differential as write

BIN=fixture.ROOT/"backend/c/.deps/cmake-debug/vr_dictionary_promote_transaction_fixture"
MARKER=secrets.token_hex(24)
S1,S2,E1,E2,E3,E4,E5,E6,EMPTY,MISSING,EXPLODE=[str(uuid4()) for _ in range(11)]
PATH="/api/v1/subtitle/dictionaries/promote"
def j(v):return fixture.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"
def seed():
    fixture.sql(f"""DELETE FROM translation_knowledge_items;
      DELETE FROM translation_dictionary_sources;
      INSERT INTO translation_dictionary_sources(id,name,slug,license,license_url,source_url,attribution,enabled)
      VALUES ('{S1}','Fixture glossary','source-one','MIT','https://example.test/license','','by fixture',false),
             ('{S2}','','source-two','CC0','','  url raw  ','  raw  ',true);
      INSERT INTO translation_dictionary_entries(id,source_id,source_lang,target_lang,term,normalized_term,translations,
          translation_text,domain,definition,pos,aliases,quality,enabled,usage_count)
      VALUES
      ('{E1}','{S1}','en','zh',' PCB/Trace_Width :01 ','row-one',{j([None,7,"　"," 电路板 ","走线"])},
          'shadow','　pcb　','　 ',' noun ',{j([" alias ","ALIAS",None,7,"　","alias"])},0.92,false,7),
      ('{E2}','{S2}','en',' zh ','PCB/TRACE-WIDTH :01','row-two',{j(["updated","other"])},
          'shadow','pcb',' definition ',' ignored ',{j([" B ","B"])},0.40,true,2),
      ('{E3}','{S1}','en','zh','PCB/Trace_Width :01','row-three',{j(["separate domain"])},'shadow','other','','', '[]',1.5,true,0),
      ('{E4}','{S1}','en','en','PCB/Trace_Width :01','row-four',{j(["separate target"])},'shadow','pcb','','','[]',-0.2,true,0),
      ('{E5}','{S2}','en','　','İ ΟΣ__ / : |','row-five',{j([" Unicode value "])},'shadow','　',' definition ',' ignored ',{j({"not":"array"})},'NaN',true,0),
      ('{E6}','{S1}','en','zh',' --__ ','row-six',{j(["blank normalized accepted"])},'shadow','','','', '[]',0.3,true,0),
      ('{EMPTY}','{S1}','en','zh','missing translation','row-empty',{j([None,12,"　"])},'shadow','pcb','','','[]',0.1,true,0),
      ('{EXPLODE}','{S1}','en','zh','explode','row-explode',{j(["failure"])},'shadow','pcb','','','[]',0.1,true,0);
      INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',
      '{{"rag_domain":"  default rag  ","rag_embedding_provider":"openai","rag_embedding_openai":{{"api_key_enc":"","base_url":"http://127.0.0.1:1/v1"}}}}')
      ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json;""")
def state():
    return json.loads(fixture.sql("""SELECT jsonb_build_object(
      'knowledge',COALESCE((SELECT jsonb_agg(to_jsonb(k) ORDER BY target_lang,domain,normalized_term,id) FROM translation_knowledge_items k),'[]'),
      'dictionary',COALESCE((SELECT jsonb_agg(to_jsonb(e) ORDER BY id) FROM translation_dictionary_entries e),'[]'),
      'sources',COALESCE((SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM translation_dictionary_sources s),'[]'),
      'settings',COALESCE((SELECT jsonb_agg(to_jsonb(a) ORDER BY key) FROM app_settings a),'[]'))::text"""))
def normalized(rows):
    return [{k:v for k,v in row.items() if k not in ("id","created_at","updated_at","last_verified_at")} for row in rows]
def readonly(before,after):
    for k in ("dictionary","sources","settings"):assert before[k]==after[k],k
def rcall(port,entry,status="approved",confidence=.85):
    return write.call(port,PATH,"POST",{"entry_id":entry,"status":status,"confidence":confidence},read.API)
def ccall(db,root,entry,status="approved",confidence=.85,gate="true"):
    env=dict(fixture.env_for(root,db),VR_DICTIONARY_TEST_ONLY="1",VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate)
    out=subprocess.check_output([str(BIN),db,MARKER,entry,status,str(confidence)],env=env,text=True,timeout=12)
    code,data=out.split(":",1);return int(code),json.loads(data)
def record(state,id):
    return next(k for k in state["knowledge"] if k["id"]==id)
def sequence(call):
    seed();outcomes=[];first=None
    ops=[
      (E1,"approved",.85,200),
      (E2," rejected ",.51,200),
      (E1," 　",.40,200),
      (E3,"custom-status",.20,200),
      (E4,"approved",.6,200),
      (E5,"approved",.4,200),
      (E6,"approved",.5,200),
      (EMPTY,"approved",.85,400),
      (MISSING,"approved",.85,404),
      (E1,"approved",1.5,400),
      (E1,"x"*33,.85,500),
    ]
    for i,(entry,status,conf,expected) in enumerate(ops):
        pre=state();code,data=call(entry,status,conf);post=state()
        assert code==expected,(i,code,data,expected)
        readonly(pre,post)
        if code==200:
            key=data["knowledge_item_id"];row=record(post,key)
            assert row["last_verified_at"] and row["created_by"]=="dictionary_import"
            if i==0:
                first=key
                assert row["normalized_term"]=="pcb/trace width :01" and row["confidence"]==.92
                assert row["translation"]=="电路板" and row["description"]=="noun" and row["aliases"]==["alias","ALIAS","alias"]
                assert row["sources"]==[{"source":"Fixture glossary","url":"https://example.test/license","license":"MIT","attribution":"by fixture","dictionary_entry_id":E1}]
                assert row["embedding"] is None and row["embedding_model"]==row["embedding_text_hash"]==""
                fixture.sql(f"UPDATE translation_knowledge_items SET embedding='[1,2,3]'::vector,embedding_model='fixture:model',embedding_text_hash='abc',usage_count=9,title='old',content='old' WHERE id='{first}'")
                post=state()
            if i in (1,2):
                assert key==first and row["embedding"]=="[1,2,3]" and row["embedding_model"]=="fixture:model" and row["embedding_text_hash"]=="abc" and row["usage_count"]==9
                assert not row["title"] and not row["content"] and row["created_at"]==record(pre,first)["created_at"]
                assert row["status"]==("rejected" if i==1 else "approved") and row["confidence"]==(.51 if i==1 else .92)
                if i==1:
                    assert row["aliases"]==["B","B"] and row["sources"]==[{"source":"source-two","url":"  url raw  ","license":"CC0","attribution":"  raw  ","dictionary_entry_id":E2}]
            if i in (3,4,5,6): assert key!=first
            if i==3:assert row["domain"]=="other" and row["confidence"]==1.
            if i==4:assert row["target_lang"]=="en" and row["confidence"]==.6
            if i==5:assert row["target_lang"]=="zh" and row["domain"]=="default rag" and row["aliases"]==[] and row["confidence"]==.4
            if i==6:assert row["normalized_term"]=="" and row["domain"]=="default rag"
        else:assert pre==post,(i,"failed transaction mutated state")
        outcomes.append((code,normalized(post["knowledge"])))
    # Force both immediate and deferred COMMIT failure on actual knowledge
    # mutation and verify entire row/history remains unchanged.
    for deferred in (False,True):
        fixture.sql("""CREATE FUNCTION vr_promote_fail() RETURNS trigger LANGUAGE plpgsql AS $$
          BEGIN IF NEW.term='explode' OR NEW.status='explode-update' THEN RAISE EXCEPTION 'synthetic rollback'; END IF; RETURN NEW; END $$;
        """+("CREATE CONSTRAINT TRIGGER vr_promote_fail AFTER INSERT OR UPDATE ON translation_knowledge_items DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION vr_promote_fail();"
             if deferred else "CREATE TRIGGER vr_promote_fail BEFORE INSERT OR UPDATE ON translation_knowledge_items FOR EACH ROW EXECUTE FUNCTION vr_promote_fail();"))
        try:
            for entry,status in ((EXPLODE,"approved"),(E1,"explode-update")):
                pre=state();result=call(entry,status,.85)
                assert result[0]==500 and state()==pre,(deferred,entry,result)
                outcomes.append((500,normalized(pre["knowledge"])))
        finally:fixture.sql("DROP TRIGGER vr_promote_fail ON translation_knowledge_items; DROP FUNCTION vr_promote_fail();")
    return outcomes

def guard_negative(root,db):
    env=dict(fixture.env_for(root,db),VR_DICTIONARY_TEST_ONLY="1")
    with socket.socket() as sentinel:
        sentinel.bind(("127.0.0.1",0));sentinel.listen();sentinel.settimeout(.1)
        target=f"postgresql://postgres:{'a'*32}@127.0.0.1:{sentinel.getsockname()[1]}/postgres"
        good=[str(BIN),target,MARKER,E1,"approved",".85"]
        def reject(index,value,extra=None):
            argv=good[:];argv[index]=value
            p=subprocess.run(argv,env=dict(env,**(extra or {})),capture_output=True,timeout=3)
            assert p.returncode==2,(index,p.returncode)
            try:conn,_=sentinel.accept()
            except TimeoutError:return
            conn.close();raise AssertionError("invalid fixture connected before guard")
        for invalid in (target+"?hostaddr=127.0.0.1",target+"?dbname=real",target+"?port=5432",target.replace("@127.0.0.1:","@127.0.0.1,127.0.0.1:"),
                        target.replace("postgres:","other:"),target.replace("/postgres","/other")):reject(1,invalid)
        reject(1,target,{"PGHOSTADDR":"127.0.0.1"});reject(1,target,{"PGSERVICE":"any"})
        reject(1,target,{"SUBTITLE_RAG_EMBEDDING_API_KEY":"synthetic-nonempty"})
        reject(2,"bad");reject(2,"A"*48);reject(3,"bad UUID")
    # Correct-shape wrong marker must not write.
    before=state()
    assert subprocess.run([str(BIN),db,"0"*48,E1,"approved",".85"],env=env,capture_output=True,timeout=6).returncode==2
    assert state()==before
def concurrent_existing(rc,cc):
    seed();initial=rc(E1);assert initial[0]==200
    key=initial[1]["knowledge_item_id"];before=state()
    # Explicit holder of the EXISTING dedupe row forces both real callers to
    # wait for the same row, then serializes updates. No absent-key uniqueness
    # is invented: original schema has no unique constraint for this identity.
    label="vr-promote-tx-lock-"+uuid4().hex
    proc=subprocess.Popen(["docker","exec","-e","PGAPPNAME="+label,fixture.CONTAINER,"psql","-U","postgres","-Atq","-v","ON_ERROR_STOP=1","-c",
      f"BEGIN;SELECT id FROM translation_knowledge_items WHERE id='{key}' FOR UPDATE;SELECT pg_sleep(60);COMMIT"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    pid=None
    def wait(fn):
        end=time.monotonic()+2.5
        while time.monotonic()<end:
            value=fn()
            if value:return value
            time.sleep(.025)
        raise AssertionError("waited for synthetic row lock")
    try:
        pid=wait(lambda:fixture.sql(f"SELECT pid FROM pg_stat_activity WHERE application_name='{label}' AND wait_event='PgSleep'"))
        with ThreadPoolExecutor(max_workers=2) as pool:
            ar=pool.submit(rc,E1,"rust-race",.85);ac=pool.submit(cc,E2,"c-race",.95)
            wait(lambda:int(fixture.sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT id%FROM translation_knowledge_items%'"))>=2)
            fixture.sql(f"SELECT pg_terminate_backend({int(pid)})");pid=None
            a,b=ar.result(timeout=10),ac.result(timeout=10)
        assert a[0]==b[0]==200 and a[1]["knowledge_item_id"]==b[1]["knowledge_item_id"]==key,(a,b)
        after=state();readonly(before,after);assert len(after["knowledge"])==1
        row=after["knowledge"][0];assert row["status"] in ("rust-race","c-race")
        assert (row["translation"],row["confidence"])==(("电路板",.92) if row["status"]=="rust-race" else ("updated",.95))
    finally:
        if pid:fixture.sql(f"SELECT pg_terminate_backend({int(pid)})")
        try:proc.wait(timeout=5)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
def main():
    instance=None
    try:
        db=fixture.initialize()
        fixture.sql("CREATE TABLE vr_dictionary_promote_tx_test_marker(token TEXT PRIMARY KEY); INSERT INTO vr_dictionary_promote_tx_test_marker VALUES("+fixture.literal(MARKER)+");")
        with tempfile.TemporaryDirectory(prefix="vr-promote-transaction-") as tmp:
            root=pathlib.Path(tmp);write.gate="true";seed();guard_negative(root,db)
            instance=fixture.start(fixture.RUST,root,db)
            rc=lambda entry,status="approved",confidence=.85:rcall(instance[2],entry,status,confidence)
            cc=lambda entry,status="approved",confidence=.85:ccall(db,root,entry,status,confidence)
            rust=sequence(rc);native=sequence(cc)
            for i,(a,b) in enumerate(zip(rust,native)):assert a==b,(i,a,b)
            seed();before=state()
            assert ccall(db,root,E1,gate="false")[0]==409 and state()==before
            fixture.sql("""UPDATE app_settings SET value_json=jsonb_set(value_json,'{rag_embedding_openai,api_key_enc}','"fixture-not-a-real-key"') WHERE key='subtitle.translate'""")
            before=state();assert cc(E1)[0]==501 and state()==before
            concurrent_existing(rc,cc)
            print(f"PASS {len(rust)} actual original Rust no-key/C test-only promotion transaction pairs; exact row fields/dedupe/normalized term/aliases/source/confidence/status, vector/usage identity preserved, failure rollback incl deferred COMMIT, guarded config and concurrent existing row")
    finally:
        if instance:fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
